/*
 * Apollo application-processor Linux boot platform.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This is the Linux-facing subset of the Apollo QBox physical map. It
 * intentionally does not instantiate the RSE or Safety Island firmware.
 */
#include "qemu/osdep.h"
#include <libfdt.h>
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "system/address-spaces.h"
#include "system/device_tree.h"
#include "system/system.h"
#include "hw/arm/boot.h"
#include "hw/arm/bsa.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/char/pl011.h"
#include "hw/dma/arm-dma350.h"
#include "hw/audio/dw-apb-i2s.h"
#include "hw/intc/arm_gicv3_common.h"
#include "qobject/qlist.h"
#include "target/arm/cpu.h"
#include "target/arm/gtimer.h"

#define TYPE_APOLLO_MACHINE MACHINE_TYPE_NAME("apollo-qvp")
OBJECT_DECLARE_SIMPLE_TYPE(ApolloMachineState, APOLLO_MACHINE)

#define APOLLO_RAM_BASE 0x80000000ULL
#define APOLLO_RAM_LOW 0x7f000000ULL
#define APOLLO_RAM_HIGH_BASE 0x20000000000ULL
#define APOLLO_RAM_HIGH (2 * GiB)
#define APOLLO_GICD 0x20800000
#define APOLLO_GICR 0x20880000
#define APOLLO_GICR_STRIDE 0x40000
#define APOLLO_SPI_COUNT 480
#define APOLLO_CLOCK 125000000

struct ApolloMachineState {
    MachineState parent_obj;
    struct arm_boot_info bootinfo;
    MemoryRegion low_ram;
    MemoryRegion high_ram;
    DeviceState *gic;
    void *fdt;
    int fdt_size;
    bool i2s_dma;
    bool ufs;
};

static uint64_t apollo_mpidr(unsigned int cpu)
{
    return ((cpu / 4) << 16) | ((cpu % 4) << 8);
}

static void apollo_fdt_device(ApolloMachineState *s, const char *node,
                              const char *compatible, hwaddr base,
                              hwaddr size, unsigned int spi)
{
    qemu_fdt_add_subnode(s->fdt, node);
    qemu_fdt_setprop_string(s->fdt, node, "compatible", compatible);
    qemu_fdt_setprop_sized_cells(s->fdt, node, "reg", 2, base, 2, size);
    qemu_fdt_setprop_cells(s->fdt, node, "interrupts", 0, spi, 4);
}

