/*
 * Zena CSS Safety Island runtime domain (FVP Cfg2 topology).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Local development: CL0 SCP and CL1 Zephyr, without the AP/RSE boot chain.
 * Physical lockstep and cache/coherency power behavior are not modeled.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qobject/qlist.h"
#include "hw/arm/bsa.h"
#include "hw/arm/zena-css-si.h"
#include "hw/core/irq.h"
#include "system/system.h"
#include "target/arm/internals.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/or-irq.h"
#include "hw/dma/arm-dma350.h"
#include "hw/cpu/cluster.h"
#include "hw/char/pl011.h"
#include "hw/timer/zena-smd-timer.h"
#include "hw/timer/zena-smd-counter.h"
#include "hw/misc/zena-ni710ae.h"
#include "hw/misc/zena-ni710ae-fmu.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/intc/arm-gic720ae-fmu.h"
#include "hw/intc/arm-gic720ae-multiview.h"
#include "hw/intc/arm-zena-fmu.h"
#include "hw/misc/zena-ssu.h"
#include "hw/core/split-irq.h"
#include "hw/intc/gicv3_internal.h"
#include "migration/blocker.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/qtest.h"
#include "system/tcg.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-features.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/gtimer.h"
#include "elf.h"

#define TYPE_ZENA_SI MACHINE_TYPE_NAME("zena-css-si")
#define TYPE_ZENA_SI_CL1 MACHINE_TYPE_NAME("zena-css-si-cl1")
OBJECT_DECLARE_SIMPLE_TYPE(ZenaSIState, ZENA_SI)
#define TYPE_ZENA_SI_DOMAIN "zena-css-si-domain"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaSIDomain, ZENA_SI_DOMAIN)
#define SI_CPUS 5
#define SI_IRQS 992
#define SI_HZ 100000000
#define SI_RAM_SIZE (32 * MiB)
#define SI_CL0_RAM 0x120000000ULL
#define SI_CL1_RAM 0x140000000ULL
#define SI_ITCM 0x100000000ULL
#define SI_DTCM 0x100100000ULL
#define SI_TCM_SIZE (128 * KiB)
#define SI_GIC_BASE 0x30000000
#define SI_GIC_VIEW_SIZE 0x100000
#define SI_GIC_RD 0x40000

typedef struct SIRegion {
    MemoryRegion mr;
    ZenaSIDomain *s;
    unsigned index;
} SIRegion;

typedef struct SIRASRecord {
    uint32_t ctl, status, pfgctl, cdn;
    uint8_t cec;
    int64_t deadline;
} SIRASRecord;

typedef struct SIIdle {
    ZenaSIDomain *s;
    unsigned cpu;
    QEMUTimer timer;
    uint64_t from, target;
    bool pending;
} SIIdle;

struct ZenaSIState {
    MachineState parent_obj;
    ZenaSIDomain *domain;
    bool direct;
    bool cl1_only;
    char *firmware[2];
    Error *migration_blocker;
};

struct ZenaSIDomain {
    Object parent_obj;
    ResettableState reset_state;
    MemoryRegion *root;
    AddressSpace root_as;
    ARMCPU *cpu[SI_CPUS];
    DeviceState *ni[3];
    DeviceState *fmu[5];
    MemoryRegion ram[4], cpu_mem[2], cpu_alias[2], denied[2];
    MemoryRegion shared_ram_bus[2], shared_ram_alias[2];
    MemoryRegion cl1_mem[4], cl1_alias[4], tcm[4][2];
    MemoryRegion cl0_tcm[2], cl0_tcm_alias[2];
    AddressSpace cpu_as[2];
    MemoryRegion backend;
    AddressSpace backend_as;
    GICv3State *gic;
    SIRegion views[3], sysctl, ppu[8], safety[2];
    MemoryRegion aliases[2];
    MemoryRegion *uart[2];
    ZenaSMDTimer *timer;
    uint64_t entry[2];
    uint32_t view_ctl[3], irq_enable[SI_IRQS / 32];
    uint8_t irq_view[SI_IRQS], cpu_view[SI_CPUS];
    uint32_t ppu_state[8], safectlr, memprotctlr, cpuhalt;
    uint32_t ppu_policy[8], ppu_imr[8], ppu_isr[8], ppu_iesr[8];
    bool ppu_key[2];
    bool cfg2_v23;
    GIC720AERAS ras_gic;
    SIRegion ras[SI_CPUS];
    SIRASRecord ras_records[SI_CPUS][10];
    QEMUTimer ras_timer;
    uint32_t rvbar_lo[SI_CPUS], rvbar_hi[SI_CPUS];
    bool released[SI_CPUS];
    unsigned power_generation[SI_CPUS];
    bool power_pending[SI_CPUS];
    bool wake_request[SI_CPUS];
    IRQState wake_in[SI_CPUS];
    bool power_updating;
    bool retained[SI_CPUS];
    SIIdle idle[SI_CPUS];
    Notifier counter_notifier;
    bool counter_attached;
    bool direct;
    bool boot_hold;
    unsigned first_slot;
    bool initialized;
    char *firmware[2];
};

static uint64_t si_affinity(unsigned cpu)
{
    return cpu ? 0x10000 + ((cpu - 1) << 8) : 0;
}

static MemTxResult si_denied_read(void *opaque, hwaddr addr, uint64_t *value,
                                 unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    return MEMTX_ERROR;
}

static MemTxResult si_denied_write(void *opaque, hwaddr addr, uint64_t value,
                                  unsigned size, MemTxAttrs attrs)
{
    return MEMTX_ERROR;
}

static const MemoryRegionOps si_denied_ops = {
    .read_with_attrs = si_denied_read,
    .write_with_attrs = si_denied_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

static void si_retention_rearm(SIIdle *idle);

static void si_counter_changed(Notifier *n, void *opaque)
{
    ZenaSIDomain *s = container_of(n, ZenaSIDomain, counter_notifier);

    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        if (s->idle[i].pending) {
            si_retention_rearm(&s->idle[i]);
        }
    }
}

void zena_si_set_counter(ZenaSIDomain *s, ZenaSMDCounter *counter)
{
    assert(s->initialized && s->boot_hold);
    zena_smd_timer_set_counter(s->timer, counter);
    s->counter_notifier.notify = si_counter_changed;
    zena_smd_counter_register_consumer(counter, &s->counter_notifier);
    s->counter_attached = true;
}

static bool si_view_enabled(void *opaque, unsigned cpu, unsigned group)
{
    ZenaSIDomain *s = opaque;
    unsigned view = s->cpu_view[cpu + s->first_slot];
    uint32_t bit = group == GICV3_G0 ? 1 : 2;

    return view && (s->view_ctl[0] & s->view_ctl[view] & bit);
}

static bool si_sgi_allowed(void *opaque, unsigned source, unsigned target)
{
    ZenaSIDomain *s = opaque;

    source += s->first_slot;
    target += s->first_slot;
    return s->cpu_view[source] && s->cpu_view[source] == s->cpu_view[target];
}

static bool si_irq_allowed(void *opaque, unsigned cpu, unsigned irq)
{
    ZenaSIDomain *s = opaque;

    cpu += s->first_slot;
    return s->irq_view[irq] && s->irq_view[irq] == s->cpu_view[cpu];
}

static MemTxResult si_backend_read(ZenaSIDomain *s, hwaddr addr, uint64_t *val,
                                   unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8] = { 0 };
    MemTxResult result = address_space_read(&s->backend_as, addr, attrs,
                                           buf, size);

    *val = ldn_le_p(buf, size);
    return result;
}

static MemTxResult si_backend_write(ZenaSIDomain *s, hwaddr addr, uint64_t val,
                                    unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8];

    stn_le_p(buf, size, val);
    return address_space_write(&s->backend_as, addr, attrs, buf, size);
}

static uint32_t si_view_mask(ZenaSIDomain *s, unsigned view, unsigned first,
                             unsigned bits)
{
    uint32_t mask = 0;

    for (unsigned i = 0; i < 32 / bits; i++) {
        if (first + i >= 32 && first + i < SI_IRQS &&
            (!view || s->irq_view[first + i] == view)) {
            mask |= ((1U << bits) - 1) << (i * bits);
        }
    }
    return mask;
}

static void si_gic_update(ZenaSIDomain *s)
{
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    uint32_t ctl = 0x50 | (s->view_ctl[0] &
                           (s->view_ctl[1] | s->view_ctl[2]) & 3);

    si_backend_write(s, 0, ctl, 4, attrs);
    for (unsigned word = 1; word < SI_IRQS / 32; word++) {
        uint32_t enabled = 0;
        for (unsigned bit = 0; bit < 32; bit++) {
            unsigned view = s->irq_view[word * 32 + bit];
            if (view && (s->view_ctl[0] & s->view_ctl[view] & 3)) {
                enabled |= s->irq_enable[word] & (1U << bit);
            }
        }
        si_backend_write(s, 0x180 + word * 4, ~enabled, 4, attrs);
        si_backend_write(s, 0x100 + word * 4, enabled, 4, attrs);
    }
    /* Ownership changes can invalidate a previously selected SPI target. */
    gicv3_full_update(s->gic);
}

static bool si_reg_bitmap(hwaddr addr, unsigned *first, unsigned *bits)
{
    if (addr >= 0x80 && addr < 0x400) {
        *first = ((addr & 0x7f) / 4) * 32;
        *bits = 1;
        return true;
    }
    if (addr >= 0x400 && addr < 0x800) {
        *first = (addr & ~3ULL) - 0x400;
        *bits = 8;
        return true;
    }
    if (addr >= 0xc00 && addr < 0xd00) {
        *first = ((addr - 0xc00) / 4) * 16;
        *bits = 2;
        return true;
    }
    return false;
}

