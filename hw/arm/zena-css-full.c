/*
 * Zena CSS multi-domain development machine.
 *
 * Compose independent runtimes or start the experimental RSE ROM profile.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/arm/zena-css-full.h"
#include "hw/arm/zena-css-fabric.h"
#include "hw/arm/zena-css-rse.h"
#include "hw/arm/zena-css-si.h"
#include "hw/arm/zena-css-ap-cub.h"
#include "hw/arm/zena-css-rom-mhu.h"
#include "hw/timer/zena-smd-counter.h"
#include "hw/timer/zena-smd-timer.h"
#include "hw/watchdog/sbsa_gwdt.h"
#include "hw/misc/arm-mhuv3.h"
#include "hw/core/loader.h"
#include "hw/core/split-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/block/flash.h"
#include "hw/char/pl011.h"
#include "system/system.h"
#include "hw/misc/zena-rse-atu.h"
#include "hw/misc/zena-smcf.h"
#include "hw/misc/zena-ap-sbist.h"
#include "hw/misc/zena-ni710ae.h"
#include "hw/misc/arm-cmn-s3.h"
#include "hw/misc/zena-ni710ae-fmu.h"
#include "hw/misc/zena-rse-bootctrl.h"
#include "hw/intc/arm-zena-fmu.h"
#include "hw/intc/arm-gic720ae-multiview.h"
#include "hw/intc/arm-gic720ae-fmu.h"
#include "migration/blocker.h"
#include "qom/compat-properties.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/tcg.h"
#include "target/arm/cpu.h"

#define TYPE_ZENA_FULL_MACHINE MACHINE_TYPE_NAME("zena-css-full")
OBJECT_DECLARE_SIMPLE_TYPE(ZenaFullState, ZENA_FULL_MACHINE)

#define ZENA_FULL_AUX_CPUS 6
#define ZENA_FULL_RAM_SIZE (2 * GiB)
/* Model-specific SCP reset control in the existing secure SMD expansion. */
#define ZENA_SMD_AP_UFS_RESET 0x1ff00

/* A fabric ATU selects the output PAS before entering these NI ports. */
typedef struct ZenaNIBus {
    MemoryRegion root;
    MemoryRegion passthrough;
    MemoryRegion windows[4];
} ZenaNIBus;

typedef struct ZenaNIView {
    ZenaNIBus peripheral;
    ZenaNIBus smd;
    AddressSpace as;
} ZenaNIView;

struct ZenaFullState {
    MachineState parent_obj;
    MemoryRegion si_root;
    MemoryRegion rse_root;
    ZenaNIBus ap_cpu_bus;
    ZenaNIView *ni_views;
    DeviceState *ni[ZENA_NI710AE_SMD + 1];
    MemoryRegion ap_si_mailbox;
    MemoryRegion secure_uart_aliases[ZENA_PRIMECELL_ALIASES];
    MemoryRegion smd_pik;
    MemoryRegion smd_pll;
    MemoryRegion sid;
    MemoryRegion nv_counter;
    MemoryRegion counter_sync;
    MemoryRegion ap_sram;
    MemoryRegion smd_sram;
    MemoryRegion ap_high_ram;
    MemoryRegion smd_dma_root;
    AddressSpace smd_dma_as;
    AddressSpace ap_dma_as;
    AddressSpace smd_pll_as;
    uint32_t pll_period[21];
    uint32_t ros_clock[11];
    AddressSpace smd_as;
    uint32_t si_clkforce;
    uint32_t systop_ppu_imr;
    Object *ap_root;
    ZenaAPDomain *ap;
    ZenaSIDomain *si;
    ZenaRSEDomain *rse;
    ZenaFabric *fabric;
    ZenaSMDCounter *counter;
    Notifier counter_notifier;
    SBSA_GWDTState *ap_watchdog[2];
    bool rom_boot;
    bool cfg2_v2_3;
    bool ap_ufs;
    bool ap_ufs_reset_held;
    qemu_irq ap_ufs_reset;
    char *rse_flash;
    char *ap_flash;
    char *rse_otp;
    char *rse_otp_output;
    char *ap_flash_drive;
    char *rse_flash_drive;
    char *rse_provisioning;
    char *rse_firmware;
    char *rse_ns_firmware;
    char *scp_firmware;
    char *zephyr_firmware;
    Error *migration_blocker;
};

static uint64_t zena_full_counter_read(void *opaque)
{
    return zena_smd_counter_read(opaque);
}

static uint64_t zena_full_counter_deadline(void *opaque, uint64_t tick,
                                         bool after_wrap)
{
    return after_wrap ?
        zena_smd_counter_tick_to_time_after_wrap(opaque, tick) :
        zena_smd_counter_tick_to_time(opaque, tick);
}

static uint64_t zena_full_watchdog_deadline(void *opaque, uint64_t tick)
{
    return zena_smd_counter_tick_to_time(opaque, tick);
}

static void zena_full_counter_changed(Notifier *notifier, void *data)
{
    ZenaFullState *s = container_of(notifier, ZenaFullState, counter_notifier);

    /* AP and SI share the counter; the M-profile RSE has its own SysTick. */
    for (unsigned i = 0; i < MACHINE(s)->smp.cpus - 1; i++) {
        arm_gt_counter_changed(ARM_CPU(qemu_get_cpu(i)));
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->ap_watchdog); i++) {
        sbsa_gwdt_counter_changed(s->ap_watchdog[i]);
    }
}

static void zena_full_reset_ap(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static void zena_full_set_ufs_reset(ZenaFullState *s, bool asserted)
{
    if (s->ap_ufs_reset_held != asserted) {
        qemu_set_irq(s->ap_ufs_reset, asserted);
        s->ap_ufs_reset_held = asserted;
    }
}

static void zena_full_reset_smd(void *opaque)
{
    ZenaFullState *s = opaque;

    static const uint32_t reset_period[] = {
        1332, 800, 800, 1000, 832, 1000, 800, 1000, 1000, 1000, 832, 0xfffffffe,
        1000, 1000, 1000, 1000, 52082, 16000, 20000, 832, 832,
    };

    s->si_clkforce = 0;
    s->systop_ppu_imr = 0x3a;
    memcpy(s->pll_period, reset_period, sizeof(s->pll_period));
    memset(s->ros_clock, 0, sizeof(s->ros_clock));
    zena_full_set_ufs_reset(s, false);
}

static MemTxResult zena_smd_pik_read(void *opaque, hwaddr addr, uint64_t *value,
                                    unsigned size, MemTxAttrs attrs)
{
    ZenaFullState *s = opaque;

    *value = 0;
    /* SI firmware forces AxPROT[0]=0 for its Secure PPU window. */
    if (!attrs.unspecified &&
        (!attrs.secure || (addr >= 0xa00 && addr <= 0xa08 &&
                           attrs.user && !s->cfg2_v2_3))) {
        return MEMTX_ERROR;
    }
    if (addr >= 0x1fd0) {
        static const uint8_t id[] = {
            4, 0, 0, 0, 0xb6, 0xb0, 0x1b, 0x10, 0xd, 0xf0, 5, 0xb1,
        };

        *value = id[(addr - 0x1fd0) / 4];
        return MEMTX_OK;
    }
    switch (addr) {
    case 0: /* Reserved PIK word: RAZ on FVP. */
        return MEMTX_OK;
    case 0x1000: /* SMD SYSTOP PWPR */
    case 0x1008: /* PWSR */
        *value = 8; /* This boot profile keeps the management domain ON. */
        return MEMTX_OK;
    case 0x1030: /* IMR */
        *value = s->systop_ppu_imr;
        return MEMTX_OK;
    case 0x1038: /* ISR: no policy transition or input edge is generated. */
    case 0x1040: /* IESR: input edges remain masked. */
        return MEMTX_OK;
    case 0x1fb0: /* IDR0: static ON, one operating mode. */
        *value = BIT(16);
        return MEMTX_OK;
    case 0xa00:
        *value = s->si_clkforce;
        return MEMTX_OK;
    case 0xa04:
    case 0xa08:
        return MEMTX_OK; /* Write-only set/clear aliases read as zero. */
    default:
        return MEMTX_ERROR;
    }
}

static MemTxResult zena_smd_pik_write(void *opaque, hwaddr addr, uint64_t value,
                                     unsigned size, MemTxAttrs attrs)
{
    ZenaFullState *s = opaque;

    /* SI firmware forces AxPROT[0]=0 for its Secure PPU window. */
    if (!attrs.unspecified &&
        (!attrs.secure || (addr < 0x1000 && attrs.user && !s->cfg2_v2_3))) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x1000:
        /* shortcut: ON only; add power/reset effects for other modes. */
        return value == 8 ? MEMTX_OK : MEMTX_ERROR;
    case 0x1030:
        s->systop_ppu_imr = value & 0x3f;
        return MEMTX_OK;
    case 0x1038:
        return MEMTX_OK; /* W1C of an empty status register. */
    case 0x1040:
        return value == 0 ? MEMTX_OK : MEMTX_ERROR;
    default:
        break;
    }
    if (value & ~(1U << 27)) {
        return MEMTX_ERROR;
    }
    /* shortcut: fixed SI clocks; model dynamic gating for timing workloads. */
    switch (addr) {
    case 0xa04:
        s->si_clkforce |= value;
        return MEMTX_OK;
    case 0xa08:
        s->si_clkforce &= ~value;
        return MEMTX_OK;
    default:
        return MEMTX_ERROR;
    }
}