static void apollo_create_fdt(ApolloMachineState *s)
{
    MachineState *ms = MACHINE(s);
    const char *gic = "/interrupt-controller@20800000";
    g_autofree uint32_t *reg = g_new0(uint32_t, (ms->smp.cpus + 1) * 4);

    s->fdt = create_device_tree(&s->fdt_size);
    qemu_fdt_setprop_string(s->fdt, "/", "model", "Apollo QEMU Linux platform");
    qemu_fdt_setprop_string(s->fdt, "/", "compatible", "arm,apollo-qvp");
    qemu_fdt_setprop_cell(s->fdt, "/", "#address-cells", 2);
    qemu_fdt_setprop_cell(s->fdt, "/", "#size-cells", 2);
    qemu_fdt_setprop_cell(s->fdt, "/", "interrupt-parent", 1);
    qemu_fdt_add_subnode(s->fdt, "/chosen");
    qemu_fdt_setprop_string(s->fdt, "/chosen", "stdout-path",
                            "/serial@1a400000");
    qemu_fdt_add_subnode(s->fdt, "/cpus");
    qemu_fdt_setprop_cell(s->fdt, "/cpus", "#address-cells", 2);
    qemu_fdt_setprop_cell(s->fdt, "/cpus", "#size-cells", 0);
    for (int i = 0; i < ms->smp.cpus; i++) {
        ARMCPU *cpu = ARM_CPU(qemu_get_cpu(i));
        g_autofree char *node = g_strdup_printf("/cpus/cpu@%" PRIx64,
                                               apollo_mpidr(i));
        qemu_fdt_add_subnode(s->fdt, node);
        qemu_fdt_setprop_string(s->fdt, node, "device_type", "cpu");
        qemu_fdt_setprop_string(s->fdt, node, "compatible",
                                cpu->dtb_compatible);
        qemu_fdt_setprop_sized_cells(s->fdt, node, "reg", 2, apollo_mpidr(i));
        qemu_fdt_setprop_string(s->fdt, node, "enable-method", "psci");
    }
    qemu_fdt_add_subnode(s->fdt, "/psci");
    qemu_fdt_setprop_string(s->fdt, "/psci", "compatible", "arm,psci-1.0");
    qemu_fdt_setprop_string(s->fdt, "/psci", "method", "smc");
    qemu_fdt_add_subnode(s->fdt, "/timer");
    qemu_fdt_setprop_string(s->fdt, "/timer", "compatible", "arm,armv8-timer");
    qemu_fdt_setprop_cells(s->fdt, "/timer", "interrupts",
                           1, 13, 4, 1, 14, 4, 1, 11, 4, 1, 10, 4);
    qemu_fdt_setprop(s->fdt, "/timer", "always-on", NULL, 0);
    qemu_fdt_add_subnode(s->fdt, gic);
    qemu_fdt_setprop_string(s->fdt, gic, "compatible", "arm,gic-v3");
    qemu_fdt_setprop_cell(s->fdt, gic, "#interrupt-cells", 3);
    qemu_fdt_setprop_cell(s->fdt, gic, "phandle", 1);
    qemu_fdt_setprop(s->fdt, gic, "interrupt-controller", NULL, 0);
    qemu_fdt_setprop_cell(s->fdt, gic, "#redistributor-regions", ms->smp.cpus);
    qemu_fdt_setprop_cells(s->fdt, gic, "interrupts", 1, 9, 4);
    reg[1] = cpu_to_be32(APOLLO_GICD);
    reg[3] = cpu_to_be32(0x10000);
    for (int i = 0; i < ms->smp.cpus; i++) {
        reg[4 * (i + 1) + 1] =
            cpu_to_be32(APOLLO_GICR + i * APOLLO_GICR_STRIDE);
        reg[4 * (i + 1) + 3] = cpu_to_be32(0x20000);
    }
    qemu_fdt_setprop(s->fdt, gic, "reg", reg, (ms->smp.cpus + 1) * 16);
    qemu_fdt_add_subnode(s->fdt, "/clock-24mhz");
    qemu_fdt_setprop_string(s->fdt, "/clock-24mhz", "compatible",
                            "fixed-clock");
    qemu_fdt_setprop_cell(s->fdt, "/clock-24mhz", "#clock-cells", 0);
    qemu_fdt_setprop_cell(s->fdt, "/clock-24mhz", "clock-frequency", 24000000);
    qemu_fdt_setprop_cell(s->fdt, "/clock-24mhz", "phandle", 2);
    apollo_fdt_device(s, "/serial@1a400000", "arm,pl011",
                      0x1a400000, 0x1000, 52);
    qemu_fdt_setprop(s->fdt, "/serial@1a400000", "compatible",
                     "arm,pl011\0arm,primecell",
                     sizeof("arm,pl011\0arm,primecell"));
    qemu_fdt_setprop_cells(s->fdt, "/serial@1a400000", "clocks", 2, 2);
    qemu_fdt_setprop(s->fdt, "/serial@1a400000", "clock-names",
                     "uartclk\0apb_pclk", sizeof("uartclk\0apb_pclk"));
    apollo_fdt_device(s, "/rtc@300d0000", "arm,pl031", 0x300d0000, 0x1000, 268);
    qemu_fdt_setprop(s->fdt, "/rtc@300d0000", "compatible",
                     "arm,pl031\0arm,primecell",
                     sizeof("arm,pl031\0arm,primecell"));
    qemu_fdt_setprop_cell(s->fdt, "/rtc@300d0000", "clocks", 2);
    qemu_fdt_setprop_string(s->fdt, "/rtc@300d0000", "clock-names", "apb_pclk");
}