static MemTxResult si_gic_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;
    unsigned view = r->index, first, bits;
    MemTxResult ret;

    *value = 0;
    if (!view && s->cfg2_v23 &&
        gic720ae_ras_access(&s->ras_gic, addr, value, size, false, true)) {
        return MEMTX_OK;
    }
    if (size == 8 && addr < SI_GIC_RD &&
        !(addr >= 0x6000 && addr < 0x8000) && addr != 0xf000) {
        return MEMTX_ERROR;
    }
    if (addr >= SI_GIC_RD && addr < SI_GIC_RD + SI_CPUS * 0x20000) {
        unsigned cpu = (addr - SI_GIC_RD) / 0x20000;
        hwaddr offset = (addr - SI_GIC_RD) % 0x20000;
        if (cpu < s->first_slot || (view && s->cpu_view[cpu] != view)) {
            return MEMTX_OK; /* Inaccessible redistributors are RAZ/WI. */
        }
        if (view && (offset == 0x24 || offset == 0x2c)) {
            return MEMTX_OK; /* PWRR and VIEWR belong to management view 0. */
        }
        if (offset == 0x2c) {
            if (attrs.secure || attrs.unspecified) {
                *value = s->cpu_view[cpu];
            }
            return MEMTX_OK;
        }
        ret = si_backend_read(s, addr - s->first_slot * 0x20000,
                              value, size, attrs);
        if (offset == 8) {
            /* Last marks the last redistributor visible in this view. */
            *value &= ~0x10ULL;
            bool last = true;
            for (unsigned next = cpu + 1; next < SI_CPUS; next++) {
                last &= view && s->cpu_view[next] != view;
            }
            if (last) {
                *value |= 0x10;
            }
        }
        return ret;
    }
    if (addr >= 0x10000) {
        return MEMTX_ERROR;
    }
    if (addr == 0) {
        *value = 0x50 | (s->view_ctl[view] & 3);
        return MEMTX_OK;
    }
    if (addr == 0xf000 || addr == 0xf004) {
        ret = si_backend_read(s, addr, value, size, attrs);
        *value |= addr == 0xf004 ? (1U << 21) :
                  size == 8 ? (1ULL << 53) : 0;
        return ret;
    }
    if (addr >= 0xf600 && addr < 0xf600 + SI_IRQS / 4) {
        if (size != 4 || (addr & 3)) {
            return MEMTX_ERROR;
        }
        if (!view && addr >= 0xf608) {
            for (unsigned i = 0; i < 16; i++) {
                *value |= (uint32_t)s->irq_view[(addr - 0xf600) * 4 + i] <<
                          (i * 2);
            }
        }
        return MEMTX_OK;
    }
    if (addr >= 0x6000 && addr < 0x8000) {
        unsigned irq = (addr - 0x6000) / 8;
        if (irq >= SI_IRQS || (view && s->irq_view[irq] != view)) {
            return MEMTX_OK;
        }
    }
    if (addr >= 0x100 && addr < 0x200) {
        /* Group disable gates delivery without clearing the enable state. */
        first = ((addr & 0x7f) / 4) * 32;
        if (first < SI_IRQS) {
            *value = (s->irq_enable[first / 32] &
                      si_view_mask(s, view, first, 1)) >> ((addr & 3) * 8);
        }
        return MEMTX_OK;
    }
    ret = si_backend_read(s, addr, value, size, attrs);
    if (si_reg_bitmap(addr, &first, &bits)) {
        *value &= si_view_mask(s, view, first, bits) >> ((addr & 3) * 8);
    }
    return ret;
}

static MemTxResult si_gic_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;
    unsigned view = r->index, first, bits;

    if (!view && s->cfg2_v23 &&
        gic720ae_ras_access(&s->ras_gic, addr, &value, size, true, true)) {
        return MEMTX_OK;
    }
    if (size == 8 && addr < SI_GIC_RD &&
        !(addr >= 0x6000 && addr < 0x8000) && addr != 0xf000) {
        return MEMTX_ERROR;
    }
    if (addr >= SI_GIC_RD && addr < SI_GIC_RD + SI_CPUS * 0x20000) {
        unsigned cpu = (addr - SI_GIC_RD) / 0x20000;
        hwaddr offset = (addr - SI_GIC_RD) % 0x20000;
        if (cpu < s->first_slot || (view && s->cpu_view[cpu] != view)) {
            return MEMTX_OK;
        }
        if (view && (offset == 0x24 || offset == 0x2c)) {
            return MEMTX_OK;
        }
        if (offset == 0x2c) {
            if (!view && (attrs.secure || attrs.unspecified) &&
                value > 0 && value < 3 && !(s->view_ctl[0] & 3)) {
                s->cpu_view[cpu] = value;
                si_gic_update(s);
            }
            return MEMTX_OK;
        }
        return si_backend_write(s, addr - s->first_slot * 0x20000,
                                 value, size, attrs);
    }
    if (addr >= 0x10000) {
        return MEMTX_ERROR;
    }
    if (addr == 0) {
        s->view_ctl[view] = value & 3;
        si_gic_update(s);
        return MEMTX_OK;
    }
    if (addr >= 0xf600 && addr < 0xf600 + SI_IRQS / 4) {
        if (size != 4 || (addr & 3)) {
            return MEMTX_ERROR;
        }
        if (!view && addr >= 0xf608) {
            for (unsigned i = 0; i < 16; i++) {
                unsigned owner = (value >> (i * 2)) & 3;
                unsigned irq = (addr - 0xf600) * 4 + i;

                if (owner < 3 &&
                    !(s->irq_enable[irq / 32] & (1U << (irq % 32)))) {
                    s->irq_view[irq] = owner;
                }
            }
            si_gic_update(s);
        }
        return MEMTX_OK;
    }
    if (si_reg_bitmap(addr, &first, &bits)) {
        uint32_t mask = si_view_mask(s, view, first, bits);
        hwaddr aligned = addr & ~3ULL;
        uint64_t old;
        unsigned shift = (addr & 3) * 8;
        uint32_t access_mask = size == 4 ? UINT32_MAX :
                               ((1U << (size * 8)) - 1) << shift;
        mask &= access_mask;
        value <<= shift;
        if (addr >= 0x100 && addr < 0x200) {
            unsigned word = first / 32;
            if (word < ARRAY_SIZE(s->irq_enable)) {
                if (addr < 0x180) {
                    s->irq_enable[word] |= value & mask;
                } else {
                    s->irq_enable[word] &= ~(value & mask);
                }
                si_gic_update(s);
            }
            return MEMTX_OK;
        }
        if (addr >= 0x200 && addr < 0x400) {
            return si_backend_write(s, aligned, value & mask, 4, attrs);
        }
        si_backend_read(s, aligned, &old, 4, attrs);
        return si_backend_write(s, aligned, (old & ~mask) | (value & mask),
                                4, attrs);
    }
    if (addr >= 0x6000 && addr < 0x8000) {
        unsigned irq = (addr - 0x6000) / 8;
        uint64_t old, route;
        if (irq >= SI_IRQS || (view && s->irq_view[irq] != view)) {
            return MEMTX_OK;
        }
        si_backend_read(s, addr & ~7ULL, &old, 8, attrs);
        route = size == 8 ? value : deposit64(old, (addr & 4) * 8, 32, value);
        /* This subset supports explicit affinity, not 1-of-N selection. */
        for (unsigned cpu = s->first_slot; cpu < SI_CPUS; cpu++) {
            if (route == si_affinity(cpu) &&
                (!view || s->cpu_view[cpu] == view)) {
                return si_backend_write(s, addr & ~7ULL, route, 8, attrs);
            }
        }
        return MEMTX_OK;
    }
    /* ID/unimplemented configuration is read-only in the runtime profile. */
    return MEMTX_OK;
}

static const MemoryRegionOps si_gic_ops = {
    .read_with_attrs = si_gic_read,
    .write_with_attrs = si_gic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

typedef struct SIPowerWork {
    ZenaSIDomain *s;
    unsigned cpu, generation;
    uint64_t vector;
    bool on;
} SIPowerWork;

static void si_release(ZenaSIDomain *s);
static void si_update_dynamic(ZenaSIDomain *s);
static void si_queue_retained_resume(ZenaSIDomain *s, unsigned i);
static bool si_ppu_active(ZenaSIDomain *s, unsigned index);
static void si_ppu_complete(ZenaSIDomain *s, unsigned index, unsigned mode);

static void si_cpu_power(CPUState *cs, run_on_cpu_data data)
{
    g_autofree SIPowerWork *work = data.host_ptr;
    ZenaSIDomain *s = work->s;
    unsigned i = work->cpu;
    unsigned halt_bit = i ? i + 7 : 0;
    bool held = work->on && s->boot_hold &&
                (s->cpuhalt & BIT(halt_bit));

    if (work->generation != s->power_generation[i]) {
        return;
    }
    timer_del(&s->idle[i].timer);
    s->idle[i].pending = false;
    s->retained[i] = false;
    cpu_reset(cs);
    if (work->on) {
        cpu_set_pc(cs, work->vector);
    }
    /* CPUHALT gates first fetch, not the PPU power-on acknowledgement. */
    arm_set_cpu_power_state(s->cpu[i], work->on && !held ? PSCI_ON : PSCI_OFF);
    cs->halted = !work->on || held;
    s->released[i] = work->on && !held;
    s->power_pending[i] = false;
    si_ppu_complete(s, i ? i : 7, work->on ? 8 : 0);
    si_update_dynamic(s);
}

static void si_queue_power(ZenaSIDomain *s, unsigned i, bool on)
{
    SIPowerWork *work = g_new0(SIPowerWork, 1);

    work->s = s;
    work->cpu = i;
    work->on = on;
    work->generation = ++s->power_generation[i];
    work->vector = ((uint64_t)s->rvbar_lo[i] << 8) |
                   ((s->rvbar_hi[i] >> 26) << 2);
    s->power_pending[i] = true;
    async_run_on_cpu(CPU(s->cpu[i]), si_cpu_power, RUN_ON_CPU_HOST_PTR(work));
}

static void si_release(ZenaSIDomain *s)
{
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        unsigned cluster_ppu = i ? 0 : 6;
        unsigned core_ppu = i ? i : 7;
        unsigned halt_bit = i ? i + 7 : 0;

        bool held = s->boot_hold && (s->cpuhalt & BIT(halt_bit));

        if (s->boot_hold && s->ppu_state[5] != 8) {
            continue;
        }
        if ((s->ppu_state[cluster_ppu] & 0xf) == 8 &&
            !(s->ppu_state[core_ppu] & BIT(12)) &&
            ((s->ppu_policy[core_ppu] & 0xf) == 8 ||
             (s->ppu_policy[core_ppu] & 0x10f) == 0x105 ||
             ((s->ppu_policy[core_ppu] & BIT(8)) &&
              si_ppu_active(s, core_ppu))) &&
            !s->released[i] && !s->power_pending[i] &&
            !(held && (s->ppu_state[core_ppu] & 0xf) == 8)) {
            si_queue_power(s, i, true);
        }
    }
}

