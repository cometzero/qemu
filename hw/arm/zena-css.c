/*
 * Zena CSS primary compute domain, for local Linux development.
 *
 * This is a functional AP-only machine. It does not implement the RSE/SI
 * boot chain, physical cache hierarchy, lockstep, or power controllers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/arm/boot.h"
#include "hw/arm/bsa.h"
#include "hw/arm/fdt.h"
#include "hw/arm/smmuv3.h"
#include "hw/arm/zena-css-full.h"
#include "hw/arm/zena-css-power.h"
#include "hw/cpu/cluster.h"
#include "hw/char/pl011.h"
#include "hw/core/boards.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/intc/arm_gicv3_its_common.h"
#include "hw/intc/arm-gic720ae-multiview.h"
#include "hw/misc/arm-dsu120ae.h"
#include "hw/misc/arm-cmn-s3.h"
#include "hw/pci-host/gpex.h"
#include "hw/ufs/ufs-sysbus.h"
#include "hw/virtio/virtio-mmio.h"
#include "migration/blocker.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/device_tree.h"
#include "system/numa.h"
#include "system/qtest.h"
#include "system/system.h"
#include "system/tcg.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-features.h"
#include "target/arm/gtimer.h"

#define TYPE_ZENA_CSS_MACHINE MACHINE_TYPE_NAME("zena-css")
OBJECT_DECLARE_SIMPLE_TYPE(ZenaCSSMachineState, ZENA_CSS_MACHINE)

#define ZENA_RAM_BASE       0x80000000ULL
#define ZENA_RAM_SIZE       (2 * GiB)
#define ZENA_UART_BASE      0x1a400000
#define ZENA_GIC_DIST_BASE  0x20800000
#define ZENA_GIC_ITS_BASE   0x20840000
#define ZENA_GIC_REDIST_BASE 0x20880000
#define ZENA_RTC_BASE       0x300d0000
#define ZENA_SMMU_BASE      0x1c0000000ULL
#define ZENA_SMMU_SPI       65
#define ZENA_PCIE_ECAM      0x10000000000ULL
#define ZENA_PCIE_MMIO      0x60000000ULL
#define ZENA_PCIE_MMIO_HIGH 0x10100000000ULL
#define ZENA_COUNTER_HZ     125000000
#define ZENA_UART_CLOCK_HZ  24000000
#define ZENA_NUM_SPI        960
#define ZENA_UART_SPI       52
#define ZENA_RTC_SPI        268
#define ZENA_UFS_BASE       0x09000000
#define ZENA_UFS_SPI        284
#define ZENA_PMU_INTID      23
#define ZENA_CORES_PER_CLUSTER 4
#define ZENA_MAX_CLUSTERS      4

static void zena_parse_smp_config(MachineState *ms,
                                  const SMPConfiguration *config, Error **errp)
{
    SMPConfiguration topology = *config;
    unsigned max_cpus = config->has_maxcpus ? config->maxcpus :
                        config->has_cpus ? config->cpus : 0;

    /* Leave unsupported CPU counts to the normal topology/count checks. */
    if (max_cpus && max_cpus != 4 && max_cpus != 16) {
        machine_parse_smp_config(ms, config, errp);
        return;
    }

    /* Fill omissions only: an explicit, incompatible topology must fail. */
    if (!topology.has_sockets) {
        topology.has_sockets = true;
        topology.sockets = 1;
    }
    if (!topology.has_clusters) {
        topology.has_clusters = true;
        topology.clusters = max_cpus ? max_cpus / ZENA_CORES_PER_CLUSTER : 1;
    }
    if (!topology.has_cores) {
        topology.has_cores = true;
        topology.cores = ZENA_CORES_PER_CLUSTER;
    }
    if (!topology.has_threads) {
        topology.has_threads = true;
        topology.threads = 1;
    }
    machine_parse_smp_config(ms, &topology, errp);
}

struct ZenaCSSMachineState {
    MachineState parent_obj;
    ZenaAPDomain *ap;
    Error *migration_blocker;
    bool power_control;
};

struct ZenaAPDomain {
    MachineState *ms;
    Object *parent;
    MemoryRegion *root;
    unsigned ncpu;
    unsigned serial_index;
    bool clusters;
    ARMCPU *cpu[ZENA_CORES_PER_CLUSTER * ZENA_MAX_CLUSTERS];
    struct arm_boot_info bootinfo;
    DeviceState *gic;
    DeviceState *gic_views;
    int fdt_size;
    uint32_t gic_phandle;
    uint32_t clock_phandle;
    uint32_t its_phandle;
    uint32_t smmu_phandle;
    PCIBus *pci_bus;
    MemoryRegion uart_aliases[ZENA_PRIMECELL_ALIASES];
    MemoryRegion rtc_aliases[ZENA_PRIMECELL_ALIASES];
    MemoryRegion pcie_ecam;
    MemoryRegion pcie_mmio;
    MemoryRegion pcie_mmio_high;
};

static const struct {
    const char *id;
    hwaddr base;
    unsigned spi;
} zena_virtio[] = {
    { "zena-virtio-blk0", 0x30020000, 257 },
    { "zena-virtio-net0", 0x30060000, 261 },
    { "zena-virtio-rng0", 0x30080000, 263 },
    /* Additional reference FVP media slots remain empty unless attached. */
    { "zena-virtio-blk1", 0x30030000, 258 },
    { "zena-virtio-blk2", 0x30040000, 259 },
    { "zena-virtio-blk3", 0x30050000, 260 },
};