static const MemoryRegionOps zena_smd_pik_ops = {
    .read_with_attrs = zena_smd_pik_read,
    .write_with_attrs = zena_smd_pik_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* SCP's SMD expansion contains the FVP clock model and optional AP reset. */
static MemTxResult zena_smd_pll_read(void *opaque, hwaddr addr, uint64_t *value,
                                    unsigned size, MemTxAttrs attrs)
{
    ZenaFullState *s = opaque;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == ZENA_SMD_AP_UFS_RESET && s->ap_ufs) {
        *value = s->ap_ufs_reset_held;
        return MEMTX_OK;
    }
    if (addr >= 0x10004 && addr <= 0x1002c) {
        *value = s->ros_clock[(addr - 0x10004) / 4];
        return MEMTX_OK;
    }
    if (addr == 0) {
        *value = ARRAY_SIZE(s->pll_period);
        return MEMTX_OK;
    }
    if (addr > sizeof(s->pll_period)) {
        return MEMTX_OK; /* Reserved clock-bank registers read zero on FVP. */
    }
    *value = s->pll_period[addr / 4 - 1];
    return MEMTX_OK;
}

static MemTxResult zena_smd_pll_write(void *opaque, hwaddr addr, uint64_t value,
                                     unsigned size, MemTxAttrs attrs)
{
    ZenaFullState *s = opaque;

    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == ZENA_SMD_AP_UFS_RESET && s->ap_ufs) {
        if (value > 1) {
            return MEMTX_ERROR;
        }
        zena_full_set_ufs_reset(s, value);
        return MEMTX_OK;
    }
    if (addr >= 0x10004 && addr <= 0x1002c) {
        s->ros_clock[(addr - 0x10004) / 4] = value & 0xffff3;
        return MEMTX_OK;
    }
    if (addr < 4 || addr > sizeof(s->pll_period) || !(value & ~1U)) {
        return MEMTX_ERROR;
    }
    /* shortcut: immediate lock; connect clock consumers for frequency tests. */
    s->pll_period[addr / 4 - 1] = (value & ~1U) | 1;
    return MEMTX_OK;
}

static const MemoryRegionOps zena_smd_pll_ops = {
    .read_with_attrs = zena_smd_pll_read,
    .write_with_attrs = zena_smd_pll_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static MemTxResult zena_full_sid_read(void *opaque, hwaddr addr,
                                      uint64_t *value, unsigned size,
                                      MemTxAttrs attrs)
{
    static const uint8_t id[] = {
        4, 0, 0, 0, 0x3c, 0xb7, 0xb, 0, 0xd, 0xf0, 5, 0xb1,
    };

    *value = 0;
    switch (addr) {
    case 0x40:
        *value = 0x47773c; /* RD-Aspen identity observed on FVP Cfg2. */
        return MEMTX_OK;
    case 0x50: /* SOC_ID */
    case 0x60: /* NODE_ID: single chip */
    case 0x70: /* SYSTEM_CFG */
        return MEMTX_OK;
    case 0xfd0 ... 0xffc:
        *value = id[(addr - 0xfd0) / 4];
        return MEMTX_OK;
    default:
        return MEMTX_OK; /* Reserved SID aperture reads zero. */
    }
}

static MemTxResult zena_full_sid_write(void *opaque, hwaddr addr,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    return MEMTX_ERROR;
}

static const MemoryRegionOps zena_full_sid_ops = {
    .read_with_attrs = zena_full_sid_read,
    .write_with_attrs = zena_full_sid_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* Single-chip disabled sync interface: FVP identity and RAZ holes. */
static MemTxResult zena_counter_sync_read(void *opaque, hwaddr addr,
                                         uint64_t *value, unsigned size,
                                         MemTxAttrs attrs)
{
    static const uint8_t id[] = {
        4, 0, 0, 0, 0x98, 0xb0, 0x1b, 0, 0xd, 0xf0, 5, 0xb1,
    };

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    addr &= 0xfff;
    if (addr >= 0xfd0) {
        *value = id[(addr - 0xfd0) / 4];
    }
    return MEMTX_OK;
}

static MemTxResult zena_counter_sync_write(void *opaque, hwaddr addr,
                                          uint64_t value, unsigned size,
                                          MemTxAttrs attrs)
{
    /* shortcut: no secondary chip; reject synchronization configuration. */
    return MEMTX_ERROR;
}

static const MemoryRegionOps zena_counter_sync_ops = {
    .read_with_attrs = zena_counter_sync_read,
    .write_with_attrs = zena_counter_sync_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void zena_full_parse_smp(MachineState *ms,
                                 const SMPConfiguration *config, Error **errp)
{
    SMPConfiguration topology = *config;
    int64_t ncpu = config->has_cpus ? config->cpus : 22;

    if (config->has_drawers || config->has_books || config->has_sockets ||
        config->has_dies || config->has_clusters || config->has_modules ||
        config->has_cores || config->has_threads) {
        error_setg(errp, "zena-css-full requires a total CPU count without "
                   "symmetric topology options");
        return;
    }
    if ((ncpu != 10 && ncpu != 22) ||
        (config->has_maxcpus && config->maxcpus != ncpu)) {
        error_setg(errp, "zena-css-full requires 10 or 22 total CPUs "
                   "(4 or 16 AP CPUs), without CPU hotplug");
        return;
    }
    topology.has_cpus = topology.has_sockets = topology.has_cores = true;
    topology.has_threads = true;
    topology.cpus = ncpu;
    topology.sockets = topology.threads = 1;
    topology.cores = ncpu;
    machine_parse_smp_config(ms, &topology, errp);
}

static const CPUArchIdList *zena_full_possible_cpus(MachineState *ms)
{
    unsigned nap = ms->smp.cpus - ZENA_FULL_AUX_CPUS;

    if (!ms->possible_cpus) {
        ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) +
                                     ms->smp.cpus * sizeof(CPUArchId));
        ms->possible_cpus->len = ms->smp.cpus;
        for (unsigned i = 0; i < ms->smp.cpus; i++) {
            CPUArchId *id = &ms->possible_cpus->cpus[i];
            unsigned cluster, core;

            if (i < nap) {
                id->type = ARM_CPU_TYPE_NAME("cortex-a720ae");
                cluster = i / 4;
                core = i % 4;
                id->arch_id = ((uint64_t)cluster << 16) | (core << 8);
            } else if (i < nap + 5) {
                unsigned si = i - nap;

                id->type = ARM_CPU_TYPE_NAME("cortex-r82ae");
                cluster = nap / 4 + (si != 0);
                core = si ? si - 1 : 0;
                id->arch_id = si ? 0x10000 + (core << 8) : 0;
            } else {
                id->type = ARM_CPU_TYPE_NAME("cortex-m55");
                cluster = nap / 4 + 2;
                core = 0;
                /* M-profile does not expose an architectural MPIDR. */
                id->arch_id = i;
            }
            id->vcpus_count = 1;
            id->props.has_socket_id = true;
            id->props.socket_id = 0;
            id->props.has_cluster_id = true;
            id->props.cluster_id = cluster;
            id->props.has_core_id = true;
            id->props.core_id = core;
            id->props.has_thread_id = true;
            id->props.thread_id = 0;
        }
    }
    return ms->possible_cpus;
}

static CpuInstanceProperties zena_full_cpu_props(MachineState *ms,
                                                  unsigned index)
{
    return zena_full_possible_cpus(ms)->cpus[index].props;
}

static void zena_full_create_mailboxes(ZenaFullState *s)
{
    static const struct {
        const char *name;
        hwaddr ap_base, si_base;
        unsigned ap_spi, si_intid;
        bool ap_sender;
    } links[] = {
        { "ap-to-si", 0x40020000, 0x38040000, 112, 97, true },
        { "si-to-ap", 0x40050000, 0x38000000, 113, 96, false },
    };

    /* Development apertures: no programmable ATU or APU is implied. */
    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        DeviceState *dev = qdev_new(TYPE_ARM_MHUV3);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);
        unsigned ap_frame = links[i].ap_sender ? 0 : 1;

        object_property_add_child(OBJECT(s), links[i].name, OBJECT(dev));
        sysbus_realize_and_unref(bus, &error_fatal);
        memory_region_add_subregion(get_system_memory(), links[i].ap_base,
                                    sysbus_mmio_get_region(bus, ap_frame));
        memory_region_add_subregion(&s->si_root, links[i].si_base,
                                    sysbus_mmio_get_region(bus, 1 - ap_frame));
        sysbus_connect_irq(bus, ap_frame,
                            zena_ap_irq(s->ap, links[i].ap_spi));
        sysbus_connect_irq(bus, 1 - ap_frame,
                            zena_si_get_irq(s->si, links[i].si_intid));
    }
}