static bool si_powerdown_ready(ZenaSIDomain *s, unsigned i)
{
    return (s->cpu[i]->env.r82_cpupwrctlr & 1) &&
           qatomic_read(&CPU(s->cpu[i])->halted) &&
           qatomic_read(&s->cpu[i]->env.halt_reason) == HALT_WFI;
}

static bool si_ppu_active(ZenaSIDomain *s, unsigned index)
{
    if (index == 0) {
        for (unsigned i = 1; i < SI_CPUS; i++) {
            if ((s->ppu_state[i] & 0xf) != 0 || s->power_pending[i] ||
                (!(s->ppu_state[i] & BIT(12)) &&
                 ((s->ppu_policy[i] & 0xf) == 8 ||
                  (s->ppu_policy[i] & 0x10f) == 0x105 ||
                  ((s->ppu_policy[i] & BIT(8)) && s->wake_request[i])))) {
                return true;
            }
        }
        return false;
    }
    if (index == 6) {
        return (s->ppu_state[7] & 0xf) != 0 || s->power_pending[0] ||
               (!(s->ppu_state[7] & BIT(12)) &&
                ((s->ppu_policy[7] & 0xf) == 8 ||
                 (s->ppu_policy[7] & 0x10f) == 0x105 ||
                 ((s->ppu_policy[7] & BIT(8)) && s->wake_request[0])));
    }
    if (index == 5) {
        return (s->ppu_state[index] & 0xf) == 8;
    }
    unsigned cpu = index == 7 ? 0 : index;

    /* A wake cannot cancel powerdown before the OFF acknowledgement. */
    return (s->ppu_state[index] & 0xf) != 0 ?
           (!s->boot_hold || (!si_powerdown_ready(s, cpu) &&
            (!s->retained[cpu] || s->wake_request[cpu]))) :
           s->wake_request[cpu];
}

static void si_ppu_complete(ZenaSIDomain *s, unsigned index, unsigned mode)
{
    uint32_t value = s->ppu_policy[index];
    uint32_t old = s->ppu_state[index];

    s->ppu_state[index] = mode | (value & 0x010f0100);
    if ((value & 0x1100) == 0x1100 && !mode) {
        s->ppu_state[index] |= BIT(12);
        if (!(old & BIT(12))) {
            s->ppu_isr[index] |= BIT(5) & ~s->ppu_imr[index];
        }
    }
    if ((old & 0xf000f) != (s->ppu_state[index] & 0xf000f)) {
        if (!(value & BIT(8))) {
            s->ppu_isr[index] |= 3 & ~s->ppu_imr[index];
        }
        if ((old & 0xf) != mode &&
            (((old & 0xf) == 8 && (s->ppu_iesr[index] & BIT(17))) ||
             (mode == 8 && (s->ppu_iesr[index] & BIT(16))))) {
            s->ppu_isr[index] |= BIT(16);
        }
    }
}

static MemTxResult si_ppu_policy(ZenaSIDomain *s, unsigned index, uint32_t value)
{
    bool cluster = index == 0 || index == 6;
    bool active = si_ppu_active(s, index);
    unsigned mode = value & 0xf;
    unsigned opmode = (value >> 16) & 0xf;
    unsigned i = index == 7 ? 0 : index;

    if ((!s->boot_hold && value != 8) || (value & ~0x010f110fU) ||
        (mode != 0 && mode != 8 &&
         !(mode == 5 && !cluster && (value & BIT(8)))) ||
        (cluster ? opmode > 7 : opmode || (value & BIT(24)))) {
        return MEMTX_ERROR;
    }
    if (s->ppu_state[index] & BIT(12)) {
        return MEMTX_OK;
    }
    if ((value & BIT(8)) && (active || (mode == 5 && !s->released[i]))) {
        mode = 8;
    }
    if (cluster && !mode && active) {
        return MEMTX_ERROR;
    }
    if (!cluster && value != s->ppu_policy[index]) {
        timer_del(&s->idle[i].timer);
        s->idle[i].pending = false;
    }
    s->ppu_policy[index] = value;
    if (!cluster && s->boot_hold) {
        bool restart = s->power_pending[i] && si_powerdown_ready(s, i);
        /* A later policy invalidates queued CPU work, including start/reset. */
        s->power_generation[i]++;
        s->power_pending[i] = false;
        if (mode == 5) {
            if (s->retained[i]) {
                si_ppu_complete(s, index, 5);
            }
            return MEMTX_OK;
        }
        if (mode == 8 && restart) {
            si_queue_power(s, i, true);
            return MEMTX_OK;
        }
        if (mode == 8 && !s->released[i]) {
            si_update_dynamic(s);
            si_release(s);
            return MEMTX_OK;
        }
        if (!mode && s->released[i]) {
            if (si_powerdown_ready(s, i)) {
                si_queue_power(s, i, false);
            }
            return MEMTX_OK;
        }
    }
    si_ppu_complete(s, index, mode);
    if (!cluster && mode == 8 && (value & 0x10f) == 0x105 &&
        s->wake_request[i] && s->released[i]) {
        si_queue_retained_resume(s, i);
    }
    /* shortcut: polled PPU events; reference SCP has FWK_INTERRUPT_NONE. */
    si_release(s);
    si_update_dynamic(s);
    return MEMTX_OK;
}

static void si_update_dynamic(ZenaSIDomain *s)
{
    if (!s->boot_hold || s->power_updating) {
        return;
    }
    s->power_updating = true;
    for (unsigned cluster = 0; cluster < 2; cluster++) {
        unsigned ppu = cluster ? 0 : 6;
        unsigned mode = si_ppu_active(s, ppu) ? 8 :
                        s->ppu_policy[ppu] & 0xf;
        if ((s->ppu_policy[ppu] & BIT(8)) &&
            (s->ppu_state[ppu] & 0xf) != mode) {
            si_ppu_policy(s, ppu, s->ppu_policy[ppu]);
        }
    }
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        unsigned ppu = i ? i : 7;
        unsigned mode = si_ppu_active(s, ppu) ? 8 :
                        s->ppu_policy[ppu] & 0xf;
        if (!s->power_pending[i] && (s->ppu_policy[ppu] & BIT(8)) &&
            (s->ppu_state[ppu] & 0xf) != mode) {
            si_ppu_policy(s, ppu, s->ppu_policy[ppu]);
        }
    }
    s->power_updating = false;
}

static void si_resume_retained(CPUState *cs, run_on_cpu_data data)
{
    g_autofree SIPowerWork *work = data.host_ptr;
    ZenaSIDomain *s = work->s;
    unsigned i = work->cpu;
    ARMCPU *cpu = s->cpu[i];

    if (work->generation == s->power_generation[i] && s->wake_request[i] &&
        (s->ppu_policy[i ? i : 7] & 0x10f) == 0x105 &&
        !(cpu->env.r82_cpupwrctlr & 1) &&
        (cpu->env.halt_reason == HALT_WFI || cpu->env.halt_reason == HALT_WFE)) {
        arm_cpu_notify_idle(cpu, false);
        qatomic_set(&cpu->env.halt_reason, NOT_HALTED);
        cs->halted = false;
    }
}

static void si_queue_retained_resume(ZenaSIDomain *s, unsigned i)
{
    SIPowerWork *work = g_new0(SIPowerWork, 1);

    work->s = s;
    work->cpu = i;
    work->generation = s->power_generation[i];
    async_run_on_cpu(CPU(s->cpu[i]), si_resume_retained,
                     RUN_ON_CPU_HOST_PTR(work));
}

static void si_cpu_wake(void *opaque, int irq, int level)
{
    ZenaSIDomain *s = opaque;

    if (s->wake_request[irq] != !!level) {
        s->wake_request[irq] = level;
        si_update_dynamic(s);
        if (level && (s->ppu_policy[irq ? irq : 7] & 0x10f) == 0x105 &&
            s->released[irq]) {
            si_queue_retained_resume(s, irq);
        }
    }
}

static uint64_t si_retention_counter(ARMCPU *cpu)
{
    return cpu->gt_counter_read ? cpu->gt_counter_read(cpu->gt_counter_opaque) :
           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / gt_cntfrq_period_ns(cpu);
}

static void si_retention_rearm(SIIdle *idle)
{
    ARMCPU *cpu = idle->s->cpu[idle->cpu];
    uint64_t deadline;

    if (cpu->gt_counter_deadline) {
        deadline = cpu->gt_counter_deadline(cpu->gt_counter_opaque, idle->target,
                                            idle->target < idle->from &&
                                            si_retention_counter(cpu) >= idle->from);
    } else {
        deadline = idle->target * gt_cntfrq_period_ns(cpu);
    }
    if (deadline <= INT64_MAX) {
        timer_mod(&idle->timer, deadline);
    } else {
        timer_del(&idle->timer);
    }
}

static void si_retention_timeout(void *opaque)
{
    SIIdle *idle = opaque;
    ZenaSIDomain *s = idle->s;
    unsigned i = idle->cpu, ppu = i ? i : 7;
    ARMCPU *cpu = s->cpu[i];

    idle->pending = false;
    if ((s->ppu_policy[ppu] & 0x10f) == 0x105 &&
        qatomic_read(&CPU(cpu)->halted) &&
        (cpu->env.halt_reason == HALT_WFI || cpu->env.halt_reason == HALT_WFE) &&
        !(cpu->env.r82_cpupwrctlr & 1) && !s->wake_request[i]) {
        s->retained[i] = true;
        si_ppu_complete(s, ppu, 5);
    }
}