/* Match Linux apollo-qvp.dts and QBox hw-block/ros.lua. */
static void apollo_create_audio(ApolloMachineState *s)
{
    DeviceState *dma[2], *i2s[2];
    const unsigned int dma_spi[] = { 279, 358 };
    const unsigned int i2s_spi[] = { 356, 357 };
    const char *clock = "/clock-1536000";

    qemu_fdt_add_subnode(s->fdt, clock);
    qemu_fdt_setprop_string(s->fdt, clock, "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(s->fdt, clock, "#clock-cells", 0);
    qemu_fdt_setprop_cell(s->fdt, clock, "clock-frequency", 1536000);
    qemu_fdt_setprop_cell(s->fdt, clock, "phandle", 3);
    for (int i = 0; i < 2; i++) {
        hwaddr base = 0x31000000 + i * 0x10000;
        uint32_t interrupts[8 * 3];
        g_autofree char *node = g_strdup_printf(
            "/dma-controller@%" PRIx64, base);

        dma[i] = qdev_new(TYPE_ARM_DMA350);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dma[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dma[i]), 0, base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dma[i]), 8,
                           qdev_get_gpio_in(s->gic, dma_spi[i]));
        apollo_fdt_device(s, node, "arm,dma-350", base, 0x10000, dma_spi[i]);
        for (int channel = 0; channel < 8; channel++) {
            interrupts[3 * channel] = cpu_to_be32(0);
            interrupts[3 * channel + 1] = cpu_to_be32(dma_spi[i]);
            interrupts[3 * channel + 2] = cpu_to_be32(4);
        }
        qemu_fdt_setprop(s->fdt, node, "interrupts", interrupts,
                         sizeof(interrupts));
        qemu_fdt_setprop_cell(s->fdt, node, "#dma-cells", 1);
        qemu_fdt_setprop_cell(s->fdt, node, "phandle", 4 + i);
    }
    for (int i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("i2s%d", i);

        i2s[i] = qdev_new(TYPE_DW_APB_I2S);
        /* Both peers need canonical QOM paths before setting either link. */
        object_property_add_child(OBJECT(s), name, OBJECT(i2s[i]));
        qdev_prop_set_bit(i2s[i], "master-mode", i == 0);
    }
    for (int i = 0; i < 2; i++) {
        hwaddr base = 0x30200000 + i * 0x10000;
        g_autofree char *node = g_strdup_printf("/i2s@%" PRIx64, base);
        g_autofree char *card = g_strdup_printf("/i2s%d-sound", i);
        g_autofree char *name = g_strdup_printf("Apollo I2S%d", i);

        object_property_set_link(OBJECT(i2s[i]), "peer", OBJECT(i2s[1 - i]),
                                 &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(i2s[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(i2s[i]), 0, base);
        sysbus_connect_irq(SYS_BUS_DEVICE(i2s[i]), 0,
                           qdev_get_gpio_in(s->gic, i2s_spi[i]));
        qdev_connect_gpio_out_named(i2s[i], "dma-tx-req", 0,
            qdev_get_gpio_in_named(dma[1], "dma-req", 2 * i));
        qdev_connect_gpio_out_named(i2s[i], "dma-rx-req", 0,
            qdev_get_gpio_in_named(dma[1], "dma-req", 2 * i + 1));
        qdev_connect_gpio_out_named(dma[1], "dma-ack", 2 * i,
            qdev_get_gpio_in_named(i2s[i], "dma-tx-ack", 0));
        qdev_connect_gpio_out_named(dma[1], "dma-ack", 2 * i + 1,
            qdev_get_gpio_in_named(i2s[i], "dma-rx-ack", 0));
        apollo_fdt_device(s, node, "snps,designware-i2s", base,
                          0x10000, i2s_spi[i]);
        qemu_fdt_setprop_cell(s->fdt, node, "clocks", 3);
        qemu_fdt_setprop_string(s->fdt, node, "clock-names", "i2sclk");
        qemu_fdt_setprop_cell(s->fdt, node, "#sound-dai-cells", 0);
        qemu_fdt_setprop_cell(s->fdt, node, "phandle", 6 + i);
        if (s->i2s_dma) {
            qemu_fdt_setprop_cells(s->fdt, node, "dmas", 5, 2 * i,
                                   5, 2 * i + 1);
            qemu_fdt_setprop(s->fdt, node, "dma-names", "tx\0rx", 6);
        }
        qemu_fdt_add_subnode(s->fdt, card);
        qemu_fdt_setprop_string(s->fdt, card, "compatible",
                                "simple-audio-card");
        qemu_fdt_setprop_string(s->fdt, card, "simple-audio-card,name", name);
        qemu_fdt_setprop_cell(s->fdt, card, "#address-cells", 1);
        qemu_fdt_setprop_cell(s->fdt, card, "#size-cells", 0);
        for (int direction = 0; direction < 2; direction++) {
            unsigned int codec_handle = 8 + 2 * i + direction;
            unsigned int master_handle = 12 + 2 * i + direction;
            g_autofree char *codec = g_strdup_printf("/i2s%d-spdif-%s", i,
                direction ? "dir" : "dit");
            g_autofree char *link = g_strdup_printf(
                "%s/simple-audio-card,dai-link@%d", card, direction);
            g_autofree char *cpu = g_strdup_printf("%s/cpu", link);
            g_autofree char *dai = g_strdup_printf("%s/codec", link);

            qemu_fdt_add_subnode(s->fdt, codec);
            qemu_fdt_setprop_string(s->fdt, codec, "compatible",
                direction ? "linux,spdif-dir" : "linux,spdif-dit");
            qemu_fdt_setprop_cell(s->fdt, codec, "#sound-dai-cells", 0);
            qemu_fdt_setprop_cell(s->fdt, codec, "phandle", codec_handle);
            qemu_fdt_add_subnode(s->fdt, link);
            qemu_fdt_setprop_cell(s->fdt, link, "reg", direction);
            qemu_fdt_setprop_string(s->fdt, link, "format", "i2s");
            qemu_fdt_setprop_cell(s->fdt, link, "bitclock-master",
                                  master_handle);
            qemu_fdt_setprop_cell(s->fdt, link, "frame-master", master_handle);
            qemu_fdt_add_subnode(s->fdt, cpu);
            qemu_fdt_setprop_cell(s->fdt, cpu, "sound-dai", 6 + i);
            qemu_fdt_add_subnode(s->fdt, dai);
            qemu_fdt_setprop_cell(s->fdt, dai, "sound-dai", codec_handle);
            qemu_fdt_setprop_cell(s->fdt, i == 0 ? cpu : dai,
                                  "phandle", master_handle);
        }
    }
}

static void *apollo_get_dtb(const struct arm_boot_info *info, int *size)
{
    ApolloMachineState *s = container_of(info, ApolloMachineState, bootinfo);
    *size = s->fdt_size;
    return g_memdup2(s->fdt, s->fdt_size);
}

static void apollo_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    ApolloMachineState *s = container_of(info, ApolloMachineState, bootinfo);
    uint64_t high_size = MACHINE(s)->ram_size - info->ram_size;
    static const char * const unavailable[] = {
        "/firmware/scmi", "/soc/sram@180000", "/soc/timer@1a810000",
        "/soc/interrupt-controller@20800000/msi-controller@20840000",
        "/soc/watchdog@1a420000", "/soc/gpio@40750000",
        "/soc/mailbox@40020000", "/soc/mailbox@40050000",
        "/soc/mailbox@400b0000", "/soc/mailbox@400e0000",
        "/soc/mailbox@40030000", "/soc/mailbox@40060000",
        "/soc/mailbox@400c0000", "/soc/mailbox@400f0000",
        "/soc/ras-ffh@ffa00000", "/soc/ras-ffh@181000",
        "/soc/cmn-pmu@100000000", "/sram@180000",
        "/soc/pmu@1c0000000", "/soc/pmu@1c0100000",
        "/soc/pmu@1c0180000", "/soc/pmu@1c0200000",
        "/soc/pmu@1c0280000", "/soc/pmu@1c0300000",
        "/soc/si_remoteproc", "/soc/iommu@1c0000000",
        "/soc/i2c@30100000", "/soc/i2c@30110000",
        "/soc/i2c@30120000", "/soc/i2c@30130000",
        "/soc/i2c@30140000", "/soc/i2c@30150000",
        "/soc/spi@30160000", "/soc/spi@30170000",
        "/soc/spi@30180000", "/soc/spi@30190000",
        "/soc/serial@301a0000", "/soc/serial@301b0000",
        "/soc/serial@301c0000", "/soc/serial@301d0000",
        "/soc/gpio@301e0000", "/soc/gpio@301f0000",
        "/soc/pcie-epc@30300000", "/soc/pcie@43b50000",
        "/soc/virtio@30030000", "/soc/virtio@30040000",
        "/soc/virtio@30050000",
    };
    static const char * const mapped[] = {
        "/interrupt-controller@20800000", "/serial@1a400000", "/rtc@300d0000",
    };
    const char *gic = "/soc/interrupt-controller@20800000";

    /* Saturn describes the full board; this machine implements the AP subset. */
    for (int i = 0; i < ARRAY_SIZE(unavailable); i++) {
        if (fdt_path_offset(fdt, unavailable[i]) >= 0) {
            qemu_fdt_setprop_string(fdt, unavailable[i], "status", "disabled");
        }
    }
    /* Native PrimeCell IDs live at the end of a 4 KiB register window. */
    for (int i = 0; i < ARRAY_SIZE(mapped); i++) {
        g_autofree char *node = g_strconcat("/soc", mapped[i], NULL);
        if (fdt_path_offset(fdt, node) >= 0) {
            int len;
            int source = fdt_path_offset(s->fdt, mapped[i]);
            const void *reg = fdt_getprop(s->fdt, source, "reg", &len);

            qemu_fdt_setprop(fdt, node, "reg", reg, len);
        }
    }
    if (fdt_path_offset(fdt, gic) >= 0) {
        qemu_fdt_setprop_cell(fdt, gic, "#redistributor-regions",
                             MACHINE(s)->smp.cpus);
    }
    for (int i = 0; i < 16; i++) {
        g_autofree char *node = g_strdup_printf("/cpus/cpu@%" PRIx64,
                                               apollo_mpidr(i));
        int offset = fdt_path_offset(fdt, node);

        if (offset < 0) {
            continue;
        }
        if (i >= MACHINE(s)->smp.cpus) {
            qemu_fdt_setprop_string(fdt, node, "status", "disabled");
        } else {
            /* Native PSCI implements WFI only, without powerdown wakeup. */
            fdt_nop_property(fdt, offset, "cpu-idle-states");
        }
    }
    for (int i = 0; i < 2; i++) {
        g_autofree char *node = g_strdup_printf("/soc/i2s@%x",
                                               0x30200000 + i * 0x10000);
        if (fdt_path_offset(fdt, node) >= 0) {
            /* No pin controller is needed by the native I2S model. */
            fdt_nop_property(fdt, fdt_path_offset(fdt, node), "pinctrl-0");
            fdt_nop_property(fdt, fdt_path_offset(fdt, node), "pinctrl-names");
            if (!s->i2s_dma) {
                fdt_nop_property(fdt, fdt_path_offset(fdt, node), "dmas");
                fdt_nop_property(fdt, fdt_path_offset(fdt, node), "dma-names");
            }
        }
    }
    /* The loader only uses the contiguous low bank for boot payloads. */
    if (high_size) {
        qemu_fdt_add_subnode(fdt, "/memory@20000000000");
        qemu_fdt_setprop_string(fdt, "/memory@20000000000", "device_type",
                                "memory");
        qemu_fdt_setprop_sized_cells(fdt, "/memory@20000000000", "reg",
                                     2, APOLLO_RAM_HIGH_BASE, 2, high_size);
    }
}