static void zena_full_create_rse_mailboxes(ZenaFullState *s)
{
    static const struct {
        const char *name;
        hwaddr rse_frame, si_frame;
        unsigned rse_irq, si_irq;
        bool rse_sender;
    } links[] = {
        { "rse-to-si", 0x3c000000, 0x38140000, 138, 105, true },
        { "si-to-rse", 0x3c020000, 0x38100000, 139, 104, false },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        DeviceState *dev = qdev_new(TYPE_ARM_MHUV3);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);
        unsigned rse_frame = links[i].rse_sender ? 0 : 1;

        object_property_add_child(OBJECT(s), links[i].name, OBJECT(dev));
        /* RSE/SI MHU-320AE implements eight doorbell channels. */
        qdev_prop_set_uint32(dev, "num-channels", 8);
        sysbus_realize_and_unref(bus, &error_fatal);
        memory_region_add_subregion(&s->si_root, links[i].rse_frame,
                                    sysbus_mmio_get_region(bus, rse_frame));
        memory_region_add_subregion(&s->si_root, links[i].si_frame,
                                    sysbus_mmio_get_region(bus, 1 - rse_frame));
        zena_fabric_export(s->fabric, links[i].name,
                           0x4000000000000ULL + links[i].rse_frame,
                           &s->si_root, links[i].rse_frame, 0x10000,
                           ZENA_FABRIC_SECURE);
        sysbus_connect_irq(bus, rse_frame,
                            zena_rse_get_irq(s->rse, links[i].rse_irq));
        sysbus_connect_irq(bus, 1 - rse_frame,
                            zena_si_get_irq(s->si, links[i].si_irq));
    }
}

/* FVP RoS reset counters match the deployed TF-A certificate generation. */
static MemTxResult zena_nv_counter_read(void *opaque, hwaddr addr,
                                       uint64_t *value, unsigned size,
                                       MemTxAttrs attrs)
{
    if ((!attrs.unspecified && !attrs.secure) || (addr != 0 && addr != 4)) {
        *value = 0;
        return MEMTX_ERROR;
    }
    *value = addr ? 223 : 31;
    return MEMTX_OK;
}

static MemTxResult zena_nv_counter_write(void *opaque, hwaddr addr,
                                        uint64_t value, unsigned size,
                                        MemTxAttrs attrs)
{
    /* Arm's development board plat_set_nv_ctr() treats both counters as RO. */
    return MEMTX_ERROR;
}