static void si_cpu_idle(ARMCPU *cpu, void *opaque, bool entering)
{
    SIIdle *idle = opaque;
    ZenaSIDomain *s = idle->s;
    unsigned i = idle->cpu, ppu = i ? i : 7;
    static const unsigned ticks[] = { 0, 2, 8, 32, 64, 128, 256, 512 };
    unsigned shift = cpu->env.halt_reason == HALT_WFE ? 7 : 4;
    unsigned timeout = extract64(cpu->env.r82_cpupwrctlr, shift, 3);

    timer_del(&idle->timer);
    idle->pending = false;
    if (!entering) {
        if (s->retained[i]) {
            s->retained[i] = false;
            si_ppu_complete(s, ppu, 8);
        }
    } else if (s->boot_hold && (s->ppu_policy[ppu] & 0x10f) == 0x105 &&
               !(cpu->env.r82_cpupwrctlr & 1)) {
        if (s->wake_request[i]) {
            si_queue_retained_resume(s, i);
        } else if (timeout) {
            idle->pending = true;
            idle->from = si_retention_counter(cpu);
            idle->target = idle->from + ticks[timeout];
            si_retention_rearm(idle);
        }
    }
}

static void si_cpu_wfi(ARMCPU *cpu, void *opaque)
{
    ZenaSIDomain *s = opaque;

    if (!(cpu->env.r82_cpupwrctlr & 1)) {
        return;
    }
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        if (s->cpu[i] == cpu) {
            unsigned ppu = i ? i : 7;
            si_ppu_policy(s, ppu, s->ppu_policy[ppu]);
            return;
        }
    }
}