static const CPUArchIdList *zena_possible_cpu_arch_ids(MachineState *ms)
{
    if (!ms->possible_cpus) {
        ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) +
                                      ms->smp.max_cpus * sizeof(CPUArchId));
        ms->possible_cpus->len = ms->smp.max_cpus;
        for (unsigned i = 0; i < ms->smp.max_cpus; i++) {
            CPUArchId *id = &ms->possible_cpus->cpus[i];

            id->type = ms->cpu_type;
            /* RD-Aspen uses Aff2 for the cluster and Aff1 for the core. */
            id->arch_id = ((uint64_t)(i / ZENA_CORES_PER_CLUSTER) << 16) |
                          ((uint64_t)(i % ZENA_CORES_PER_CLUSTER) << 8);
            id->props.has_socket_id = true;
            id->props.socket_id = 0;
            id->props.has_cluster_id = true;
            id->props.cluster_id = i / ZENA_CORES_PER_CLUSTER;
            id->props.has_core_id = true;
            id->props.core_id = i % ZENA_CORES_PER_CLUSTER;
            id->props.has_thread_id = true;
            id->props.thread_id = 0;
        }
    }
    return ms->possible_cpus;
}

static CpuInstanceProperties zena_cpu_index_to_props(MachineState *ms,
                                                    unsigned cpu_index)
{
    return zena_possible_cpu_arch_ids(ms)->cpus[cpu_index].props;
}