static const MemoryRegionOps zena_nv_counter_ops = {
    .read_with_attrs = zena_nv_counter_read,
    .write_with_attrs = zena_nv_counter_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void zena_ni_bus_init(ZenaNIBus *bus, Object *parent,
                             MemoryRegion *downstream)
{
    memory_region_init(&bus->root, parent, "cfg2-ni-bus", UINT64_MAX);
    memory_region_init_alias(&bus->passthrough, parent, "cfg2-ni-downstream",
                             downstream, 0, UINT64_MAX);
    memory_region_add_subregion(&bus->root, 0, &bus->passthrough);
}

typedef struct ZenaNIWindow {
    ZenaNI710AEProfile profile;
    unsigned apu;
    hwaddr base;
    uint64_t size;
} ZenaNIWindow;

/* TF-M css-aspen/ni_710ae_nci_apu_config.c, addresses on the target NI. */
static const ZenaNIWindow peripheral_windows[] = {
    { ZENA_NI710AE_SYSCTRL, 0x18000, 0x20000000, 0x8000000 },
    { ZENA_NI710AE_PERIPHERAL, 0x8000, 0, 0x8000000 },
    { ZENA_NI710AE_PERIPHERAL, 0x8000, 0x1a400000, 0xb0000 },
    { ZENA_NI710AE_PERIPHERAL, 0x8000, 0x1a800000, 0x70000 },
};

static const ZenaNIWindow smd_windows[] = {
    { ZENA_NI710AE_SMD, 0x1b000, 0, 0x100000000ULL },
    { ZENA_NI710AE_SMD, 0x1b000, 0x140000000ULL, 0xec0000000ULL },
    { ZENA_NI710AE_SMD, 0x27000, 0x20000d8000000ULL, 0x8000000 },
    { ZENA_NI710AE_SMD, 0x1d000, 0x2000060000000ULL, MiB },
};

static void zena_ni_bus_map(ZenaFullState *s, ZenaNIBus *bus,
                            MemoryRegion *downstream, int apuid, int secure,
                            const ZenaNIWindow *windows, unsigned count)
{
    MemoryRegion *filter = NULL;

    assert(count <= ARRAY_SIZE(bus->windows));
    for (unsigned i = 0; i < count; i++) {
        const ZenaNIWindow *w = &windows[i];

        if (i == 0 || w->apu != windows[i - 1].apu ||
            w->profile != windows[i - 1].profile) {
            filter = zena_ni710ae_filter_id(s->ni[w->profile], w->apu,
                                            downstream, apuid, secure);
        }
        memory_region_init_alias(&bus->windows[i], OBJECT(s), "cfg2-ni-window",
                                 filter, w->base, w->size);
        memory_region_add_subregion_overlap(&bus->root, w->base,
                                            &bus->windows[i], 1);
    }
}

static void zena_full_create_host_ni(ZenaFullState *s)
{
    static const struct {
        const char *name;
        hwaddr base;
        ZenaNI710AEProfile profile;
    } nodes[] = {
        { "ni-sysctrl", 0x11000000, ZENA_NI710AE_SYSCTRL },
        { "ni-peripheral", 0x12000000, ZENA_NI710AE_PERIPHERAL },
        { "ni-dsu0", 0x140e20000ULL, ZENA_NI710AE_DSU },
        { "ni-dsu1", 0x144e20000ULL, ZENA_NI710AE_DSU },
        { "ni-dsu2", 0x148e20000ULL, ZENA_NI710AE_DSU },
        { "ni-dsu3", 0x14ce20000ULL, ZENA_NI710AE_DSU },
        { "ni-smd", 0x20000d3020000ULL, ZENA_NI710AE_SMD },
    };

    static const int master_id[ZENA_MASTER_COUNT] = {
        [ZENA_MASTER_AP] = 0, [ZENA_MASTER_SMB_EXP] = 16,
        [ZENA_MASTER_SI] = 32, [ZENA_MASTER_RSE] = 62,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(nodes); i++) {
        DeviceState *dev = zena_ni710ae_create(OBJECT(s), nodes[i].name,
                                               nodes[i].profile);
        MemoryRegion *mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);

        s->ni[nodes[i].profile] = dev;
        memory_region_add_subregion(get_system_memory(), nodes[i].base, mr);
        zena_fabric_export(s->fabric, nodes[i].name, nodes[i].base,
                           get_system_memory(), nodes[i].base,
                           memory_region_size(mr), ZENA_FABRIC_SECURE);
    }
    zena_ni_bus_map(s, &s->ap_cpu_bus, get_system_memory(), 0, -1,
                    peripheral_windows, ARRAY_SIZE(peripheral_windows));
    s->ni_views = g_new0(ZenaNIView, ZENA_MASTER_COUNT * 4);
    for (unsigned m = 0; m < ZENA_MASTER_COUNT; m++) {
        for (unsigned i = 0; i < 4; i++) {
            ZenaNIView *view = &s->ni_views[m * 4 + i];
            bool secure = i < 2;
            MemoryRegion *downstream = zena_fabric_as(s->fabric, m, secure,
                                                       i & 1)->root;

            zena_ni_bus_init(&view->peripheral, OBJECT(s), downstream);
            zena_ni_bus_map(s, &view->peripheral, downstream, master_id[m],
                            secure, peripheral_windows,
                            ARRAY_SIZE(peripheral_windows));
            zena_ni_bus_init(&view->smd, OBJECT(s), &view->peripheral.root);
            zena_ni_bus_map(s, &view->smd, &view->peripheral.root, master_id[m],
                            secure, smd_windows, ARRAY_SIZE(smd_windows));
            address_space_init(&view->as, &view->smd.root, "cfg2-atu-output");
            zena_fabric_set_master_as(s->fabric, m, i, &view->as);
        }
    }
}