static MemTxResult si_control_read(void *opaque, hwaddr addr, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;

    if (r->index == 5 && !attrs.unspecified &&
        (!attrs.secure || (attrs.user && !s->cfg2_v23))) {
        return MEMTX_ERROR;
    }
    *value = 0;
    if (r->index >= 100) {
        return addr == 0x60 ? MEMTX_OK : MEMTX_ERROR;
    }

    if (r->index != 99) {
        switch (addr) {
        case 0:
            *value = s->ppu_policy[r->index];
            break;
        case 8:
            *value = s->ppu_state[r->index];
            break;
        case 0x10:
            *value = si_ppu_active(s, r->index) ? BIT(8) : 0;
            if ((r->index >= 1 && r->index <= 4) || r->index == 7) {
                if (!*value && s->retained[r->index == 7 ? 0 : r->index]) {
                    *value = BIT(5);
                }
            }
            break;
        case 0x1c:
            break;
        case 0x30:
            *value = s->ppu_imr[r->index];
            break;
        case 0x38:
            *value = s->ppu_isr[r->index];
            break;
        case 0x40:
            *value = s->ppu_iesr[r->index];
            break;
        case 0xfb0:
            *value = BIT(16); /* Static ON in the development runtime. */
            if (s->boot_hold && r->index != 5) {
                *value |= BIT(28) | BIT(20) | BIT(8);
                if (r->index == 0 || r->index == 6) {
                    *value |= 7 << 4; /* FVP cluster operating modes. */
                } else {
                    *value |= BIT(26); /* Dynamic FULL_RET. */
                }
            }
            break;
        case 0xfcc:
            *value = 0x11; /* PPU architecture version 1.1. */
            break;
        default:
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
    if (addr == 0x18 || addr == 0x1c) {
        *value = (addr & 4) ? s->rvbar_hi[0] : s->rvbar_lo[0];
        return MEMTX_OK;
    }
    switch (addr) {
    case 0x0:
        *value = 0x01201717;
        break;
    case 0x4:
        *value = 0x01100002;
        break;
    case 0x8:
        *value = 0x34;
        break;
    case 0x10:
    case 0x14:
        if (!s->boot_hold) {
            return MEMTX_ERROR; /* No CL0 TCM in the development runtime. */
        }
        *value = addr == 0x10 ? (SI_ITCM >> 8) | 1 : SI_DTCM >> 8;
        break;
    case 0x40:
        *value = 0x0047773d;
        break;
    case 0x70:
        *value = 1; /* Cfg2 present. */
        break;
    case 0x300:
        *value = s->cpuhalt;
        break;
    case 0x500:
        *value = s->memprotctlr;
        break;
    case 0x600:
        *value = s->safectlr;
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult si_control_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;

    if (!attrs.unspecified &&
        (!attrs.secure || (attrs.user && !s->cfg2_v23))) {
        return MEMTX_ERROR;
    }
    if (r->index >= 100) {
        s->ppu_key[r->index - 100] = false;
        if (addr != 0x60) {
            return MEMTX_ERROR;
        }
        s->ppu_key[r->index - 100] = (value & 0xff) == 0xba;
        return MEMTX_OK;
    }
    if (r->index == 5) {
        if (addr != 0 || (value != 0 && value != 5 && value != 8)) {
            return MEMTX_ERROR;
        }
        /* Do not claim power removal from running CPUs in this boot subset. */
        if (value != 8) {
            for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
                if (s->released[i] || s->power_pending[i] ||
                    (s->ppu_state[i ? i : 7] & 0xf) != 0) {
                    return MEMTX_ERROR;
                }
            }
        }
        /* shortcut: synchronous policy changes; add timing for BIST validation. */
        s->ppu_state[5] = value;
        s->ppu_policy[5] = value;
        si_release(s);
        return MEMTX_OK;
    }
    if (r->index != 99) {
        if (s->boot_hold) {
            unsigned cluster = r->index >= 6 ? 0 : 1;

            if (!s->ppu_key[cluster]) {
                return MEMTX_OK;
            }
            s->ppu_key[cluster] = false;
        }
        switch (addr) {
        case 0:
            return si_ppu_policy(s, r->index, value);
        case 0x1c:
            if (value != 1) {
                return MEMTX_ERROR;
            }
            s->ppu_state[r->index] &= ~BIT(12);
            si_update_dynamic(s);
            break;
        case 0x30:
            s->ppu_imr[r->index] = value & 0x3f;
            break;
        case 0x38:
            s->ppu_isr[r->index] &= ~(value & 0x7ff3f);
            break;
        case 0x40:
            if (value & ~0x30000U) {
                return MEMTX_ERROR;
            }
            s->ppu_iesr[r->index] = value;
            break;
        default:
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
    if (addr == 0x600) {
        if (!(s->safectlr & (1U << 16))) {
            s->safectlr = value & 0x10001;
            for (unsigned i = s->first_slot; i < 2; i++) {
                memory_region_set_enabled(s->uart[i], s->safectlr & 1);
            }
            if (!s->first_slot) {
                memory_region_set_enabled(&s->aliases[0], s->safectlr & 1);
            }
        }
        return MEMTX_OK;
    }
    if (addr == 0x300) {
        if (s->boot_hold) {
            s->cpuhalt = value & 0xf01;
            si_release(s); /* CPUHALT only delays the first fetch after reset. */
        }
        return MEMTX_OK;
    }
    if (addr == 0x500) {
        /* shortcut: error-free RAM; add ECC checking with fault injection. */
        s->memprotctlr = value & 0x133;
        return MEMTX_OK;
    }
    return MEMTX_ERROR;
}

static const MemoryRegionOps si_control_ops = {
    .read_with_attrs = si_control_read,
    .write_with_attrs = si_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void si_reset_hold(Object *obj, ResetType type)
{
    ZenaSIDomain *s = ZENA_SI_DOMAIN(obj);

    gic720ae_ras_reset(&s->ras_gic);
    s->safectlr = 1; /* Standalone loader enables UART/debug. */
    s->memprotctlr = 0x133; /* Cfg2: ROM, LM0/1 and SH1/2 protection. */
    s->cpuhalt = 0;
    for (unsigned i = s->first_slot; i < 2; i++) {
        memory_region_set_enabled(s->uart[i], true);
    }
    if (!s->first_slot) {
        memory_region_set_enabled(&s->aliases[0], true);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->ppu_state); i++) {
        s->ppu_state[i] = s->direct ? 8 : 0;
        s->ppu_policy[i] = s->ppu_state[i];
        s->ppu_imr[i] = 0x3a;
        s->ppu_isr[i] = s->ppu_iesr[i] = 0;
    }
    s->ppu_state[5] = s->boot_hold ? 0 : 8;
    s->ppu_policy[5] = s->ppu_state[5];
    if (s->boot_hold) {
        s->ppu_policy[0] = s->ppu_policy[6] = 0x70000;
    }
    memset(s->ppu_key, 0, sizeof(s->ppu_key));
    if (s->cfg2_v23) {
        timer_del(&s->ras_timer);
        memset(s->ras_records, 0, sizeof(s->ras_records));
    }
    memset(s->irq_enable, 0, sizeof(s->irq_enable));
    memset(s->irq_view, 1, sizeof(s->irq_view));
    s->irq_view[39] = 2;
    if (s->first_slot) {
        /* The standalone CL1 owns the optional memory-mapped timer. */
        s->irq_view[34] = 2;
    }
    s->view_ctl[0] = 3;
    s->view_ctl[1] = s->view_ctl[2] = 0;
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        unsigned cluster = i != 0;
        CPUState *cs = CPU(s->cpu[i]);
        s->cpu_view[i] = cluster + 1;
        s->rvbar_lo[i] = s->entry[cluster] >> 8;
        s->rvbar_hi[i] = (s->entry[cluster] & 0xfc) << 24;
        s->released[i] = !s->boot_hold && (!cluster || s->direct);
        s->power_generation[i]++;
        s->power_pending[i] = false;
        s->wake_request[i] = false;
        s->retained[i] = false;
        s->idle[i].pending = false;
        timer_del(&s->idle[i].timer);
        cpu_reset(cs);
        cpu_set_pc(cs, s->entry[cluster]);
        arm_set_cpu_power_state(s->cpu[i], s->released[i] ? PSCI_ON : PSCI_OFF);
        cs->halted = !s->released[i];
    }
    si_gic_update(s);
}

static void si_reset_exit(Object *obj, ResetType type)
{
    ZenaSIDomain *s = ZENA_SI_DOMAIN(obj);

    /* Supply the loader's power-on step after the backend GIC reset. */
    for (unsigned i = 0; i < SI_CPUS - s->first_slot; i++) {
        si_backend_write(s, SI_GIC_RD + i * 0x20000 + 0x24,
                         0, 4, MEMTXATTRS_UNSPECIFIED);
    }
    si_gic_update(s);
}

static ResettableState *si_reset_state(Object *obj)
{
    return &ZENA_SI_DOMAIN(obj)->reset_state;
}

static void si_region(ZenaSIDomain *s, SIRegion *r, unsigned index,
                      const MemoryRegionOps *ops, const char *name,
                      hwaddr base, uint64_t size)
{
    r->s = s;
    r->index = index;
    memory_region_init_io(&r->mr, OBJECT(s), ops, r, name, size);
    memory_region_add_subregion(s->root, base, &r->mr);
}

/* R82AE external error records and runtime PFG capabilities on the Cfg2 FVP. */
static const uint32_t si_ras_features[] = {
    0x8209a2, 0x9229a2, 0, 0, 0x9229a2, 0, 0, 0x9209a2, 0x9209a2, 0,
};
static const uint8_t si_ras_pfg[] = {
    [1] = 0x62, [4] = 0x66, [7] = 0x0a, [8] = 0x02,
};

static bool si_ras_shared(unsigned n)
{
    return n == 0 || (n >= 4 && n <= 6) || n >= 8;
}

static SIRASRecord *si_ras_record(SIRegion *r, unsigned n)
{
    unsigned core = r->index && si_ras_shared(n) ? 1 : r->index;

    return &r->s->ras_records[core][n];
}

/* FMU3 receives one group of level signals per complex and per core. */
static void si_ras_irq(ZenaSIDomain *s, unsigned core, bool shared)
{
    unsigned node = shared ? (core ? 128 : 0) :
                    (core ? 154 + (core - 1) * 6 : 23);
    bool fhi = false, eri = false, cri = false;

    for (unsigned n = 0; n < 10; n++) {
        SIRASRecord *r = &s->ras_records[core][n];

        if (si_ras_shared(n) != shared || !(r->status & BIT(30)) ||
            !(r->ctl & 1)) {
            continue;
        }
        if (r->status & BIT(29)) {
            if (shared && (r->ctl & BIT(13)) && (r->status & BIT(19))) {
                cri = true;
            } else {
                eri |= !!(r->ctl & BIT(2));
            }
        } else if (r->status & BIT(23)) {
            fhi |= !!(r->ctl & BIT(3));
        } else {
            fhi |= (r->ctl & BIT(8)) && (r->cec & 0x80);
        }
    }
    qemu_set_irq(zena_si_get_fmu_record(s, 3, node), fhi);
    qemu_set_irq(zena_si_get_fmu_record(s, 3, node + 1), eri);
    if (shared) {
        qemu_set_irq(zena_si_get_fmu_record(s, 3, node + 2), cri);
    }
}

static void si_ras_generate(SIRASRecord *r)
{
    unsigned types = r->pfgctl & 0x6e;

    r->pfgctl &= ~BIT(31);
    r->cdn = 0;
    if (!(r->ctl & 1) || !types) {
        return;
    }
    if (r->status & BIT(30)) {
        r->status |= BIT(27);
    }
    r->status |= BIT(30) | 0x12;
    if (types & (BIT(1) | BIT(2) | BIT(3))) {
        r->status |= BIT(29);
        r->status &= ~MAKE_64BIT_MASK(20, 2);
        if (!(types & BIT(1))) {
            r->status |= (types & BIT(2) ? 1U : 3U) << 20;
        }
    } else if (types & BIT(5)) {
        r->status |= BIT(23);
    } else {
        r->cec = (r->cec & 0x80) | ((r->cec & 0x7f) + 1);
        r->status |= BIT(25) | BIT(26);
        if (r->cec & 0x80) {
            r->status |= BIT(27);
        }
    }
}

static void si_ras_tick(void *opaque)
{
    ZenaSIDomain *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), next = INT64_MAX;

    for (unsigned core = 0; core < SI_CPUS; core++) {
        for (unsigned n = 0; n < ARRAY_SIZE(si_ras_features); n++) {
            SIRASRecord *r = &s->ras_records[core][n];

            if (!r->deadline) {
                continue;
            }
            if (r->deadline > now) {
                next = MIN(next, r->deadline);
                continue;
            }
            r->deadline = 0;
            si_ras_generate(r);
            si_ras_irq(s, core, si_ras_shared(n));
        }
    }
    if (next != INT64_MAX) {
        timer_mod(&s->ras_timer, next);
    }
}

static uint64_t si_ras_read(void *opaque, hwaddr addr, unsigned size)
{
    SIRegion *v = opaque;
    unsigned n = (addr & 0x7ff) / 64;
    uint64_t value = 0;
    unsigned pfg = n < ARRAY_SIZE(si_ras_pfg) ? si_ras_pfg[n] : 0;
    SIRASRecord *r;

    if (addr == 0xe00) {
        for (n = 0; n < ARRAY_SIZE(si_ras_features); n++) {
            if (si_ras_record(v, n)->status & BIT(30)) {
                value |= BIT(n);
            }
        }
        return value;
    }
    if (n >= ARRAY_SIZE(si_ras_features) || !si_ras_features[n]) {
        return 0;
    }
    r = si_ras_record(v, n);

    switch (addr & 0xfc38) {
    case 0:
        value = si_ras_features[n];
        break;
    case 8:
        value = r->ctl;
        break;
    case 0x10:
        value = r->status;
        break;
    case 0x20:
        value = (uint64_t)r->cec << 32;
        break;
    case 0x800:
        value = pfg ? BIT(30) | pfg : 0;
        break;
    case 0x808:
        value = pfg ? BIT(12) | r->pfgctl : 0;
        break;
    case 0x810:
        value = r->cdn;
        break;
    }
    return value >> (8 * (addr & 4));
}

static void si_ras_write(void *opaque, hwaddr addr, uint64_t value,
                         unsigned size)
{
    SIRegion *v = opaque;
    unsigned n = (addr & 0x7ff) / 64;
    unsigned pfg = n < ARRAY_SIZE(si_ras_pfg) ? si_ras_pfg[n] : 0;
    SIRASRecord *r;

    if (n >= ARRAY_SIZE(si_ras_features) || !si_ras_features[n]) {
        return;
    }
    r = si_ras_record(v, n);
    if ((addr & 0xfc38) == 0x20) {
        if ((si_ras_features[n] & BIT(13)) && (size == 8 || (addr & 4))) {
            r->cec = size == 8 ? value >> 32 : value;
        }
        return;
    }
    if (addr & 4) {
        return;
    }
    switch (addr & 0xfc38) {
    case 8:
        r->ctl = value & 0x250d;
        break;
    case 0x10: {
        uint32_t pending = r->status & 0x6b800000;

        if ((value & pending) == pending) {
            r->status &= ~(value & 0xfff80000);
        }
        break;
    }
    case 0x808:
        if (!pfg) {
            return;
        }
        r->pfgctl = value & (BIT(31) | pfg);
        r->deadline = 0;
        if (r->pfgctl & BIT(31)) {
            r->deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                (uint64_t)MAX(1U, r->cdn) * (NANOSECONDS_PER_SECOND / SI_HZ);
            timer_mod_anticipate_ns(&v->s->ras_timer, r->deadline);
        }
        return;
    case 0x810:
        if (pfg) {
            r->cdn = value;
        }
        return;
    default:
        return;
    }
    si_ras_irq(v->s, si_ras_shared(n) && v->index ? 1 : v->index,
               si_ras_shared(n));
}

static const MemoryRegionOps si_ras_ops = {
    .read = si_ras_read,
    .write = si_ras_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
};

void zena_si_set_cfg2_v23(ZenaSIDomain *s, bool enable)
{
    s->cfg2_v23 = enable;
    if (enable) {
        s->ras_gic.fhi = zena_si_get_fmu_record(s, 4, 201);
        s->ras_gic.eri = zena_si_get_fmu_record(s, 4, 202);
        timer_init_ns(&s->ras_timer, QEMU_CLOCK_VIRTUAL, si_ras_tick, s);
        for (unsigned i = 0; i < SI_CPUS; i++) {
            hwaddr base = i ? 0x28820000 + (i - 1) * MiB : 0x28020000;

            si_region(s, &s->ras[i], i, &si_ras_ops, "si-core-ras",
                      base, 0x1000);
        }
    }
}

static void si_create_fmu(ZenaSIDomain *s)
{
    DeviceState *ssu = zena_ssu_create(OBJECT(s), s->root);
    DeviceState *gic = qdev_new(TYPE_ARM_GIC720AE_FMU);
    DeviceState *ni = zena_ni710ae_fmu_create(OBJECT(s), "ni-primary-fmu",
                                             ZENA_NI_FMU_SI_PRIMARY);

    /* FVP salus_ic_elem_pri_mid.yaml: main_interconnect_fmu. */
    memory_region_add_subregion(s->root, 0x32000000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(ni), 0));
    zena_ni710ae_set_fmu(s->ni[0], ni);
    /* shortcut: parent CRI/ERI/FHI routes await the SI integration contract. */

    for (unsigned i = 0; i < ARRAY_SIZE(s->fmu); i++) {
        g_autofree char *name = g_strdup_printf("fmu%u", i);

        s->fmu[i] = qdev_new(TYPE_ARM_ZENA_FMU);
        qdev_prop_set_uint32(s->fmu[i], "fmu-number", i);
        qdev_prop_set_uint32(s->fmu[i], "critical-index", i == 4 ? 204 : 0);
        qdev_prop_set_uint32(s->fmu[i], "noncritical-index", i == 4 ? 203 : 1);
        object_property_add_child(OBJECT(s), name, OBJECT(s->fmu[i]));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(s->fmu[i]), &error_fatal);
        memory_region_add_subregion(s->root, 0x2a510000 + i * 0x10000,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(s->fmu[i]), 0));
    }
    /* This SI GIC has two GCIs and no ITS. */
    qdev_prop_set_uint32(gic, "present-mask", 0x2f);
    qdev_prop_set_uint32(gic, "gci-count", 2);
    object_property_add_child(OBJECT(s), "gic-fmu", OBJECT(gic));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gic), &error_fatal);
    memory_region_add_subregion(s->root, 0x32020000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(gic), 0));
    /* Reference SI0 config_fmu.c: paired MHU receiver/sender FMU pages. */
    static const hwaddr mhu_base[] = {
        0x321d0000, 0x321c0000, 0x32110000, 0x32100000, 0x32130000,
        0x32120000, 0x32310000, 0x32300000, 0x32330000, 0x32320000,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(mhu_base); i++) {
        g_autofree char *name = g_strdup_printf("mhu-fmu%u", i);
        DeviceState *mhu = qdev_new(TYPE_ARM_GIC720AE_FMU);

        qdev_prop_set_uint32(mhu, "mhu-profile", i % 2 ? 1 : 2);
        object_property_add_child(OBJECT(s), name, OBJECT(mhu));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(mhu), &error_fatal);
        memory_region_add_subregion(s->root, mhu_base[i],
            sysbus_mmio_get_region(SYS_BUS_DEVICE(mhu), 0));
        for (unsigned irq = 0; irq < 2; irq++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(mhu), irq,
                qdev_get_gpio_in_named(s->fmu[4], "record", 2 * i + irq));
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i,
                           qdev_get_gpio_in(s->fmu[4], i));
        for (unsigned child = 1; child < ARRAY_SIZE(s->fmu); child++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(s->fmu[child]), i,
                qdev_get_gpio_in_named(s->fmu[0], "record", 2 * (child - 1) + i));
        }
        g_autofree char *name = g_strdup_printf("fmu-root-irq%u", i);
        DeviceState *split = qdev_new(TYPE_SPLIT_IRQ);

        object_property_add_child(OBJECT(s), name, OBJECT(split));
        qdev_prop_set_uint16(split, "num-lines", 2);
        qdev_realize_and_unref(split, NULL, &error_fatal);
        qdev_connect_gpio_out(split, 0,
                              qdev_get_gpio_in(DEVICE(s->gic), 128 - 32 + i));
        qdev_connect_gpio_out(split, 1, qdev_get_gpio_in(ssu, i));
        sysbus_connect_irq(SYS_BUS_DEVICE(s->fmu[0]), i,
                            qdev_get_gpio_in(split, 0));
    }
}