static void apollo_init(MachineState *ms)
{
    ApolloMachineState *s = APOLLO_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    uint64_t low_size = MIN(ms->ram_size, APOLLO_RAM_LOW);
    QList *regions = qlist_new();
    const hwaddr virtio_base[] = { 0x30020000, 0x30060000, 0x30080000 };
    const unsigned int virtio_spi[] = { 257, 261, 263 };

    if (ms->ram_size < 256 * MiB ||
        ms->ram_size > APOLLO_RAM_LOW + APOLLO_RAM_HIGH) {
        error_report("apollo-qvp requires 256 to 4080 MiB of RAM");
        exit(1);
    }
    memory_region_init_alias(&s->low_ram, OBJECT(s), "apollo.low-ram",
                              ms->ram, 0, low_size);
    memory_region_add_subregion(sysmem, APOLLO_RAM_BASE, &s->low_ram);
    if (ms->ram_size > low_size) {
        memory_region_init_alias(&s->high_ram, OBJECT(s), "apollo.high-ram",
                                  ms->ram, low_size, ms->ram_size - low_size);
        memory_region_add_subregion(sysmem, APOLLO_RAM_HIGH_BASE, &s->high_ram);
    }
    for (int i = 0; i < ms->smp.cpus; i++) {
        Object *cpu = object_new(ms->cpu_type);
        object_property_set_int(cpu, "mp-affinity", apollo_mpidr(i),
                                &error_fatal);
        object_property_set_int(cpu, "cntfrq", APOLLO_CLOCK, &error_fatal);
        object_property_set_bool(cpu, "has_el3", false, &error_fatal);
        object_property_set_bool(cpu, "has_el2", true, &error_fatal);
        object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_fatal);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);
        qlist_append_int(regions, 1);
    }
    s->gic = qdev_new("arm-gicv3");
    qdev_prop_set_uint32(s->gic, "revision", 3);
    qdev_prop_set_uint32(s->gic, "num-cpu", ms->smp.cpus);
    qdev_prop_set_uint32(s->gic, "num-irq", APOLLO_SPI_COUNT + 32);
    qdev_prop_set_array(s->gic, "redist-region-count", regions);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 0, APOLLO_GICD);
    for (int i = 0; i < ms->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(qemu_get_cpu(i));
        int base = APOLLO_SPI_COUNT + i * GIC_INTERNAL;
        const int timer_irq[] = { ARCH_TIMER_NS_EL1_IRQ, ARCH_TIMER_VIRT_IRQ,
            ARCH_TIMER_NS_EL2_IRQ, ARCH_TIMER_S_EL1_IRQ,
            ARCH_TIMER_NS_EL2_VIRT_IRQ, ARCH_TIMER_S_EL2_IRQ,
            ARCH_TIMER_S_EL2_VIRT_IRQ };
        sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), i + 1,
                        APOLLO_GICR + i * APOLLO_GICR_STRIDE);
        for (int irq = 0; irq < ARRAY_SIZE(timer_irq); irq++) {
            qdev_connect_gpio_out(cpu, irq,
                                  qdev_get_gpio_in(s->gic,
                                                   base + timer_irq[irq]));
        }
        qdev_connect_gpio_out_named(cpu, "gicv3-maintenance-interrupt", 0,
                                   qdev_get_gpio_in(s->gic,
                                                    base + ARCH_GIC_MAINT_IRQ));
        qdev_connect_gpio_out_named(cpu, "pmu-interrupt", 0,
                                   qdev_get_gpio_in(s->gic,
                                                    base + VIRTUAL_PMU_IRQ));
        for (int irq = 0; irq < 4; irq++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), i + irq * ms->smp.cpus,
                               qdev_get_gpio_in(cpu, irq));
        }
    }
    pl011_create(0x1a400000, qdev_get_gpio_in(s->gic, 52), serial_hd(0));
    sysbus_create_simple("pl031", 0x300d0000, qdev_get_gpio_in(s->gic, 268));
    apollo_create_fdt(s);
    apollo_create_audio(s);
    for (int i = 0; i < ARRAY_SIZE(virtio_base); i++) {
        DeviceState *dev = qdev_new("virtio-mmio");
        g_autofree char *node = g_strdup_printf("/virtio@%" PRIx64,
                                               virtio_base[i]);
        qdev_prop_set_bit(dev, "force-legacy", false);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, virtio_base[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(s->gic, virtio_spi[i]));
        apollo_fdt_device(s, node, "virtio,mmio", virtio_base[i],
                          0x200, virtio_spi[i]);
        qemu_fdt_setprop(s->fdt, node, "dma-coherent", NULL, 0);
    }
    if (s->ufs) {
        DeviceState *dev = qdev_new("ufs-sysbus");
        const char *node = "/ufs@30070000";

        qdev_prop_set_string(dev, "serial", "ApolloUFS");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x30070000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(s->gic, 262));
        apollo_fdt_device(s, node, "qemu,ufs-hci", 0x30070000, 0x10000, 262);
        qemu_fdt_setprop(s->fdt, node, "dma-coherent", NULL, 0);
    }
    s->bootinfo.ram_size = low_size;
    s->bootinfo.loader_start = APOLLO_RAM_BASE;
    s->bootinfo.board_id = -1;
    s->bootinfo.get_dtb = apollo_get_dtb;
    s->bootinfo.modify_dtb = apollo_modify_dtb;
    s->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    arm_load_kernel(ARM_CPU(first_cpu), ms, &s->bootinfo);
}