static void zena_create_fdt(ZenaAPDomain *s)
{
    MachineState *ms = s->ms;
    void *fdt;

    ms->fdt = create_device_tree(&s->fdt_size);
    if (!ms->fdt) {
        error_report("zena-css: cannot create device tree");
        exit(1);
    }
    fdt = ms->fdt;
    s->gic_phandle = qemu_fdt_alloc_phandle(fdt);
    s->clock_phandle = qemu_fdt_alloc_phandle(fdt);

    qemu_fdt_setprop_string(fdt, "/", "model", "QEMU Zena CSS AP domain");
    qemu_fdt_setprop_string(fdt, "/", "compatible", "qemu,zena-css-ap");
    qemu_fdt_setprop_cell(fdt, "/", "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "#size-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "interrupt-parent", s->gic_phandle);
    qemu_fdt_add_subnode(fdt, "/chosen");
    qemu_fdt_add_subnode(fdt, "/aliases");

    qemu_fdt_add_subnode(fdt, "/clk24mhz");
    qemu_fdt_setprop_cell(fdt, "/clk24mhz", "phandle", s->clock_phandle);
    qemu_fdt_setprop_string(fdt, "/clk24mhz", "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(fdt, "/clk24mhz", "#clock-cells", 0);
    qemu_fdt_setprop_cell(fdt, "/clk24mhz", "clock-frequency",
                          ZENA_UART_CLOCK_HZ);

    qemu_fdt_add_subnode(fdt, "/timer");
    qemu_fdt_setprop_string(fdt, "/timer", "compatible", "arm,armv8-timer");
    qemu_fdt_setprop_cells(fdt, "/timer", "interrupts",
                          GIC_FDT_IRQ_TYPE_PPI, 13, GIC_FDT_IRQ_FLAGS_LEVEL_HI,
                          GIC_FDT_IRQ_TYPE_PPI, 14, GIC_FDT_IRQ_FLAGS_LEVEL_HI,
                          GIC_FDT_IRQ_TYPE_PPI, 11, GIC_FDT_IRQ_FLAGS_LEVEL_HI,
                          GIC_FDT_IRQ_TYPE_PPI, 10, GIC_FDT_IRQ_FLAGS_LEVEL_HI,
                          GIC_FDT_IRQ_TYPE_PPI, 12, GIC_FDT_IRQ_FLAGS_LEVEL_HI);
    qemu_fdt_setprop(fdt, "/timer", "always-on", NULL, 0);

    qemu_fdt_add_subnode(fdt, "/pmu");
    qemu_fdt_setprop_string(fdt, "/pmu", "compatible", "arm,armv8-pmuv3");
    qemu_fdt_setprop_cells(fdt, "/pmu", "interrupts", GIC_FDT_IRQ_TYPE_PPI,
                          ZENA_PMU_INTID - 16, GIC_FDT_IRQ_FLAGS_LEVEL_HI);
}

static void zena_create_cpus(ZenaAPDomain *s, MemoryRegion *sysmem)
{
    MachineState *ms = s->ms;
    const CPUArchIdList *ids =
        MACHINE_GET_CLASS(ms)->possible_cpu_arch_ids(ms);
    DeviceState *dsu[ZENA_MAX_CLUSTERS];
    DeviceState *clusters[ZENA_MAX_CLUSTERS] = {};
    void *fdt = ms->fdt;

    for (unsigned i = 0; i < (s->ncpu / ZENA_CORES_PER_CLUSTER); i++) {
        g_autofree char *name = g_strdup_printf("dsu%u", i);

        dsu[i] = qdev_new(TYPE_ARM_DSU120AE);
        qdev_prop_set_uint32(dsu[i], "num-cores", ZENA_CORES_PER_CLUSTER);
        qdev_prop_set_uint64(dsu[i], "affinity", (uint64_t)i << 16);
        object_property_add_child(s->parent, name, OBJECT(dsu[i]));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dsu[i]), &error_fatal);
        if (s->clusters) {
            g_autofree char *cname = g_strdup_printf("cluster%u", i);

            clusters[i] = qdev_new(TYPE_CPU_CLUSTER);
            object_property_add_child(s->parent, cname, OBJECT(clusters[i]));
            qdev_prop_set_uint32(clusters[i], "cluster-id", i);
        }
    }

    qemu_fdt_add_subnode(fdt, "/cpus");
    qemu_fdt_setprop_cell(fdt, "/cpus", "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/cpus", "#size-cells", 0);
    qemu_fdt_add_subnode(fdt, "/cpus/cpu-map");
    for (int i = (s->ncpu / ZENA_CORES_PER_CLUSTER) - 1; i >= 0; i--) {
        g_autofree char *node = g_strdup_printf("/cpus/cpu-map/cluster%d", i);

        qemu_fdt_add_subnode(fdt, node);
    }

    for (unsigned i = 0; i < s->ncpu; i++) {
        Object *cpuobj = object_new(ms->cpu_type);
        g_autofree char *name = g_strdup_printf("cpu%u", i);

        Object *parent = s->clusters ?
            OBJECT(clusters[i / ZENA_CORES_PER_CLUSTER]) : s->parent;

        object_property_add_child(parent, name, cpuobj);
        object_property_set_int(cpuobj, "mp-affinity", ids->cpus[i].arch_id,
                                &error_fatal);
        /* FVP AP MPIDR: MT=1, Aff2=cluster, Aff1=core, Aff0=0. */
        qdev_prop_set_bit(DEVICE(cpuobj), "mp-is-mt", true);
        qdev_prop_set_uint64(DEVICE(cpuobj), "cntfrq", ZENA_COUNTER_HZ);
        object_property_set_link(cpuobj, "memory", OBJECT(sysmem),
                                 &error_fatal);
        object_property_set_link(cpuobj, "secure-memory", OBJECT(sysmem),
                                 &error_fatal);
        object_property_set_link(cpuobj, "ras-dsu",
                                 OBJECT(dsu[i / ZENA_CORES_PER_CLUSTER]),
                                 &error_fatal);
        CPU(cpuobj)->cpu_index = i;
        numa_cpu_pre_plug(&ids->cpus[i], DEVICE(cpuobj), &error_fatal);
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        s->cpu[i] = ARM_CPU(cpuobj);
        object_unref(cpuobj);
    }

    if (s->clusters) {
        for (unsigned i = 0; i < s->ncpu / ZENA_CORES_PER_CLUSTER; i++) {
            qdev_realize_and_unref(clusters[i], NULL, &error_fatal);
        }
    }

    /* libfdt inserts nodes first; keep Linux's CPU enumeration ascending. */
    for (int i = s->ncpu - 1; i >= 0; i--) {
        g_autofree char *node = g_strdup_printf("/cpus/cpu@%" PRIx64,
                                               ids->cpus[i].arch_id);
        g_autofree char *map = g_strdup_printf(
            "/cpus/cpu-map/cluster%d/core%d", i / ZENA_CORES_PER_CLUSTER,
            i % ZENA_CORES_PER_CLUSTER);
        uint32_t phandle = qemu_fdt_alloc_phandle(fdt);

        qemu_fdt_add_subnode(fdt, node);
        qemu_fdt_setprop_cell(fdt, node, "phandle", phandle);
        qemu_fdt_setprop_string(fdt, node, "device_type", "cpu");
        qemu_fdt_setprop_string(fdt, node, "compatible", "arm,cortex-a720ae");
        qemu_fdt_setprop_string(fdt, node, "enable-method", "psci");
        qemu_fdt_setprop_u64(fdt, node, "reg", ids->cpus[i].arch_id);
        qemu_fdt_add_subnode(fdt, map);
        qemu_fdt_setprop_cell(fdt, map, "cpu", phandle);
    }
}