static void si_create_dma(ZenaSIDomain *s)
{
    DeviceState *dma = qdev_new(TYPE_ARM_DMA350);
    DeviceState *irqs = qdev_new(TYPE_OR_IRQ);
    /* Guide IOE_ICP_ACC0 and SCP's Cfg2 IO-extension ASNI7. */
    MemoryRegion *bus = zena_ni710ae_filter(s->ni[0], 0x20000, s->root);

    object_property_add_child(OBJECT(s), "dma350", OBJECT(dma));
    object_property_add_child(OBJECT(s), "dma350-irqs", OBJECT(irqs));
    qdev_prop_set_uint16(irqs, "num-lines", 3);
    qdev_realize_and_unref(irqs, NULL, &error_fatal);
    qdev_prop_set_uint32(dma, "num-channels", 1);
    qdev_prop_set_uint32(dma, "address-width", 64);
    object_property_set_link(OBJECT(dma), "memory", OBJECT(bus),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dma), &error_fatal);
    memory_region_add_subregion(s->root, 0x08000000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dma), 0));
    for (unsigned i = 0; i < 3; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dma), i, qdev_get_gpio_in(irqs, i));
    }
    qdev_connect_gpio_out(irqs, 0, qdev_get_gpio_in(DEVICE(s->gic), 138 - 32));
}

static void si_load(ZenaSIDomain *s, unsigned cluster)
{
    g_autofree char *buf = NULL;
    gsize len;
    Elf64_Ehdr *eh;
    hwaddr base = cluster ? SI_CL1_RAM : SI_CL0_RAM;
    bool executable = false;
    uint64_t low, high;

    s->entry[cluster] = base;
    if (!s->firmware[cluster]) {
        if (!qtest_enabled() && !s->boot_hold) {
            error_report("zena-css-si requires a cl%u-firmware ELF file",
                         cluster);
            exit(1);
        }
        return;
    }
    if (!g_file_get_contents(s->firmware[cluster], &buf, &len, NULL) ||
        len < sizeof(*eh)) {
        error_report("zena-css-si: cannot read ELF %s", s->firmware[cluster]);
        exit(1);
    }
    eh = (void *)buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        le16_to_cpu(eh->e_machine) != EM_AARCH64 ||
        le16_to_cpu(eh->e_phentsize) != sizeof(Elf64_Phdr) ||
        le64_to_cpu(eh->e_phoff) > len ||
        le16_to_cpu(eh->e_phnum) >
        (len - le64_to_cpu(eh->e_phoff)) / sizeof(Elf64_Phdr)) {
        error_report("zena-css-si requires ELF64 little-endian AArch64 images");
        exit(1);
    }
    for (unsigned i = 0; i < le16_to_cpu(eh->e_phnum); i++) {
        Elf64_Phdr ph;
        uint64_t addr, size, offset, filesz;

        memcpy(&ph, buf + le64_to_cpu(eh->e_phoff) + i * sizeof(ph),
               sizeof(ph));
        if (le32_to_cpu(ph.p_type) != PT_LOAD) {
            continue;
        }
        addr = le64_to_cpu(ph.p_paddr);
        size = le64_to_cpu(ph.p_memsz);
        offset = le64_to_cpu(ph.p_offset);
        filesz = le64_to_cpu(ph.p_filesz);
        if (addr < base || size > 8 * MiB || addr - base > 8 * MiB - size ||
            filesz > size || offset > len || filesz > len - offset ||
            le64_to_cpu(ph.p_vaddr) != addr) {
            error_report("zena-css-si: ELF load segment is outside CL%u LLRAM",
                         cluster);
            exit(1);
        }
        for (unsigned j = 0; j < i; j++) {
            Elf64_Phdr previous;
            memcpy(&previous, buf + le64_to_cpu(eh->e_phoff) +
                   j * sizeof(previous), sizeof(previous));
            if (le32_to_cpu(previous.p_type) == PT_LOAD && size &&
                le64_to_cpu(previous.p_memsz) &&
                addr < le64_to_cpu(previous.p_paddr) +
                       le64_to_cpu(previous.p_memsz) &&
                le64_to_cpu(previous.p_paddr) < addr + size) {
                error_report("zena-css-si: overlapping ELF load segments");
                exit(1);
            }
        }
        executable |= (le32_to_cpu(ph.p_flags) & PF_X) &&
                      le64_to_cpu(eh->e_entry) >= addr &&
                      le64_to_cpu(eh->e_entry) - addr < size;
    }
    if (!executable || (le64_to_cpu(eh->e_entry) & 3) ||
        load_elf_as(s->firmware[cluster], NULL, NULL, NULL, &s->entry[cluster],
                    &low, &high, NULL, ELFDATA2LSB, EM_AARCH64, 0, 0,
                    &s->root_as) <= 0) {
        error_report("zena-css-si: invalid ELF entry or load failure");
        exit(1);
    }
}