static bool apollo_get_ufs(Object *obj, Error **errp)
{
    return APOLLO_MACHINE(obj)->ufs;
}

static void apollo_set_ufs(Object *obj, bool value, Error **errp)
{
    APOLLO_MACHINE(obj)->ufs = value;
}

static bool apollo_get_i2s_dma(Object *obj, Error **errp)
{
    return APOLLO_MACHINE(obj)->i2s_dma;
}

static void apollo_set_i2s_dma(Object *obj, bool value, Error **errp)
{
    APOLLO_MACHINE(obj)->i2s_dma = value;
}

static void apollo_instance_init(Object *obj)
{
    APOLLO_MACHINE(obj)->i2s_dma = true;
}

static void apollo_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->desc = "Apollo application-processor Linux platform";
    mc->init = apollo_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a720ae");
    mc->default_ram_size = APOLLO_RAM_LOW + APOLLO_RAM_HIGH;
    mc->default_ram_id = "apollo.ram";
    mc->default_cpus = 4;
    mc->max_cpus = 16;
    mc->no_cdrom = true;
    mc->no_floppy = true;
    object_class_property_add_bool(oc, "ufs", apollo_get_ufs, apollo_set_ufs);
    object_class_property_set_description(oc, "ufs",
        "Enable the Apollo UFS controller at 0x30070000");
    object_class_property_add_bool(oc, "i2s-dma", apollo_get_i2s_dma,
                                   apollo_set_i2s_dma);
    object_class_property_set_description(oc, "i2s-dma",
        "Describe I2S DMA in the generated DT (off selects Linux PIO)");
}

static const TypeInfo apollo_machine_type = {
    .name = TYPE_APOLLO_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ApolloMachineState),
    .class_init = apollo_class_init,
    .instance_init = apollo_instance_init,
    .interfaces = aarch64_machine_interfaces,
};

static void apollo_register_types(void)
{
    type_register_static(&apollo_machine_type);
}
type_init(apollo_register_types)