static void zena_create_gic(ZenaAPDomain *s, bool direct_boot)
{
    MachineState *ms = s->ms;
    unsigned ncpu = s->ncpu;
    DeviceState *its, *views;
    SysBusDevice *gicbus;
    QList *counts = qlist_new();
    uint64_t reg[(ZENA_CORES_PER_CLUSTER * ZENA_MAX_CLUSTERS + 1) * 4];
    void *fdt = ms->fdt;
    const char *node = "/interrupt-controller@20800000";
    const char *itsnode = "/interrupt-controller@20800000/its@20840000";
    static const unsigned timer_irq[] = {
        [GTIMER_PHYS] = ARCH_TIMER_NS_EL1_IRQ,
        [GTIMER_VIRT] = ARCH_TIMER_VIRT_IRQ,
        [GTIMER_HYP] = ARCH_TIMER_NS_EL2_IRQ,
        [GTIMER_SEC] = ARCH_TIMER_S_EL1_IRQ,
        [GTIMER_HYPVIRT] = ARCH_TIMER_NS_EL2_VIRT_IRQ,
        [GTIMER_S_EL2_PHYS] = ARCH_TIMER_S_EL2_IRQ,
        [GTIMER_S_EL2_VIRT] = ARCH_TIMER_S_EL2_VIRT_IRQ,
    };
    static const unsigned cpu_irq[] = {
        ARM_CPU_IRQ, ARM_CPU_FIQ, ARM_CPU_VIRQ, ARM_CPU_VFIQ,
        ARM_CPU_NMI, ARM_CPU_VINMI,
    };

    s->gic = qdev_new(TYPE_ARM_GIC720AE);
    if (s->clusters) {
        object_property_add_child(s->parent, "gic", OBJECT(s->gic));
    }
    qdev_prop_set_uint32(s->gic, "revision", 4);
    qdev_prop_set_uint32(s->gic, "minor-revision", 1);
    qdev_prop_set_uint32(s->gic, "num-cpu", ncpu);
    qdev_prop_set_uint32(s->gic, "num-irq", ZENA_NUM_SPI + GIC_INTERNAL);
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    qdev_prop_set_bit(s->gic, "has-lpi", true);
    qdev_prop_set_bit(s->gic, "has-nmi",
                     cpu_isar_feature(aa64_nmi, s->cpu[0]));
    object_property_set_link(OBJECT(s->gic), "sysmem",
                             OBJECT(s->root), &error_fatal);
    /* Each OS-view redistributor is a separate FVP discovery region. */
    for (unsigned i = 0; i < ncpu; i++) {
        qlist_append_int(counts, 1);
    }
    qdev_prop_set_array(s->gic, "redist-region-count", counts);
    gicbus = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);

    for (unsigned i = 0; i < ncpu; i++) {
        DeviceState *cpu = DEVICE(s->cpu[i]);
        unsigned base = ZENA_NUM_SPI + i * GIC_INTERNAL;

        for (unsigned j = 0; j < ARRAY_SIZE(timer_irq); j++) {
            qdev_connect_gpio_out(cpu, j, qdev_get_gpio_in(s->gic,
                                                   base + timer_irq[j]));
        }
        qdev_connect_gpio_out_named(cpu, "gicv3-maintenance-interrupt", 0,
                    qdev_get_gpio_in(s->gic, base + ARCH_GIC_MAINT_IRQ));
        qdev_connect_gpio_out_named(cpu, "pmu-interrupt", 0,
                    qdev_get_gpio_in(s->gic, base + ZENA_PMU_INTID));
        /* Guide table 9-33; QEMU GPIO levels mean asserted, not pin voltage. */
        qdev_connect_gpio_out_named(cpu, "ras-eri", 0,
                    qdev_get_gpio_in(s->gic, base + 16));
        qdev_connect_gpio_out_named(cpu, "ras-fhi", 0,
                    qdev_get_gpio_in(s->gic, base + 17));
        if (i % ZENA_CORES_PER_CLUSTER == 0) {
            ARMDSU120AEState *dsu = ARM_DSU120AE(s->cpu[i]->ras_dsu);

            /* Guide table 9-35: cluster PMU SPI offsets 184..187. */
            sysbus_connect_irq(SYS_BUS_DEVICE(dsu->pmu), 0,
                qdev_get_gpio_in(s->gic, 184 + i / ZENA_CORES_PER_CLUSTER));
        }
        for (unsigned j = 0; j < ARRAY_SIZE(cpu_irq); j++) {
            sysbus_connect_irq(gicbus, i + j * ncpu,
                               qdev_get_gpio_in(cpu, cpu_irq[j]));
        }
    }

    its = qdev_new(TYPE_ARM_GICV3_ITS);
    if (s->clusters) {
        object_property_add_child(s->parent, "its", OBJECT(its));
    }
    object_property_set_link(OBJECT(its), "parent-gicv3", OBJECT(s->gic),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(its), &error_fatal);
    views = qdev_new(TYPE_ARM_GIC720AE_MULTIVIEW);
    s->gic_views = views;
    object_property_add_child(s->parent, "gic-views", OBJECT(views));
    object_property_set_link(OBJECT(views), "gic", OBJECT(s->gic),
                             &error_fatal);
    object_property_set_link(OBJECT(views), "its", OBJECT(its), &error_fatal);
    qdev_prop_set_bit(views, "direct-boot", direct_boot);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(views), &error_fatal);
    for (unsigned i = 0; i < 4; i++) {
        memory_region_add_subregion(s->root,
            0x20000000 + i * GIC720AE_VIEW_SIZE,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(views), i));
    }

    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop_string(fdt, node, "compatible", "arm,gic-v3");
    qemu_fdt_setprop_cell(fdt, node, "phandle", s->gic_phandle);
    qemu_fdt_setprop_cell(fdt, node, "#interrupt-cells", 3);
    qemu_fdt_setprop_cell(fdt, node, "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, node, "#size-cells", 2);
    qemu_fdt_setprop(fdt, node, "interrupt-controller", NULL, 0);
    qemu_fdt_setprop(fdt, node, "ranges", NULL, 0);
    reg[0] = reg[2] = 2;
    reg[1] = ZENA_GIC_DIST_BASE;
    reg[3] = 0x10000;
    for (unsigned i = 0; i < ncpu; i++) {
        reg[(i + 1) * 4] = reg[(i + 1) * 4 + 2] = 2;
        reg[(i + 1) * 4 + 1] = ZENA_GIC_REDIST_BASE +
                                i * GICV4_REDIST_SIZE;
        reg[(i + 1) * 4 + 3] = GICV4_REDIST_SIZE;
    }
    qemu_fdt_setprop_sized_cells_from_array(fdt, node, "reg",
                                           (ncpu + 1) * 2, reg);
    qemu_fdt_setprop_cell(fdt, node, "#redistributor-regions", ncpu);
    qemu_fdt_setprop_u64(fdt, node, "redistributor-stride", GICV4_REDIST_SIZE);
    qemu_fdt_setprop_cells(fdt, node, "interrupts", GIC_FDT_IRQ_TYPE_PPI,
                          ARCH_GIC_MAINT_IRQ - 16, GIC_FDT_IRQ_FLAGS_LEVEL_HI);
    qemu_fdt_add_subnode(fdt, itsnode);
    qemu_fdt_setprop_string(fdt, itsnode, "compatible", "arm,gic-v3-its");
    s->its_phandle = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_setprop_cell(fdt, itsnode, "phandle", s->its_phandle);
    qemu_fdt_setprop_cell(fdt, itsnode, "#msi-cells", 1);
    qemu_fdt_setprop(fdt, itsnode, "msi-controller", NULL, 0);
    qemu_fdt_setprop_sized_cells(fdt, itsnode, "reg", 2, ZENA_GIC_ITS_BASE,
                    2, memory_region_size(sysbus_mmio_get_region(
                                              SYS_BUS_DEVICE(its), 0)));
}