static ZenaSIDomain *si_create(Object *parent, MemoryRegion *root,
                              unsigned first_cpu_index, unsigned cluster_base,
                              unsigned serial_base, const char *scp,
                              const char *zephyr, bool direct, bool cl1_only,
                              bool boot_hold)
{
    ZenaSIDomain *s = ZENA_SI_DOMAIN(object_new(TYPE_ZENA_SI_DOMAIN));
    static const hwaddr ram_base[] = {
        SI_CL0_RAM, SI_CL1_RAM, 0x40000000, 0x48000000,
    };
    static const unsigned timer_irq[] = { 30, 27, 26, 29, 28, 20, 19 };
    static const unsigned cpu_irq[] = {
        ARM_CPU_IRQ, ARM_CPU_FIQ, ARM_CPU_VIRQ, ARM_CPU_VFIQ,
    };
    DeviceState *clusters[2];
    QList *counts = qlist_new();

    object_property_add_child(parent, "si", OBJECT(s));
    object_unref(OBJECT(s));
    s->root = root;
    s->direct = direct;
    s->boot_hold = boot_hold;
    s->first_slot = cl1_only ? 1 : 0;
    s->firmware[0] = g_strdup(scp);
    s->firmware[1] = g_strdup(zephyr);
    address_space_init(&s->root_as, root, "zena-si");
    for (unsigned i = s->first_slot; i < 4; i++) {
        g_autofree char *name = g_strdup_printf("zena-si.ram%u", i);
        memory_region_init_ram_flags_nomigrate(&s->ram[i], OBJECT(s), name,
                                               8 * MiB, 0, &error_fatal);
        memory_region_add_subregion(root, ram_base[i], &s->ram[i]);
    }
    if (!cl1_only) {
        si_load(s, 0);
    }
    si_load(s, 1);
    for (unsigned i = 0; i < 3; i++) {
        static const hwaddr base[] = { 0x2a000000, 0x2a200000, 0x2a300000 };
        g_autofree char *name = g_strdup_printf("ni710ae-%u", i);

        s->ni[i] = zena_ni710ae_create(OBJECT(s), name, i);

        memory_region_add_subregion(root, base[i],
            sysbus_mmio_get_region(SYS_BUS_DEVICE(s->ni[i]), 0));
    }
    for (unsigned i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("shared-ram%u", i);
        MemoryRegion *bus;

        /* Cfg2 SH1/SH2 are primary AMNI14/15, APU0x2e000/0x30000. */
        memory_region_del_subregion(root, &s->ram[i + 2]);
        memory_region_init(&s->shared_ram_bus[i], OBJECT(s), name,
                           1ULL << 40);
        memory_region_add_subregion(&s->shared_ram_bus[i], ram_base[i + 2],
                                    &s->ram[i + 2]);
        /* The full board exports this bounded leaf through its ATU fabric. */
        bus = zena_ni710ae_filter_io(s->ni[0], i ? 0x30000 : 0x2e000,
                                     &s->shared_ram_bus[i]);
        memory_region_init_alias(&s->shared_ram_alias[i], OBJECT(s), name,
                                 bus, ram_base[i + 2], 8 * MiB);
        memory_region_add_subregion(root, ram_base[i + 2],
                                    &s->shared_ram_alias[i]);
    }
    for (unsigned c = s->first_slot; c < 2; c++) {
        g_autofree char *name = g_strdup_printf("cluster%u", c);
        MemoryRegion *bus;

        clusters[c] = qdev_new(TYPE_CPU_CLUSTER);
        object_property_add_child(OBJECT(s), name, OBJECT(clusters[c]));
        qdev_prop_set_uint32(clusters[c], "cluster-id", cluster_base + c);
        memory_region_init(&s->cpu_mem[c], OBJECT(s), name, UINT64_MAX);
        /* Reference SCP IDs: CL0 ASNI0 APU0x5000, CL1 ASNI2 APU0x8000. */
        bus = zena_ni710ae_filter(s->ni[0], c ? 0x8000 : 0x5000, root);
        memory_region_init_alias(&s->cpu_alias[c], OBJECT(s), "si-bus", bus,
                                 0, 1ULL << 40);
        memory_region_add_subregion_overlap(&s->cpu_mem[c], 0,
                                            &s->cpu_alias[c], -1);
        memory_region_init_io(&s->denied[c], OBJECT(s), &si_denied_ops, s,
                              "other-gic-view", c ? 2 * MiB : MiB);
        memory_region_add_subregion(&s->cpu_mem[c],
                                    c ? SI_GIC_BASE : SI_GIC_BASE + 2 * MiB,
                                    &s->denied[c]);
        address_space_init(&s->cpu_as[c], &s->cpu_mem[c], name);
    }
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        unsigned c = i != 0;
        g_autofree char *name = g_strdup_printf("cpu%u", i);
        MemoryRegion *cpu_memory = &s->cpu_mem[c];

        s->cpu[i] = ARM_CPU(object_new(ARM_CPU_TYPE_NAME("cortex-r82ae")));
        object_property_add_child(OBJECT(clusters[c]), name, OBJECT(s->cpu[i]));
        if (s->boot_hold && !i) {
            static const hwaddr tcm_base[] = { SI_ITCM, SI_DTCM };

            for (unsigned j = 0; j < 2; j++) {
                const char *tcm_name = j ? "cl0-dtcm" : "cl0-itcm";

                memory_region_init_ram_flags_nomigrate(&s->cl0_tcm[j],
                    OBJECT(s), tcm_name, 32 * KiB, 0, &error_fatal);
                memory_region_add_subregion(cpu_memory, tcm_base[j],
                                            &s->cl0_tcm[j]);
                memory_region_init_alias(&s->cl0_tcm_alias[j], OBJECT(s),
                    tcm_name, &s->cl0_tcm[j], 0, 32 * KiB);
                memory_region_add_subregion(root, tcm_base[j] + 0x10000000,
                                            &s->cl0_tcm_alias[j]);
                s->cpu[i]->r82_tcm_base[j] = tcm_base[j];
            }
            s->cpu[i]->r82_tcm_size = 32 * KiB;
            s->cpu[i]->r82_cfgitcmen = true;
        }
        if (cl1_only) {
            unsigned core = i - 1;
            static const hwaddr tcm_base[] = { SI_ITCM, SI_DTCM };

            memory_region_init(&s->cl1_mem[core], OBJECT(s), name,
                               UINT64_MAX);
            memory_region_init_alias(&s->cl1_alias[core], OBJECT(s),
                                     "cl1-bus", cpu_memory, 0, UINT64_MAX);
            memory_region_add_subregion_overlap(&s->cl1_mem[core], 0,
                                                &s->cl1_alias[core], -1);
            cpu_memory = &s->cl1_mem[core];
            for (unsigned j = 0; j < 2; j++) {
                g_autofree char *tcm_name =
                    g_strdup_printf("cl1-cpu%u-%ctcm", core, j ? 'd' : 'i');

                memory_region_init_ram_flags_nomigrate(&s->tcm[core][j],
                    OBJECT(s), tcm_name, SI_TCM_SIZE, 0, &error_fatal);
                memory_region_add_subregion(cpu_memory, tcm_base[j],
                                            &s->tcm[core][j]);
                s->cpu[i]->r82_tcm_base[j] = tcm_base[j];
            }
            s->cpu[i]->r82_tcm_size = SI_TCM_SIZE;
            SET_IDREG_DEMUX(&s->cpu[i]->isar, CCSIDR_EL1, 0,
                make_ccsidr(CCSIDR_FORMAT_LEGACY, 4, 64, 64 * KiB, 7));
            SET_IDREG_DEMUX(&s->cpu[i]->isar, CCSIDR_EL1, 1,
                make_ccsidr(CCSIDR_FORMAT_LEGACY, 4, 64, 64 * KiB, 2));
        }
        object_property_set_link(OBJECT(s->cpu[i]), "memory",
                                 OBJECT(cpu_memory), &error_fatal);
        object_property_set_link(OBJECT(s->cpu[i]), "secure-memory",
                                 OBJECT(cpu_memory), &error_fatal);
        object_property_set_int(OBJECT(s->cpu[i]), "mp-affinity",
                                si_affinity(i), &error_fatal);
        object_property_set_int(OBJECT(s->cpu[i]), "rvbar", s->entry[c],
                                &error_fatal);
        object_property_set_int(OBJECT(s->cpu[i]), "cntfrq", SI_HZ,
                                &error_fatal);
        object_property_set_bool(OBJECT(s->cpu[i]), "start-powered-off",
                                 s->boot_hold || (i && !s->direct), &error_fatal);
        s->idle[i].s = s;
        s->idle[i].cpu = i;
        timer_init_ns(&s->idle[i].timer, QEMU_CLOCK_VIRTUAL,
                      si_retention_timeout, &s->idle[i]);
        s->cpu[i]->idle_opaque = &s->idle[i];
        s->cpu[i]->idle_callback = si_cpu_idle;
        qdev_realize(DEVICE(s->cpu[i]), NULL, &error_fatal);
        assert(CPU(s->cpu[i])->cpu_index ==
               first_cpu_index + i - s->first_slot);
    }
    for (unsigned c = s->first_slot; c < 2; c++) {
        qdev_realize(clusters[c], NULL, &error_fatal);
    }
    s->gic = ARM_GICV3_COMMON(qdev_new(TYPE_ARM_GIC720AE));
    object_property_add_child(OBJECT(s), "gic", OBJECT(s->gic));
    qdev_prop_set_uint32(DEVICE(s->gic), "revision", 3);
    qdev_prop_set_uint32(DEVICE(s->gic), "num-cpu", SI_CPUS - s->first_slot);
    qdev_prop_set_uint32(DEVICE(s->gic), "first-cpu-index", first_cpu_index);
    qdev_prop_set_uint32(DEVICE(s->gic), "num-irq", SI_IRQS);
    qdev_prop_set_bit(DEVICE(s->gic), "has-security-extensions", false);
    qdev_prop_set_bit(DEVICE(s->gic), "has-lpi", false);
    qlist_append_int(counts, SI_CPUS - s->first_slot);
    qdev_prop_set_array(DEVICE(s->gic), "redist-region-count", counts);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gic), &error_fatal);
    memory_region_init(&s->backend, OBJECT(s), "si-gic-backend",
                       SI_GIC_VIEW_SIZE);
    memory_region_add_subregion(&s->backend, 0,
                               sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic),
                                                      0));
    memory_region_add_subregion(&s->backend, SI_GIC_RD,
                               sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic),
                                                      1));
    address_space_init(&s->backend_as, &s->backend, "si-gic-backend");
    s->gic->view_enabled = si_view_enabled;
    s->gic->irq_allowed = si_irq_allowed;
    s->gic->sgi_allowed = si_sgi_allowed;
    s->gic->view_opaque = s;
    for (unsigned v = cl1_only ? 2 : 0; v < 3; v++) {
        si_region(s, &s->views[v], v, &si_gic_ops, "si-gic-view",
                  SI_GIC_BASE + v * MiB, MiB);
    }
    for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
        unsigned backend_cpu = i - s->first_slot;
        unsigned num_cpus = SI_CPUS - s->first_slot;
        unsigned base = SI_IRQS - 32 + backend_cpu * 32;
        g_autofree char *wake = g_strdup_printf("wake-request[%u]", backend_cpu);

        qemu_init_irq_child(OBJECT(s), wake, &s->wake_in[i],
                            si_cpu_wake, s, i);
        qdev_connect_gpio_out_named(DEVICE(s->gic), wake, 0, &s->wake_in[i]);
        for (unsigned j = 0; j < ARRAY_SIZE(timer_irq); j++) {
            qdev_connect_gpio_out(DEVICE(s->cpu[i]), j,
                                  qdev_get_gpio_in(DEVICE(s->gic),
                                                   base + timer_irq[j]));
        }
        for (unsigned j = 0; j < ARRAY_SIZE(cpu_irq); j++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(s->gic),
                               backend_cpu + j * num_cpus,
                               qdev_get_gpio_in(DEVICE(s->cpu[i]), cpu_irq[j]));
        }
    }
    for (unsigned i = s->first_slot; i < 2; i++) {
        DeviceState *uart = qdev_new(TYPE_PL011);
        Clock *clk = clock_new(OBJECT(s), i ? "uart1-clock" : "uart0-clock");

        object_property_add_child(OBJECT(s), i ? "uart1" : "uart0",
                                  OBJECT(uart));
        clock_set_hz(clk, 24000000);
        qdev_connect_clock_in(uart, "clk", clk);
        qdev_prop_set_chr(uart, "chardev",
                          serial_hd(serial_base + i - s->first_slot));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
        s->uart[i] = sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0);
        memory_region_add_subregion(root, 0x2a400000 + i * 0x10000,
                                    s->uart[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                           qdev_get_gpio_in(DEVICE(s->gic),
                                            (i ? 39 : 40) - 32));
        if (!i) {
            memory_region_init_alias(&s->aliases[0], OBJECT(s), "cl0-uart-spp",
                                     s->uart[i], 0, 0x1000);
            memory_region_add_subregion(root, 0x170400000ULL, &s->aliases[0]);
        }
    }
    s->timer = zena_smd_timer_create(OBJECT(s), "timer", 1, SI_HZ);
    memory_region_add_subregion(root, 0x2a6f0000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->timer), 0));
    memory_region_add_subregion(root, 0x2a720000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->timer), 1));
    sysbus_connect_irq(SYS_BUS_DEVICE(s->timer), 0,
                       qdev_get_gpio_in(DEVICE(s->gic), 34 - 32));
    if (!cl1_only) {
        memory_region_init_alias(&s->aliases[1], OBJECT(s), "cl0-timer-spp",
                                 sysbus_mmio_get_region(SYS_BUS_DEVICE(s->timer), 1),
                                 0, 0x10000);
        memory_region_add_subregion(root, 0x170720000ULL, &s->aliases[1]);
        si_region(s, &s->sysctl, 99, &si_control_ops, "si-system-control",
                  0x2a6b0000, 0x10000);
        si_region(s, &s->ppu[5], 5, &si_control_ops, "si-systop-ppu",
                  0x2a600000, 0x1000);
        for (unsigned i = 0; i < 2; i++) {
            si_region(s, &s->safety[i], 100 + i, &si_control_ops,
                      "si-cluster-safety", 0x28080000 + i * 0x800000, 0x1000);
            si_region(s, &s->ppu[6 + i], 6 + i, &si_control_ops,
                      "si-cl0-ppu", i ? 0x28040000 : 0x28010000, 0x1000);
        }
        for (unsigned i = 0; i < 5; i++) {
            si_region(s, &s->ppu[i], i, &si_control_ops, "si-cl1-ppu",
                      i ? 0x28840000 + (i - 1) * 0x100000 : 0x28810000,
                      0x1000);
        }
    }
    if (!cl1_only) {
        si_create_fmu(s);
    }
    si_create_dma(s);
    if (s->boot_hold) {
        for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
            arm_cpu_set_wfi_callback(s->cpu[i], si_cpu_wfi, s);
        }
    }
    qemu_register_resettable(OBJECT(s));
    s->initialized = true;
    return s;
}