static void zena_full_init(MachineState *ms)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(ms);
    unsigned nap = ms->smp.cpus - ZENA_FULL_AUX_CPUS;

    if ((!tcg_enabled() && !qtest_enabled()) ||
        (nap != 4 && nap != 16) || ms->smp.max_cpus != ms->smp.cpus) {
        error_report("zena-css-full requires TCG and 10 or 22 total CPUs");
        exit(1);
    }
    if (ms->ram_size != ZENA_FULL_RAM_SIZE ||
        ms->maxram_size != ms->ram_size) {
        error_report("zena-css-full requires 2 GiB AP RAM without hotplug");
        exit(1);
    }
    if (s->cfg2_v2_3 && !s->rom_boot) {
        error_report("cfg2-v2-3 requires boot-mode=rse-rom");
        exit(1);
    }
    if ((!s->rom_boot && (s->ap_flash_drive || s->rse_flash_drive ||
                         s->rse_otp_output)) ||
        (s->ap_flash && s->ap_flash_drive) ||
        (s->rse_flash && s->rse_flash_drive)) {
        error_report("Zena persistent storage requires rse-rom; flash image "
                     "and flash drive are mutually exclusive");
        exit(1);
    }
    if ((!s->rom_boot && (ms->firmware || s->ap_flash)) || ms->dtb) {
        error_report("zena-css-full integrated-runtime uses an AP Linux "
                     "-kernel and generated DT; -bios/-dtb are unsupported");
        exit(1);
    }
    if (!s->rom_boot && !qtest_enabled() &&
        (!ms->kernel_filename || !s->rse_firmware || !s->rse_ns_firmware ||
         !s->scp_firmware || !s->zephyr_firmware)) {
        error_report("zena-css-full integrated-runtime requires -kernel, "
                     "rse-firmware, rse-ns-firmware, scp-firmware and "
                     "zephyr-firmware");
        exit(1);
    }

    if (s->rom_boot &&
        (ms->kernel_filename || ms->initrd_filename ||
         (ms->kernel_cmdline && *ms->kernel_cmdline) || s->rse_firmware ||
         s->rse_ns_firmware || s->scp_firmware || s->zephyr_firmware ||
         (!qtest_enabled() && (!ms->firmware ||
                              (!s->rse_flash && !s->rse_flash_drive))))) {
        error_report("rse-rom requires -bios and rse-flash, without "
                     "host-loaded runtime firmware");
        exit(1);
    }

    error_setg(&s->migration_blocker,
               "zena-css-full migration is not supported");
    migrate_add_blocker(&s->migration_blocker, &error_fatal);

    s->ap_root = object_new(TYPE_CONTAINER);
    object_property_add_child(OBJECT(s), "ap", s->ap_root);
    object_unref(s->ap_root);
    memory_region_init(&s->si_root, OBJECT(s), "zena-full.si", 1ULL << 40);
    memory_region_init(&s->rse_root, OBJECT(s), "zena-full.rse", 1ULL << 32);

    if (s->cfg2_v2_3) {
        object_register_sugar_prop(TYPE_ARM_ZENA_FMU, "separate-record-ack",
                                   "on", false);
        object_register_sugar_prop(ARM_CPU_TYPE_NAME("cortex-a720ae"),
                                   "x-mpam", "on", false);
        zena_ni_bus_init(&s->ap_cpu_bus, OBJECT(s), get_system_memory());
    }
    s->ap = zena_ap_create(ms, s->ap_root, get_system_memory(), nap, 0, true,
                           !s->rom_boot, s->cfg2_v2_3 ? &s->ap_cpu_bus.root :
                           get_system_memory());
    if (s->ap_ufs) {
        s->ap_ufs_reset = zena_ap_create_ufs(s->ap);
    }
    s->si = zena_si_create(OBJECT(s), &s->si_root, nap, nap / 4, 1,
                           s->scp_firmware, s->zephyr_firmware,
                           false, s->rom_boot);
    zena_si_set_cfg2_v23(s->si, s->cfg2_v2_3);
    for (unsigned i = 0; i < nap; i++) {
        hwaddr base = 0x140100000ULL + (i / 4) * 0x4000000 +
                      (i % 4) * 0x10000;
        g_autofree char *name = g_strdup_printf("ap-sbist%u", i);

        /* Active SI0 config_sbistc.c maps EQ_FAIL_CORE0..15 to 210..225. */
        zena_ap_sbist_create(OBJECT(s), name, get_system_memory(), base,
                             zena_si_get_fmu_record(s->si, 1, 210 + i));
    }
    /* Development-only shared payload storage; both views share SI SRAM. */
    memory_region_init_alias(&s->ap_si_mailbox, OBJECT(s), "ap-si-mailbox",
                             &s->si_root, 0x40000000, 0x1000);
    if (!s->rom_boot) {
        memory_region_add_subregion(get_system_memory(), 0x180000,
                                    &s->ap_si_mailbox);
    }
    s->fabric = zena_fabric_create(OBJECT(s));
    if (s->rom_boot) {
        DeviceState *flash = qdev_new(TYPE_PFLASH_CFI01);
        DeviceState *uart = qdev_new(TYPE_PL011);
        MemoryRegion *flash_mr;
        hwaddr high_base = s->cfg2_v2_3 ? 0x880000000ULL : 0x20000000000ULL;
        uint64_t high_size = s->cfg2_v2_3 ? 22 * GiB : 2 * GiB;

        if (s->cfg2_v2_3) {
            ARMCMNS3State *cmn = ARM_CMN_S3(object_resolve_path_component(
                s->ap_root, "cmn"));
            qemu_irq cmn_irq[4];

            zena_cfg2_mpam_create(s->ap_root, get_system_memory(), s->fabric,
                                  nap);
            zena_full_create_host_ni(s);
            for (unsigned i = 0; i < ARRAY_SIZE(cmn_irq); i++) {
                cmn_irq[i] = zena_si_get_fmu_record(s->si, 1, 60 + i);
            }
            arm_cmn_s3_enable_ras(cmn, cmn_irq);
            arm_cmn_s3_enable_dtc(cmn, zena_ap_irq(s->ap, 17));
            zena_ap_enable_cfg2_gict(s->ap, zena_si_get_irq(s->si, 348),
                                     zena_si_get_irq(s->si, 349));
            zena_cfg2_pmcg_create(s->ap_root, get_system_memory(),
                                  zena_ap_irq(s->ap, 64));
            object_register_sugar_prop(TYPE_ZENA_RSE_BOOTCTRL, "dma-boot",
                                       "on", false);
            object_register_sugar_prop(TYPE_ZENA_RSE_BOOTCTRL,
                                       "fvp-secure-unprivileged", "on", false);
            object_register_sugar_prop(TYPE_ZENA_RSE_BOOTCTRL,
                                       "sam-event-counters", "4", false);
        }

        object_property_add_child(OBJECT(s), "ap-secure-uart", OBJECT(uart));
        qdev_prop_set_chr(uart, "chardev", serial_hd(4));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
        zena_ap_map_primecell(get_system_memory(), OBJECT(s),
            sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0),
            s->secure_uart_aliases, 0x1a410000);
        sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0, zena_ap_irq(s->ap, 53));

        for (unsigned n = 0; n < ARRAY_SIZE(s->ap_watchdog); n++) {
            DeviceState *watchdog = qdev_new(TYPE_WDT_SBSA);
            hwaddr base = n ? 0x1a460000 : 0x1a420000;

            object_property_add_child(OBJECT(s),
                n ? "ap-secure-watchdog" : "ap-watchdog", OBJECT(watchdog));
            s->ap_watchdog[n] = SBSA_GWDT(watchdog);
            qdev_prop_set_uint64(watchdog, "clock-frequency", 125000000);
            qdev_prop_set_bit(watchdog, "ws1-action", false);
            qdev_prop_set_bit(watchdog, "secure-only", n != 0);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(watchdog), &error_fatal);
            /* Zena maps control before refresh, matching its reference DT. */
            sysbus_mmio_map(SYS_BUS_DEVICE(watchdog), 1, base);
            sysbus_mmio_map(SYS_BUS_DEVICE(watchdog), 0, base + 0x10000);
            for (unsigned i = 0; i < 2; i++) {
                DeviceState *split = qdev_new(TYPE_SPLIT_IRQ);

                qdev_prop_set_uint16(split, "num-lines", 2);
                qdev_realize_and_unref(split, NULL, &error_fatal);
                /* Secure WS1 reaches SI INTID323; it has no AP SPI. */
                if (!n || !i) {
                    qdev_connect_gpio_out(split, 0,
                        zena_ap_irq(s->ap, n ? 47 : 50 + i));
                }
                qdev_connect_gpio_out(split, 1,
                    zena_si_get_irq(s->si, 320 + n * 2 + i));
                sysbus_connect_irq(SYS_BUS_DEVICE(watchdog), i,
                                   qdev_get_gpio_in(split, 0));
            }
        }

        memory_region_init_ram_flags_nomigrate(&s->ap_sram, OBJECT(s),
            "ap-shared-sram", 2 * MiB, 0, &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0, &s->ap_sram);
        zena_fabric_export(s->fabric, "ap-secure-sram", 0,
                           get_system_memory(), 0, MiB, ZENA_FABRIC_SECURE);
        zena_fabric_export(s->fabric, "ap-nonsecure-sram", MiB,
                           get_system_memory(), MiB, MiB,
                           ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
        memory_region_init_ram_flags_nomigrate(&s->smd_sram, OBJECT(s),
            "smd-shared-sram", MiB, 0, &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0x2000060000000ULL,
                                    &s->smd_sram);
        zena_fabric_export(s->fabric, "smd-shared-sram", 0x2000060000000ULL,
                           get_system_memory(), 0x2000060000000ULL, MiB,
                           ZENA_FABRIC_SECURE);
        memory_region_init_ram_flags_nomigrate(&s->ap_high_ram, OBJECT(s),
            "ap-high-dram", high_size, 0, &error_fatal);
        memory_region_add_subregion(get_system_memory(), high_base,
                                    &s->ap_high_ram);
        zena_fabric_export(s->fabric, "ap-high-dram", high_base,
                           get_system_memory(), high_base, high_size,
                           ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
        object_property_add_child(OBJECT(s), "ap-boot-flash", OBJECT(flash));
        qdev_prop_set_uint32(flash, "num-blocks", 512);
        qdev_prop_set_uint64(flash, "sector-length", 256 * KiB);
        qdev_prop_set_uint8(flash, "width", 1);
        qdev_prop_set_uint8(flash, "device-width", 1);
        qdev_prop_set_uint8(flash, "max-device-width", 4);
        qdev_prop_set_uint16(flash, "id0", 0x89);
        qdev_prop_set_uint16(flash, "id1", 0x18);
        qdev_prop_set_string(flash, "name", "zena-ap.flash");
        /*
         * Cfg2 exposes the flash through many NI address spaces. Switching
         * ROMD for every CFI program command would rebuild all their maps.
         */
        qdev_prop_set_bit(flash, "direct-reads", !s->cfg2_v2_3);
        if (s->ap_flash_drive) {
            object_property_set_str(OBJECT(flash), "drive", s->ap_flash_drive,
                                    &error_fatal);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(flash), &error_fatal);
        flash_mr = pflash_cfi01_get_memory(PFLASH_CFI01(flash));
        if (!s->ap_flash_drive) {
            memset(memory_region_get_ram_ptr(flash_mr), 0xff, 128 * MiB);
        }
        memory_region_add_subregion(get_system_memory(), 0x38000000, flash_mr);
        if (s->ap_flash) {
            pflash_cfi01_load_image(PFLASH_CFI01(flash), s->ap_flash,
                                    &error_fatal);
        }
        zena_fabric_export(s->fabric, "ap-boot-flash", 0x38000000,
                           get_system_memory(), 0x38000000, 128 * MiB,
                           ZENA_FABRIC_SECURE);
        for (unsigned i = 0; i < nap; i++) {
            qemu_get_cpu(i)->start_powered_off = true;
            /* arm_load_kernel normally registers the AP reset callbacks. */
            qemu_register_reset(zena_full_reset_ap, qemu_get_cpu(i));
        }
        s->rse = zena_rse_create_rom(OBJECT(s), &s->rse_root, nap / 4 + 2,
            3, s->fabric, ms->firmware, s->rse_flash, s->rse_otp,
            s->rse_provisioning, s->rse_flash_drive, s->rse_otp_output);
    } else {
        s->rse = zena_rse_create(OBJECT(s), &s->rse_root, nap / 4 + 2, 3,
                                 s->rse_firmware, s->rse_ns_firmware);
    }
    assert(CPU(zena_rse_get_cpu(s->rse))->cpu_index == nap + 5);
    assert(qemu_get_cpu(nap + 5));
    assert(!qemu_get_cpu(nap + 6));

    if (!s->rom_boot) {
        zena_full_create_mailboxes(s);
    }

    /* Explicit development exports; this does not model NI APU programming. */
    zena_fabric_export(s->fabric, "ap-dram", 0x80000000,
                       get_system_memory(), 0x80000000, 2 * GiB,
                       ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
    zena_fabric_export(s->fabric, "si-cl0-llram", 0x4000120000000ULL,
                       &s->si_root, 0x120000000ULL, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-cl1-llram", 0x4000140000000ULL,
                       &s->si_root, 0x140000000ULL, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-sram0", 0x4000040000000ULL,
                       &s->si_root, 0x40000000, 8 * MiB,
                       ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
    zena_fabric_export(s->fabric, "si-sram1", 0x4000048000000ULL,
                       &s->si_root, 0x48000000, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-uart0", 0x400002a400000ULL,
                       &s->si_root, 0x2a400000, 0x1000,
                       ZENA_FABRIC_SECURE);
    if (s->rom_boot) {
        static const hwaddr controls[] = {
            0x28080000, 0x28880000, 0x28010000, 0x28040000,
            0x28810000, 0x28840000, 0x28940000, 0x28a40000, 0x28b40000,
        };

        memory_region_init_io(&s->smd_pik, OBJECT(s), &zena_smd_pik_ops, s,
                              "smd-systop-pik", 0x2000);
        address_space_init(&s->smd_as, &s->smd_pik, "smd-systop-pik");
        zena_fabric_export(s->fabric, "smd-systop-pik", 0x20000d0200000ULL,
                           &s->smd_pik, 0, 0x2000, ZENA_FABRIC_SECURE);
        memory_region_init_io(&s->smd_pll, OBJECT(s), &zena_smd_pll_ops, s,
                              "smd-fvp-pll", 0x20000);
        address_space_init(&s->smd_pll_as, &s->smd_pll, "smd-fvp-pll");
        zena_fabric_export(s->fabric, "smd-fvp-pll", 0x20000d8000000ULL,
                           &s->smd_pll, 0, 0x20000, ZENA_FABRIC_SECURE);
        memory_region_init_io(&s->nv_counter, OBJECT(s),
                              &zena_nv_counter_ops, s,
                              "ros-nv-counter", 0x1000);
        memory_region_add_subregion(get_system_memory(), 0x32030000,
                                    &s->nv_counter);
        memory_region_init_io(&s->sid, OBJECT(s), &zena_full_sid_ops, s,
                              "zena-system-id", 0x10000);
        memory_region_add_subregion(get_system_memory(), 0x1a4a0000, &s->sid);
        zena_fabric_export(s->fabric, "smd-system-id", 0x20000d0400000ULL,
                           get_system_memory(), 0x1a4a0000, 0x10000,
                           ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
        for (unsigned i = 0; i < 4; i++) {
            hwaddr base = 0x20000000 + i * GIC720AE_VIEW_SIZE;
            g_autofree char *name = g_strdup_printf("ap-gic-view%u", i);

            zena_fabric_export(s->fabric, name, base, get_system_memory(),
                               base, GIC720AE_VIEW_SIZE, ZENA_FABRIC_SECURE);
        }
        zena_host_atu_create(OBJECT(s), "ap-atu", get_system_memory(),
                              0x40000000, 256 * MiB, s->fabric,
                              0x20000d0080000ULL,
                              zena_rse_get_irq(s->rse, 146), s->cfg2_v2_3,
                              ZENA_MASTER_AP);
        address_space_init(&s->ap_dma_as, get_system_memory(), "ap-smcf-dma");
        memory_region_init(&s->smd_dma_root, OBJECT(s), "smd-expansion-dma",
                           1ULL << 32);
        zena_host_atu_create(OBJECT(s), "smd-expansion-atu", &s->smd_dma_root,
                              0, 1ULL << 32, s->fabric, 0x20000d0070000ULL,
                              zena_rse_get_irq(s->rse, 145), s->cfg2_v2_3,
                              ZENA_MASTER_SMB_EXP);
        address_space_init(&s->smd_dma_as, &s->smd_dma_root, "smd-smcf-dma");
        for (unsigned i = 0; i < 5; i++) {
            hwaddr base = i ? 0x140200000ULL + (i - 1) * 0x4000000 :
                             0x20000d8100000ULL;
            unsigned irq = i ? 360 + (i - 1) * 2 : 288;
            g_autofree char *name = g_strdup_printf("smcf-mgi%u", i);
            DeviceState *smcf = zena_smcf_create(OBJECT(s), name,
                i ? &s->ap_dma_as : &s->smd_dma_as,
                zena_si_get_irq(s->si, irq), s->cfg2_v2_3);
            MemoryRegion *mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(smcf), 0);

            memory_region_add_subregion(get_system_memory(), base, mr);
            zena_fabric_export(s->fabric, name, base, get_system_memory(),
                               base, 0x10000, ZENA_FABRIC_SECURE);
        }
        ZenaSMDCounter *counter = zena_smd_counter_create(OBJECT(s));

        s->counter = counter;
        object_ref(OBJECT(counter));
        for (unsigned i = 0; i < ARRAY_SIZE(s->ap_watchdog); i++) {
            sbsa_gwdt_set_counter(s->ap_watchdog[i], zena_full_counter_read,
                                  zena_full_watchdog_deadline, counter);
        }
        for (unsigned i = 0; i < nap + 5; i++) {
            arm_gt_set_counter(ARM_CPU(qemu_get_cpu(i)), zena_full_counter_read,
                               zena_full_counter_deadline, counter);
        }
        s->counter_notifier.notify = zena_full_counter_changed;
        zena_smd_counter_register_consumer(counter, &s->counter_notifier);

        for (unsigned i = 0; i < 2; i++) {
            hwaddr base = 0x20000d0100000ULL + i * 0x10000;
            MemoryRegion *mr =
                sysbus_mmio_get_region(SYS_BUS_DEVICE(counter), i);
            g_autofree char *name = g_strdup_printf("smd-counter-%u", i);

            memory_region_add_subregion(get_system_memory(), base, mr);
            zena_fabric_export(s->fabric, name, base, get_system_memory(),
                               base, 0x10000, ZENA_FABRIC_SECURE |
                               (i ? ZENA_FABRIC_NONSECURE : 0));
        }
        ZenaSMDTimer *ap_timer = zena_smd_timer_create(OBJECT(s), "ap-timer",
                                                     2, 125000000);

        zena_smd_timer_set_counter(ap_timer, counter);
        for (unsigned i = 0; i < 3; i++) {
            memory_region_add_subregion(get_system_memory(),
                i ? (i == 1 ? 0x1a830000 : 0x1a820000) : 0x1a810000,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(ap_timer), i));
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(ap_timer), 0, zena_ap_irq(s->ap, 49));
        sysbus_connect_irq(SYS_BUS_DEVICE(ap_timer), 1, zena_ap_irq(s->ap, 48));
        memory_region_init_io(&s->counter_sync, OBJECT(s),
            &zena_counter_sync_ops, s, "smd-counter-sync", 0x10000);
        memory_region_add_subregion(get_system_memory(), 0x20000d0120000ULL,
                                    &s->counter_sync);
        zena_fabric_export(s->fabric, "smd-counter-sync", 0x20000d0120000ULL,
                           get_system_memory(), 0x20000d0120000ULL, 0x10000,
                           ZENA_FABRIC_SECURE);
        zena_si_set_counter(s->si, counter);
        zena_ap_cub_create(OBJECT(s), get_system_memory(),
                           s->fabric, nap, s->si, zena_ap_gic(s->ap));
        for (unsigned i = 0; i < 6; i++) {
            static const unsigned slots[] = { 0, 1, 2, 3, 4, 6 };
            static const unsigned critical[] = { 3, 18, 33, 48, 68, 167 };
            static const unsigned noncritical[] = { 1, 16, 31, 46, 66, 165 };
            hwaddr base = 0x20000d2000000ULL + slots[i] * 0x100000;
            g_autofree char *name = g_strdup_printf("ni-fmu%u", i);
            DeviceState *fmu = zena_ni710ae_fmu_create(OBJECT(s), name,
                i < 4 ? ZENA_NI_FMU_CLUSTER : i == 4 ? ZENA_NI_FMU_SYSCTRL :
                                                     ZENA_NI_FMU_SMD);
            DeviceState *parent_fmu = DEVICE(object_resolve_path_component(
                OBJECT(s->si), "fmu1"));

            if (s->cfg2_v2_3 && (i == 4 || i == 5)) {
                zena_ni710ae_set_fmu(s->ni[i == 4 ? ZENA_NI710AE_SYSCTRL :
                                                   ZENA_NI710AE_SMD], fmu);
            }
            memory_region_add_subregion(get_system_memory(), base,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(fmu), 0));
            zena_fabric_export(s->fabric, name, base, get_system_memory(),
                               base, 0x10000, ZENA_FABRIC_SECURE);
            sysbus_connect_irq(SYS_BUS_DEVICE(fmu), 0,
                qdev_get_gpio_in_named(parent_fmu, "record", critical[i]));
            sysbus_connect_irq(SYS_BUS_DEVICE(fmu), 2,
                qdev_get_gpio_in_named(parent_fmu, "record", noncritical[i]));
            /* shortcut: ERI route is unconfirmed; preserve local status/IRQ. */
        }
        DeviceState *gic_fmu = qdev_new(TYPE_ARM_GIC720AE_FMU);
        hwaddr gic_fmu_base = 0x20000d2500000ULL;
        MemoryRegion *gic_fmu_mr;

        object_property_add_child(OBJECT(s), "ap-gic-fmu", OBJECT(gic_fmu));
        /* Installed Cfg2 exposes all six types and one FMU-visible GCI. */
        qdev_prop_set_uint32(gic_fmu, "present-mask", 0x3f);
        qdev_prop_set_uint32(gic_fmu, "gci-count", 1);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(gic_fmu), &error_fatal);
        gic_fmu_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(gic_fmu), 0);
        if (s->cfg2_v2_3) {
            /* Cfg2 decodes 64 KiB; the component ID is at +0xffc only. */
            memory_region_set_size(gic_fmu_mr, 64 * KiB);
        }
        memory_region_add_subregion(get_system_memory(), gic_fmu_base,
                                    gic_fmu_mr);
        zena_fabric_export(s->fabric, "ap-gic-fmu", gic_fmu_base,
                           get_system_memory(), gic_fmu_base,
                           memory_region_size(gic_fmu_mr), ZENA_FABRIC_SECURE);
        /* FVP fmu_eri_cri_signal events: CRI -> 78, ERI -> 77. */
        for (unsigned i = 0; i < 2; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(gic_fmu), i,
                                zena_si_get_fmu_record(s->si, 1, 78 - i));
        }
        qemu_register_reset(zena_full_reset_smd, s);
        zena_full_create_rse_mailboxes(s);
        zena_rom_mhu_create(OBJECT(s), &s->si_root, s->ap, s->si,
                             s->rse, s->fabric, s->cfg2_v2_3);
        zena_si_atu_create(OBJECT(s->si), &s->si_root, s->fabric,
                           s->cfg2_v2_3);
        if (!s->cfg2_v2_3) {
            zena_fabric_export(s->fabric, "ap-cmn-config", 0x100000000ULL,
                               get_system_memory(), 0x100000000ULL, GiB,
                               ZENA_FABRIC_SECURE);
        }
        zena_fabric_export(s->fabric, "si-atu-config", 0x4000031000000ULL,
                           &s->si_root, 0x31000000, 0x1000,
                           ZENA_FABRIC_SECURE);
        zena_fabric_export(s->fabric, "si-systop-ppu", 0x400002a600000ULL,
                           &s->si_root, 0x2a600000, 0x1000,
                           ZENA_FABRIC_SECURE);
        zena_fabric_export(s->fabric, "si-scr", 0x400002a6b0000ULL,
                           &s->si_root, 0x2a6b0000, 0x10000,
                           ZENA_FABRIC_SECURE);
        for (unsigned i = 0; i < ARRAY_SIZE(controls); i++) {
            g_autofree char *name = g_strdup_printf("si-cub-%u", i);

            zena_fabric_export(s->fabric, name,
                               0x4000000000000ULL + controls[i],
                               &s->si_root, controls[i], 0x1000,
                               ZENA_FABRIC_SECURE);
        }
    }
    if (!s->rom_boot) {
        zena_rse_register_reset_device(s->rse, DEVICE(zena_rse_atu_create(
            OBJECT(s), &s->rse_root, s->fabric, zena_rse_get_irq(s->rse, 39))));
        zena_ap_load_kernel(s->ap);
    }

}