static void zena_add_peripheral_dt(ZenaAPDomain *s, const char *node,
                                   hwaddr base, hwaddr size, unsigned spi)
{
    void *fdt = s->ms->fdt;

    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop_sized_cells(fdt, node, "reg", 2, base, 2, size);
    qemu_fdt_setprop_cells(fdt, node, "interrupts", GIC_FDT_IRQ_TYPE_SPI, spi,
                          GIC_FDT_IRQ_FLAGS_LEVEL_HI);
}

void zena_ap_map_primecell(MemoryRegion *root, Object *owner,
                           MemoryRegion *native, MemoryRegion *aliases,
                           hwaddr base)
{
    assert(memory_region_size(native) == 0x1000);
    memory_region_add_subregion(root, base, native);
    /* FVP repeats the complete native register bank, including the IDs. */
    for (unsigned i = 0; i < ZENA_PRIMECELL_ALIASES; i++) {
        g_autofree char *name = g_strdup_printf("%s-page%u",
                                                memory_region_name(native),
                                                i + 1);

        memory_region_init_alias(&aliases[i], owner, name, native, 0, 0x1000);
        memory_region_add_subregion(root, base + (i + 1) * 0x1000,
                                    &aliases[i]);
    }
}

static void zena_create_uart(ZenaAPDomain *s)
{
    DeviceState *dev = qdev_new(TYPE_PL011);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    void *fdt = s->ms->fdt;
    const char *node = "/pl011@1a400000";
    const char compat[] = "arm,pl011\0arm,primecell";
    const char clocks[] = "uartclk\0apb_pclk";

    qdev_prop_set_chr(dev, "chardev", serial_hd(s->serial_index));
    sysbus_realize_and_unref(bus, &error_fatal);
    zena_ap_map_primecell(s->root, s->parent, sysbus_mmio_get_region(bus, 0),
                          s->uart_aliases, ZENA_UART_BASE);
    sysbus_connect_irq(bus, 0, qdev_get_gpio_in(s->gic, ZENA_UART_SPI));
    zena_add_peripheral_dt(s, node, ZENA_UART_BASE, ZENA_PRIMECELL_SIZE,
                          ZENA_UART_SPI);
    qemu_fdt_setprop(fdt, node, "compatible", compat, sizeof(compat));
    qemu_fdt_setprop_cells(fdt, node, "clocks",
                          s->clock_phandle, s->clock_phandle);
    qemu_fdt_setprop(fdt, node, "clock-names", clocks, sizeof(clocks));
    qemu_fdt_setprop_string(fdt, "/aliases", "serial0", node);
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", node);
}

static void zena_create_rtc(ZenaAPDomain *s)
{
    DeviceState *dev = qdev_new("pl031");
    const char *node = "/pl031@300d0000";
    const char compat[] = "arm,pl031\0arm,primecell";
    void *fdt = s->ms->fdt;

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    zena_ap_map_primecell(s->root, s->parent,
                          sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
                          s->rtc_aliases, ZENA_RTC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                        qdev_get_gpio_in(s->gic, ZENA_RTC_SPI));
    zena_add_peripheral_dt(s, node, ZENA_RTC_BASE, ZENA_PRIMECELL_SIZE,
                          ZENA_RTC_SPI);
    qemu_fdt_setprop(fdt, node, "compatible", compat, sizeof(compat));
    qemu_fdt_setprop_cell(fdt, node, "clocks", s->clock_phandle);
    qemu_fdt_setprop_string(fdt, node, "clock-names", "apb_pclk");
}