ZenaSIDomain *zena_si_create(Object *parent, MemoryRegion *root,
                            unsigned first_cpu_index, unsigned cluster_base,
                            unsigned serial_base, const char *scp,
                            const char *zephyr, bool direct, bool boot_hold)
{
    return si_create(parent, root, first_cpu_index, cluster_base, serial_base,
                     scp, zephyr, direct, false, boot_hold);
}

static void si_domain_finalize(Object *obj)
{
    ZenaSIDomain *s = ZENA_SI_DOMAIN(obj);

    if (s->initialized) {
        if (s->cfg2_v23) {
            timer_del(&s->ras_timer);
        }
        if (s->boot_hold) {
            for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
                arm_cpu_set_wfi_callback(s->cpu[i], NULL, NULL);
            }
        }
        for (unsigned i = s->first_slot; i < SI_CPUS; i++) {
            s->cpu[i]->idle_callback = NULL;
            s->cpu[i]->idle_opaque = NULL;
            timer_del(&s->idle[i].timer);
        }
        if (s->counter_attached) {
            notifier_remove(&s->counter_notifier);
        }
        qemu_unregister_resettable(obj);
        address_space_destroy(&s->backend_as);
        for (unsigned c = s->first_slot; c < ARRAY_SIZE(s->cpu_as); c++) {
            address_space_destroy(&s->cpu_as[c]);
        }
        address_space_destroy(&s->root_as);
    }
    g_free(s->firmware[0]);
    g_free(s->firmware[1]);
}

qemu_irq zena_si_get_irq(ZenaSIDomain *s, unsigned intid)
{
    assert(intid >= 32 && intid < SI_IRQS);
    return qdev_get_gpio_in(DEVICE(s->gic), intid - 32);
}

qemu_irq zena_si_get_fmu_record(ZenaSIDomain *s, unsigned fmu, unsigned record)
{
    assert(fmu < ARRAY_SIZE(s->fmu) && record < 384);
    return qdev_get_gpio_in_named(s->fmu[fmu], "record", record);
}

static void si_init(MachineState *ms)
{
    ZenaSIState *s = ZENA_SI(ms);
    unsigned cpus = s->cl1_only ? 4 : SI_CPUS;
    uint64_t ram_size = s->cl1_only ? 24 * MiB : SI_RAM_SIZE;

    if ((!tcg_enabled() && !qtest_enabled()) || ms->smp.cpus != cpus ||
        ms->smp.max_cpus != cpus || ms->ram_size != ram_size ||
        ms->maxram_size != ms->ram_size ||
        ms->kernel_filename || ms->firmware || ms->dtb || ms->initrd_filename ||
        (ms->kernel_cmdline && *ms->kernel_cmdline)) {
        error_report("zena-css-si%s requires TCG, %u CPUs, %uM fixed RAM "
                     "and dedicated firmware properties", s->cl1_only ?
                     "-cl1" : "", cpus, (unsigned)(ram_size / MiB));
        exit(1);
    }
    if (s->cl1_only && (s->firmware[0] || !s->direct)) {
        error_report("zena-css-si-cl1 requires boot-mode=direct and no "
                     "cl0-firmware");
        exit(1);
    }
    error_setg(&s->migration_blocker, "zena-css-si does not support migration");
    migrate_add_blocker(&s->migration_blocker, &error_fatal);
    s->domain = si_create(OBJECT(s), get_system_memory(), 0, 0, 0,
                         s->firmware[0], s->firmware[1], s->direct,
                         s->cl1_only, false);
}

static char *si_get_cl0(Object *obj, Error **errp)
{
    return g_strdup(ZENA_SI(obj)->firmware[0]);
}

static char *si_get_cl1(Object *obj, Error **errp)
{
    return g_strdup(ZENA_SI(obj)->firmware[1]);
}

static void si_set_cl0(Object *obj, const char *val, Error **errp)
{
    g_free(ZENA_SI(obj)->firmware[0]);
    ZENA_SI(obj)->firmware[0] = g_strdup(val);
}

static void si_set_cl1(Object *obj, const char *val, Error **errp)
{
    g_free(ZENA_SI(obj)->firmware[1]);
    ZENA_SI(obj)->firmware[1] = g_strdup(val);
}

static char *si_get_mode(Object *obj, Error **errp)
{
    return g_strdup(ZENA_SI(obj)->direct ? "direct" : "scp-release");
}

static void si_set_mode(Object *obj, const char *val, Error **errp)
{
    if (strcmp(val, "direct") && strcmp(val, "scp-release")) {
        error_setg(errp, "zena-css-si boot-mode must be direct or scp-release");
        return;
    }
    ZENA_SI(obj)->direct = !strcmp(val, "direct");
}

static void si_finalize(Object *obj)
{
    ZenaSIState *s = ZENA_SI(obj);
    g_free(s->firmware[0]);
    g_free(s->firmware[1]);
    migrate_del_blocker(&s->migration_blocker);
}

static const CPUArchIdList *si_possible_cpus(MachineState *ms)
{
    unsigned first = ZENA_SI(ms)->cl1_only ? 1 : 0;
    unsigned count = SI_CPUS - first;

    if (!ms->possible_cpus) {
        ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) +
                                     count * sizeof(CPUArchId));
        ms->possible_cpus->len = count;
        for (unsigned i = 0; i < count; i++) {
            unsigned slot = i + first;
            CPUArchId *id = &ms->possible_cpus->cpus[i];
            id->type = ms->cpu_type;
            id->vcpus_count = 1;
            id->arch_id = si_affinity(slot);
            id->props.has_socket_id = true;
            id->props.socket_id = 0;
            id->props.has_cluster_id = true;
            id->props.cluster_id = slot != 0;
            id->props.has_core_id = true;
            id->props.core_id = slot ? slot - 1 : 0;
            id->props.has_thread_id = true;
            id->props.thread_id = 0;
        }
    }
    return ms->possible_cpus;
}

static CpuInstanceProperties si_cpu_props(MachineState *ms, unsigned index)
{
    return si_possible_cpus(ms)->cpus[index].props;
}

static void si_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const cpus[] = {
        ARM_CPU_TYPE_NAME("cortex-r82ae"), NULL,
    };
    mc->desc = "Zena CSS Safety Island (CL0 SCP + CL1 Zephyr runtime)";
    mc->init = si_init;
    mc->possible_cpu_arch_ids = si_possible_cpus;
    mc->cpu_index_to_instance_props = si_cpu_props;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-r82ae");
    mc->valid_cpu_types = cpus;
    mc->default_cpus = mc->min_cpus = mc->max_cpus = SI_CPUS;
    mc->default_ram_size = SI_RAM_SIZE;
    mc->no_cdrom = true;
    mc->block_default_type = IF_NONE;
    object_class_property_add_str(oc, "cl0-firmware", si_get_cl0, si_set_cl0);
    object_class_property_add_str(oc, "cl1-firmware", si_get_cl1, si_set_cl1);
    object_class_property_add_str(oc, "boot-mode", si_get_mode, si_set_mode);
}

static const TypeInfo si_type = {
    .name = TYPE_ZENA_SI,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ZenaSIState),
    .class_init = si_class_init,
    .instance_finalize = si_finalize,
};

static void si_cl1_instance_init(Object *obj)
{
    ZenaSIState *s = ZENA_SI(obj);

    s->cl1_only = true;
    s->direct = true;
}

static void si_cl1_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Zena CSS Safety Island CL1 only (Zephyr SMP4 runtime)";
    mc->default_cpus = mc->min_cpus = mc->max_cpus = 4;
    mc->default_ram_size = 24 * MiB;
}

static const TypeInfo si_cl1_type = {
    .name = TYPE_ZENA_SI_CL1,
    .parent = TYPE_ZENA_SI,
    .instance_init = si_cl1_instance_init,
    .class_init = si_cl1_class_init,
};
static void si_domain_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->get_state = si_reset_state;
    rc->phases.hold = si_reset_hold;
    rc->phases.exit = si_reset_exit;
}

static const TypeInfo si_domain_type = {
    .name = TYPE_ZENA_SI_DOMAIN,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(ZenaSIDomain),
    .instance_finalize = si_domain_finalize,
    .class_init = si_domain_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_RESETTABLE_INTERFACE },
        { }
    },
};

static void si_register_types(void)
{
    type_register_static(&si_domain_type);
    type_register_static(&si_type);
    type_register_static(&si_cl1_type);
}
type_init(si_register_types);