static char *zena_full_get_mode(Object *obj, Error **errp)
{
    return g_strdup(ZENA_FULL_MACHINE(obj)->rom_boot ?
                    "rse-rom" : "integrated-runtime");
}

static bool zena_full_get_ap_ufs(Object *obj, Error **errp)
{
    return ZENA_FULL_MACHINE(obj)->ap_ufs;
}

static void zena_full_set_ap_ufs(Object *obj, bool value, Error **errp)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(obj);

    if (s->ap) {
        error_setg(errp, "ap-ufs must be set before machine initialization");
        return;
    }
    s->ap_ufs = value;
}

static bool zena_full_get_cfg2_v2_3(Object *obj, Error **errp)
{
    return ZENA_FULL_MACHINE(obj)->cfg2_v2_3;
}

static void zena_full_set_cfg2_v2_3(Object *obj, bool value, Error **errp)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(obj);

    if (s->ap) {
        error_setg(errp, "cfg2-v2-3 must be set before machine initialization");
        return;
    }
    s->cfg2_v2_3 = value;
}

static void zena_full_set_mode(Object *obj, const char *value, Error **errp)
{
    if (strcmp(value, "integrated-runtime") && strcmp(value, "rse-rom")) {
        error_setg(errp, "zena-css-full only supports boot-mode="
                   "integrated-runtime or rse-rom");
        return;
    }
    ZENA_FULL_MACHINE(obj)->rom_boot = !strcmp(value, "rse-rom");
}