static void zena_create_virtio(ZenaAPDomain *s)
{
    for (unsigned i = 0; i < ARRAY_SIZE(zena_virtio); i++) {
        DeviceState *dev = qdev_new(TYPE_VIRTIO_MMIO);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);
        g_autofree char *node = g_strdup_printf("/virtio_mmio@%" PRIx64,
                                               zena_virtio[i].base);

        /* The child bus is named <id>.0 by qbus_init(). */
        dev->id = g_strdup(zena_virtio[i].id);
        qdev_prop_set_bit(dev, "force-legacy", false);
        sysbus_realize_and_unref(bus, &error_fatal);
        memory_region_add_subregion(s->root, zena_virtio[i].base,
                                    sysbus_mmio_get_region(bus, 0));
        sysbus_connect_irq(bus, 0,
                          qdev_get_gpio_in(s->gic, zena_virtio[i].spi));
        zena_add_peripheral_dt(s, node, zena_virtio[i].base,
                              memory_region_size(
                                          sysbus_mmio_get_region(bus, 0)),
                              zena_virtio[i].spi);
        qemu_fdt_setprop_string(s->ms->fdt, node, "compatible",
                                "virtio,mmio");
        qemu_fdt_setprop(s->ms->fdt, node, "dma-coherent", NULL, 0);
    }
}

qemu_irq zena_ap_create_ufs(ZenaAPDomain *s)
{
    const char *node = "/ufs@9000000";
    DeviceState *dev = qdev_new(TYPE_SYSBUS_UFS);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    MemoryRegion *mmio;

    /* The UFS bus takes the controller ID as its name. */
    dev->id = g_strdup("ufs0");
    object_property_add_child(s->parent, dev->id, OBJECT(dev));
    qdev_prop_set_bit(dev, "model-link", true);
    sysbus_realize_and_unref(bus, &error_fatal);
    mmio = sysbus_mmio_get_region(bus, 0);
    memory_region_add_subregion(s->root, ZENA_UFS_BASE, mmio);
    sysbus_connect_irq(bus, 0, zena_ap_irq(s, ZENA_UFS_SPI));
    zena_add_peripheral_dt(s, node, ZENA_UFS_BASE, memory_region_size(mmio),
                           ZENA_UFS_SPI);
    qemu_fdt_setprop_string(s->ms->fdt, node, "compatible", "qemu,ufs-hci");
    qemu_fdt_setprop_cell(s->ms->fdt, node, "lanes-per-direction", 1);
    qemu_fdt_setprop(s->ms->fdt, node, "dma-coherent", NULL, 0);
    return qdev_get_gpio_in_named(dev, "ap-reset", 0);
}

static void zena_create_pcie(ZenaAPDomain *s)
{
    DeviceState *dev = qdev_new(TYPE_GPEX_HOST);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    void *fdt = s->ms->fdt;
    const char *node = "/pcie@10000000000";
    MemoryRegion *mmio;

    object_property_add_child(s->parent, "pcie", OBJECT(dev));
    sysbus_realize_and_unref(bus, &error_fatal);
    s->pci_bus = PCI_HOST_BRIDGE(dev)->bus;
    memory_region_init_alias(&s->pcie_ecam, OBJECT(dev), "zena-pcie-ecam",
                             sysbus_mmio_get_region(bus, 0), 0, 256 * MiB);
    memory_region_add_subregion(s->root, ZENA_PCIE_ECAM, &s->pcie_ecam);
    mmio = sysbus_mmio_get_region(bus, 1);
    memory_region_init_alias(&s->pcie_mmio, OBJECT(dev), "zena-pcie-mmio",
                             mmio, ZENA_PCIE_MMIO, 512 * MiB);
    memory_region_add_subregion(s->root, ZENA_PCIE_MMIO, &s->pcie_mmio);
    memory_region_init_alias(&s->pcie_mmio_high, OBJECT(dev),
                             "zena-pcie-mmio-high", mmio,
                             ZENA_PCIE_MMIO_HIGH, 512 * MiB);
    memory_region_add_subregion(s->root, ZENA_PCIE_MMIO_HIGH,
                                &s->pcie_mmio_high);

    /* Guide table 9-13 ECAM0; endpoints use MSI through the AP ITS. */
    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop_string(fdt, node, "compatible", "pci-host-ecam-generic");
    qemu_fdt_setprop_string(fdt, node, "device_type", "pci");
    qemu_fdt_setprop_cell(fdt, node, "#address-cells", 3);
    qemu_fdt_setprop_cell(fdt, node, "#size-cells", 2);
    qemu_fdt_setprop_cell(fdt, node, "linux,pci-domain", 0);
    qemu_fdt_setprop_cells(fdt, node, "bus-range", 0, 255);
    qemu_fdt_setprop_sized_cells(fdt, node, "reg",
                               2, ZENA_PCIE_ECAM, 2, 256 * MiB);
    qemu_fdt_setprop_sized_cells(fdt, node, "ranges",
                               1, FDT_PCI_RANGE_MMIO, 2, ZENA_PCIE_MMIO,
                               2, ZENA_PCIE_MMIO, 2, 512 * MiB,
                               1, FDT_PCI_RANGE_MMIO_64BIT,
                               2, ZENA_PCIE_MMIO_HIGH,
                               2, ZENA_PCIE_MMIO_HIGH, 2, 512 * MiB);
    qemu_fdt_setprop_cells(fdt, node, "msi-map", 0, s->its_phandle, 0, 0x10000);
    s->smmu_phandle = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_setprop_cells(fdt, node, "iommu-map",
                          0, s->smmu_phandle, 0, 0x10000);
    qemu_fdt_setprop(fdt, node, "dma-coherent", NULL, 0);
}