#define ZENA_FULL_FIRMWARE_PROPERTY(name, member)                           \
    static char *zena_full_get_##name(Object *obj, Error **errp)            \
    {                                                                    \
        return g_strdup(ZENA_FULL_MACHINE(obj)->member);                  \
    }                                                                    \
    static void zena_full_set_##name(Object *obj, const char *value,        \
                                      Error **errp)                        \
    {                                                                    \
        ZenaFullState *s = ZENA_FULL_MACHINE(obj);                         \
        g_free(s->member);                                                \
        s->member = g_strdup(value);                                      \
    }

ZENA_FULL_FIRMWARE_PROPERTY(flash, rse_flash)
ZENA_FULL_FIRMWARE_PROPERTY(ap_flash, ap_flash)
ZENA_FULL_FIRMWARE_PROPERTY(otp, rse_otp)
ZENA_FULL_FIRMWARE_PROPERTY(otp_output, rse_otp_output)
ZENA_FULL_FIRMWARE_PROPERTY(ap_flash_drive, ap_flash_drive)
ZENA_FULL_FIRMWARE_PROPERTY(rse_flash_drive, rse_flash_drive)
ZENA_FULL_FIRMWARE_PROPERTY(provisioning, rse_provisioning)
ZENA_FULL_FIRMWARE_PROPERTY(rse, rse_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(rse_ns, rse_ns_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(scp, scp_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(zephyr, zephyr_firmware)

static void zena_full_instance_init(Object *obj)
{
    MACHINE(obj)->smp.cores = 22;
}

static void zena_full_finalize(Object *obj)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(obj);

    if (s->ni_views) {
        for (unsigned i = 0; i < ZENA_MASTER_COUNT * 4; i++) {
            address_space_destroy(&s->ni_views[i].as);
        }
        g_free(s->ni_views);
    }
    if (s->counter) {
        notifier_remove(&s->counter_notifier);
        object_unref(OBJECT(s->counter));
    }

    migrate_del_blocker(&s->migration_blocker);
    if (s->smd_as.root) {
        address_space_destroy(&s->smd_as);
    }
    if (s->smd_pll_as.root) {
        address_space_destroy(&s->smd_pll_as);
    }
    if (s->ap_dma_as.root) {
        address_space_destroy(&s->ap_dma_as);
        address_space_destroy(&s->smd_dma_as);
    }
    zena_ap_destroy(s->ap);
    g_free(s->rse_flash);
    g_free(s->ap_flash);
    g_free(s->rse_otp);
    g_free(s->rse_otp_output);
    g_free(s->ap_flash_drive);
    g_free(s->rse_flash_drive);
    g_free(s->rse_provisioning);
    g_free(s->rse_firmware);
    g_free(s->rse_ns_firmware);
    g_free(s->scp_firmware);
    g_free(s->zephyr_firmware);
}

static void zena_full_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const cpus[] = {
        ARM_CPU_TYPE_NAME("cortex-a720ae"), NULL,
    };

    mc->desc = "Zena CSS AP/RSE/SI integrated runtime development";
    mc->init = zena_full_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a720ae");
    mc->valid_cpu_types = cpus;
    mc->default_cpus = mc->max_cpus = 22;
    mc->min_cpus = 10;
    mc->default_ram_size = ZENA_FULL_RAM_SIZE;
    mc->default_ram_id = "zena-css-full.ap-ram";
    mc->minimum_page_bits = 10;
    mc->no_cdrom = true;
    mc->block_default_type = IF_NONE;
    mc->smp_parse = zena_full_parse_smp;
    mc->possible_cpu_arch_ids = zena_full_possible_cpus;
    mc->cpu_index_to_instance_props = zena_full_cpu_props;
    object_class_property_add_str(oc, "boot-mode", zena_full_get_mode,
                                   zena_full_set_mode);
    object_class_property_add_bool(oc, "cfg2-v2-3", zena_full_get_cfg2_v2_3,
                                   zena_full_set_cfg2_v2_3);
    object_class_property_set_description(oc, "cfg2-v2-3",
        "Use the Zena CSS v2.3 cfg2 ROM boot and memory map");
    object_class_property_add_bool(oc, "ap-ufs", zena_full_get_ap_ufs,
                                   zena_full_set_ap_ufs);
    object_class_property_set_description(oc, "ap-ufs",
        "Enable the application processor's UFS data controller");
    object_class_property_add_str(oc, "rse-flash", zena_full_get_flash,
                                   zena_full_set_flash);
    object_class_property_add_str(oc, "ap-flash", zena_full_get_ap_flash,
                                   zena_full_set_ap_flash);
    object_class_property_add_str(oc, "rse-otp", zena_full_get_otp,
                                   zena_full_set_otp);
    object_class_property_add_str(oc, "ap-flash-drive",
                                   zena_full_get_ap_flash_drive,
                                   zena_full_set_ap_flash_drive);
    object_class_property_add_str(oc, "rse-flash-drive",
                                   zena_full_get_rse_flash_drive,
                                   zena_full_set_rse_flash_drive);
    object_class_property_add_str(oc, "rse-otp-output",
                                   zena_full_get_otp_output,
                                   zena_full_set_otp_output);
    object_class_property_add_str(oc, "rse-provisioning",
                                   zena_full_get_provisioning,
                                   zena_full_set_provisioning);
    object_class_property_add_str(oc, "rse-firmware", zena_full_get_rse,
                                   zena_full_set_rse);
    object_class_property_add_str(oc, "rse-ns-firmware", zena_full_get_rse_ns,
                                   zena_full_set_rse_ns);
    object_class_property_add_str(oc, "scp-firmware", zena_full_get_scp,
                                   zena_full_set_scp);
    object_class_property_add_str(oc, "zephyr-firmware", zena_full_get_zephyr,
                                   zena_full_set_zephyr);
}

static const TypeInfo zena_full_type = {
    .name = TYPE_ZENA_FULL_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ZenaFullState),
    .instance_init = zena_full_instance_init,
    .instance_finalize = zena_full_finalize,
    .class_init = zena_full_class_init,
};

static void zena_full_register_types(void)
{
    type_register_static(&zena_full_type);
}

type_init(zena_full_register_types)