static void zena_create_smmu(ZenaAPDomain *s, MemoryRegion *downstream)
{
    DeviceState *dev = qdev_new(TYPE_ARM_SMMUV3);
    DeviceState *combined = qdev_new(TYPE_OR_IRQ);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    const char *node = "/iommu@1c0000000";

    object_property_add_child(s->parent, "smmu", OBJECT(dev));
    object_property_set_str(OBJECT(dev), "stage", "nested", &error_fatal);
    object_property_set_link(OBJECT(dev), "memory", OBJECT(downstream),
                             &error_fatal);
    object_property_set_link(OBJECT(dev), "primary-bus", OBJECT(s->pci_bus),
                             &error_fatal);
    sysbus_realize_and_unref(bus, &error_fatal);
    memory_region_add_subregion(s->root, ZENA_SMMU_BASE,
                                sysbus_mmio_get_region(bus, 0));

    object_property_add_child(s->parent, "smmu-irq", OBJECT(combined));
    qdev_prop_set_uint16(combined, "num-lines", (SMMU_IRQ_GERROR + 1));
    qdev_realize_and_unref(combined, NULL, &error_fatal);
    for (unsigned i = 0; i < (SMMU_IRQ_GERROR + 1); i++) {
        sysbus_connect_irq(bus, i, qdev_get_gpio_in(combined, i));
    }
    qdev_connect_gpio_out(combined, 0,
                         qdev_get_gpio_in(s->gic, ZENA_SMMU_SPI));

    /* Describe the implemented bank within the larger FVP aperture. */
    zena_add_peripheral_dt(s, node, ZENA_SMMU_BASE,
                          memory_region_size(sysbus_mmio_get_region(bus, 0)),
                          ZENA_SMMU_SPI);
    qemu_fdt_setprop_string(s->ms->fdt, node, "compatible", "arm,smmu-v3");
    qemu_fdt_setprop_cells(s->ms->fdt, node, "interrupts",
                          GIC_FDT_IRQ_TYPE_SPI, ZENA_SMMU_SPI,
                          GIC_FDT_IRQ_FLAGS_EDGE_LO_HI);
    qemu_fdt_setprop_string(s->ms->fdt, node, "interrupt-names", "combined");
    qemu_fdt_setprop_cell(s->ms->fdt, node, "#iommu-cells", 1);
    qemu_fdt_setprop_cell(s->ms->fdt, node, "phandle",
                          s->smmu_phandle);
    qemu_fdt_setprop(s->ms->fdt, node, "dma-coherent", NULL, 0);
}

static void *zena_get_dtb(const struct arm_boot_info *info, int *size)
{
    ZenaAPDomain *s = container_of(info, ZenaAPDomain, bootinfo);
    void *fdt;

    *size = s->fdt_size;
    fdt = g_memdup2(s->ms->fdt, *size);
    if (!info->kernel_filename) {
        const char compat[] = "arm,psci-1.0\0arm,psci-0.2";

        /* Describe the Linux contract for a kernel-less dumpdtb as well. */
        qemu_fdt_add_subnode(fdt, "/psci");
        qemu_fdt_setprop(fdt, "/psci", "compatible", compat, sizeof(compat));
        qemu_fdt_setprop_string(fdt, "/psci", "method", "smc");
    }
    return fdt;
}

ZenaAPDomain *zena_ap_create(MachineState *ms, Object *parent,
                            MemoryRegion *root, unsigned ncpu,
                            unsigned serial_index, bool clusters,
                            bool direct_boot, MemoryRegion *cpu_memory)
{
    ZenaAPDomain *s = g_new0(ZenaAPDomain, 1);
    DeviceState *cmn = qdev_new(TYPE_ARM_CMN_S3);

    assert(ncpu == 4 || ncpu == 16);
    s->ms = ms;
    s->parent = parent;
    s->root = root;
    s->ncpu = ncpu;
    s->serial_index = serial_index;
    s->clusters = clusters;
    memory_region_add_subregion(root, ZENA_RAM_BASE, ms->ram);
    zena_create_fdt(s);
    zena_create_cpus(s, cpu_memory);
    zena_create_gic(s, direct_boot);
    zena_create_pcie(s);
    object_property_add_child(parent, "cmn", OBJECT(cmn));
    object_property_set_link(OBJECT(cmn), "downstream", OBJECT(root),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(cmn), &error_fatal);
    /* shortcut: local PCI-to-RN assignment, update when FVP wiring is known. */
    if (direct_boot) {
        arm_cmn_s3_boot_default(ARM_CMN_S3(cmn), 344);
    }
    zena_create_smmu(s, arm_cmn_s3_requester(ARM_CMN_S3(cmn), 344));
    memory_region_add_subregion(root, 0x100000000ULL,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(cmn), 0));
    zena_create_uart(s);
    zena_create_rtc(s);
    zena_create_virtio(s);

    s->bootinfo.ram_size = ms->ram_size;
    s->bootinfo.loader_start = ZENA_RAM_BASE;
    s->bootinfo.board_id = -1;
    s->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    s->bootinfo.get_dtb = zena_get_dtb;
    if (clusters) {
        s->bootinfo.boot_cpus = s->cpu;
        s->bootinfo.nb_boot_cpus = ncpu;
        s->bootinfo.boot_devices_root = parent;
    }
    return s;
}

void zena_ap_load_kernel(ZenaAPDomain *s)
{
    arm_load_kernel(s->cpu[0], s->ms, &s->bootinfo);
}

void zena_ap_destroy(ZenaAPDomain *s)
{
    g_free(s);
}

qemu_irq zena_ap_irq(ZenaAPDomain *s, unsigned spi)
{
    assert(spi < ZENA_NUM_SPI);
    return qdev_get_gpio_in(s->gic, spi);
}

void zena_ap_enable_cfg2_gict(ZenaAPDomain *s, qemu_irq fhi, qemu_irq eri)
{
    gic720ae_multiview_enable_gict(s->gic_views, fhi, eri);
}

DeviceState *zena_ap_gic(ZenaAPDomain *s)
{
    return s->gic;
}

static void zena_init(MachineState *ms)
{
    ZenaCSSMachineState *s = ZENA_CSS_MACHINE(ms);

    if (!tcg_enabled() && !qtest_enabled()) {
        error_report("zena-css requires TCG");
        exit(1);
    }
    if ((ms->smp.cpus != 4 && ms->smp.cpus != 16) ||
        ms->smp.max_cpus != ms->smp.cpus || ms->smp.sockets != 1 ||
        ms->smp.cores != ZENA_CORES_PER_CLUSTER ||
        ms->smp.clusters != ms->smp.cpus / ZENA_CORES_PER_CLUSTER ||
        ms->smp.threads != 1) {
        error_report("zena-css requires 4 or 16 CPUs, 4 cores per cluster, "
                     "one socket and one thread per core, without CPU hotplug");
        exit(1);
    }
    if (ms->ram_size != ZENA_RAM_SIZE || ms->maxram_size != ms->ram_size) {
        error_report("zena-css requires 2 GiB of RAM without memory hotplug");
        exit(1);
    }
    if (ms->firmware || ms->dtb) {
        error_report("zena-css supports direct Linux boot with its generated "
                     "device tree; -bios and -dtb are not supported");
        exit(1);
    }

    error_setg(&s->migration_blocker,
               "zena-css migration is not supported");
    migrate_add_blocker(&s->migration_blocker, &error_fatal);

    s->ap = zena_ap_create(ms, OBJECT(s), get_system_memory(), ms->smp.cpus,
                            0, false, true, get_system_memory());
    if (s->power_control) {
        zena_css_power_create(ms, OBJECT(s), get_system_memory(),
                              s->ap->gic, ms->smp.cpus);
    }
    zena_ap_load_kernel(s->ap);
}

static void zena_finalize(Object *obj)
{
    ZenaCSSMachineState *s = ZENA_CSS_MACHINE(obj);

    migrate_del_blocker(&s->migration_blocker);
    zena_ap_destroy(s->ap);
}

static void zena_instance_init(Object *obj)
{
    /* Match the default four-CPU profile when -smp is omitted. */
    MACHINE(obj)->smp.cores = ZENA_CORES_PER_CLUSTER;
}

static bool zena_get_power(Object *obj, Error **errp)
{
    return ZENA_CSS_MACHINE(obj)->power_control;
}

static void zena_set_power(Object *obj, bool value, Error **errp)
{
    ZENA_CSS_MACHINE(obj)->power_control = value;
}

static void zena_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a720ae"), NULL,
    };

    object_class_property_add_bool(oc, "power-control", zena_get_power,
                                   zena_set_power);
    object_class_property_set_description(oc, "power-control",
        "Enable synthetic SCMI cpufreq and thermal control service");
    mc->desc = "Zena CSS primary compute domain (AP-only Linux development)";
    mc->init = zena_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a720ae");
    mc->valid_cpu_types = cpu_types;
    mc->default_cpus = 4;
    mc->min_cpus = 4;
    mc->max_cpus = ZENA_CORES_PER_CLUSTER * ZENA_MAX_CLUSTERS;
    mc->default_ram_size = ZENA_RAM_SIZE;
    mc->default_ram_id = "zena-css.ram";
    mc->minimum_page_bits = 12;
    mc->no_cdrom = true;
    mc->block_default_type = IF_NONE;
    mc->smp_props.clusters_supported = true;
    mc->smp_parse = zena_parse_smp_config;
    mc->possible_cpu_arch_ids = zena_possible_cpu_arch_ids;
    mc->cpu_index_to_instance_props = zena_cpu_index_to_props;
}

static const TypeInfo zena_type = {
    .name = TYPE_ZENA_CSS_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ZenaCSSMachineState),
    .instance_init = zena_instance_init,
    .instance_finalize = zena_finalize,
    .class_init = zena_class_init,
};

static void zena_register_types(void)
{
    type_register_static(&zena_type);
}

type_init(zena_register_types);
