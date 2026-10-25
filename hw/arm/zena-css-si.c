/*
 * Zena CSS Safety Island runtime domain (FVP Cfg2 topology).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Local development: CL0 SCP and CL1 Zephyr, without the AP/RSE boot chain.
 * Physical lockstep, ATU and retention are not modeled.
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
#include "hw/intc/arm_gicv3.h"
#include "hw/intc/arm-gic720ae-fmu.h"
#include "hw/intc/arm-zena-fmu.h"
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
    MemoryRegion ram[4], cpu_mem[2], cpu_alias[2], denied[2];
    MemoryRegion cl1_mem[4], cl1_alias[4], tcm[4][2];
    AddressSpace cpu_as[2];
    MemoryRegion backend;
    AddressSpace backend_as;
    GICv3State *gic;
    SIRegion views[3], timer_frame, timer_ctl, sysctl, ppu[5];
    MemoryRegion aliases[2];
    MemoryRegion *uart[2];
    QEMUTimer *timer;
    uint64_t cval, entry[2];
    uint32_t timer_control, cntacr, cntnsar;
    uint32_t view_ctl[3], irq_enable[SI_IRQS / 32];
    uint8_t irq_view[SI_IRQS], cpu_view[SI_CPUS];
    uint32_t ppu_state[5], safectlr;
    uint32_t rvbar_lo[SI_CPUS], rvbar_hi[SI_CPUS];
    bool released[SI_CPUS];
    bool direct;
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

static uint64_t si_counter(void)
{
    /* Match the CPU generic counter's fixed epoch/period, including reset. */
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
           (NANOSECONDS_PER_SECOND / SI_HZ);
}

static bool si_timer_pending(ZenaSIDomain *s)
{
    return (s->timer_control & 1) && si_counter() >= s->cval;
}

static void si_timer_update(void *opaque)
{
    ZenaSIDomain *s = opaque;

    timer_del(s->timer);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(s->gic), 34 - 32),
                 si_timer_pending(s) && !(s->timer_control & 2));
    if ((s->timer_control & 1) && !si_timer_pending(s) &&
        s->cval <= INT64_MAX / 10) {
        timer_mod_ns(s->timer, s->cval * 10);
    }
}

static MemTxResult si_timer_read(void *opaque, hwaddr addr, uint64_t *value,
                                unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;

    *value = 0;
    if (size == 8 && (r->index || (addr != 0 && addr != 0x20))) {
        return MEMTX_ERROR;
    }
    if (r->index) {
        switch (addr) {
        case 0:
            *value = SI_HZ;
            break;
        case 4:
            *value = s->cntnsar;
            break;
        case 8:
            *value = 1; /* Frame 0 physical timer only. */
            break;
        case 0x40:
            *value = s->cntacr;
            break;
        default:
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
    if (!attrs.unspecified && !attrs.secure && !(s->cntnsar & 1)) {
        return MEMTX_ERROR;
    }
    if (!attrs.unspecified &&
        !((addr < 8 && (s->cntacr & 1)) ||
          (addr == 0x10 && (s->cntacr & 4)) ||
          (addr >= 0x20 && (s->cntacr & 0x20)))) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = size == 8 ? si_counter() : (uint32_t)si_counter();
        break;
    case 4:
        *value = si_counter() >> 32;
        break;
    case 0x10:
        *value = SI_HZ;
        break;
    case 0x20:
        *value = size == 8 ? s->cval : (uint32_t)s->cval;
        break;
    case 0x24:
        *value = s->cval >> 32;
        break;
    case 0x28:
        *value = (uint32_t)(s->cval - si_counter());
        break;
    case 0x2c:
        *value = s->timer_control | (si_timer_pending(s) << 2);
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult si_timer_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;

    if (size == 8 && (r->index || addr != 0x20)) {
        return MEMTX_ERROR;
    }
    if (r->index) {
        if (!attrs.unspecified && !attrs.secure) {
            return MEMTX_ERROR;
        }
        switch (addr) {
        case 0:
            return value == SI_HZ ? MEMTX_OK : MEMTX_ERROR;
        case 4:
            s->cntnsar = value & 1;
            break;
        case 0x40:
            s->cntacr = value & 0x25;
            break;
        default:
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
    if (!attrs.unspecified && !attrs.secure && !(s->cntnsar & 1)) {
        return MEMTX_ERROR;
    }
    if (!attrs.unspecified && !(s->cntacr & 0x20)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x20:
        s->cval = size == 8 ? value : deposit64(s->cval, 0, 32, value);
        break;
    case 0x24:
        s->cval = deposit64(s->cval, 32, 32, value);
        break;
    case 0x28:
        s->cval = si_counter() + (int32_t)value;
        break;
    case 0x2c:
        s->timer_control = value & 3;
        break;
    default:
        return MEMTX_ERROR;
    }
    si_timer_update(s);
    return MEMTX_OK;
}

static const MemoryRegionOps si_timer_ops = {
    .read_with_attrs = si_timer_read,
    .write_with_attrs = si_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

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

static void si_start_cpu(CPUState *cs, run_on_cpu_data data)
{
    ARMCPU *cpu = ARM_CPU(cs);

    cpu_reset(cs);
    cpu_set_pc(cs, data.host_ulong);
    arm_set_cpu_power_state(cpu, PSCI_ON);
    cs->halted = false;
}

static void si_release(ZenaSIDomain *s)
{
    for (unsigned i = 1; i < SI_CPUS; i++) {
        if (s->ppu_state[0] == 8 && s->ppu_state[i] == 8 && !s->released[i]) {
            uint64_t vector = ((uint64_t)s->rvbar_lo[i] << 8) |
                              ((s->rvbar_hi[i] >> 26) << 2);
            s->released[i] = true;
            async_run_on_cpu(CPU(s->cpu[i]), si_start_cpu,
                             RUN_ON_CPU_HOST_ULONG(vector));
        }
    }
}

static MemTxResult si_control_read(void *opaque, hwaddr addr, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    SIRegion *r = opaque;
    ZenaSIDomain *s = r->s;

    *value = 0;
    if (r->index != 99) {
        if (addr == 0 || addr == 8) {
            *value = s->ppu_state[r->index];
            return MEMTX_OK;
        }
        return MEMTX_ERROR;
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
    case 0x40:
        *value = 0x0047773d;
        break;
    case 0x70:
        *value = 1; /* Cfg2 present. */
        break;
    case 0x300:
        *value = 0; /* Released CPUs ignore subsequent CPUHALT. */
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

    if (!attrs.unspecified && (!attrs.secure || attrs.user)) {
        return MEMTX_ERROR;
    }
    if (r->index != 99) {
        if (addr != 0 || value != 8) {
            /* Runtime power-off/retention are unsupported. */
            return MEMTX_ERROR;
        }
        s->ppu_state[r->index] = 8;
        si_release(s);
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

    s->timer_control = 0;
    s->cval = 0;
    s->cntacr = 0x25;
    s->cntnsar = 0;
    si_timer_update(s);
    s->safectlr = 1; /* Standalone loader enables UART/debug. */
    for (unsigned i = s->first_slot; i < 2; i++) {
        memory_region_set_enabled(s->uart[i], true);
    }
    if (!s->first_slot) {
        memory_region_set_enabled(&s->aliases[0], true);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->ppu_state); i++) {
        s->ppu_state[i] = s->direct ? 8 : 0;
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
        s->released[i] = !cluster || s->direct;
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

static void si_create_fmu(ZenaSIDomain *s)
{
    DeviceState *fmu[5];
    DeviceState *gic = qdev_new(TYPE_ARM_GIC720AE_FMU);

    for (unsigned i = 0; i < ARRAY_SIZE(fmu); i++) {
        g_autofree char *name = g_strdup_printf("fmu%u", i);

        fmu[i] = qdev_new(TYPE_ARM_ZENA_FMU);
        qdev_prop_set_uint32(fmu[i], "fmu-number", i);
        qdev_prop_set_uint32(fmu[i], "critical-index", i == 4 ? 204 : 0);
        qdev_prop_set_uint32(fmu[i], "noncritical-index", i == 4 ? 203 : 1);
        object_property_add_child(OBJECT(s), name, OBJECT(fmu[i]));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(fmu[i]), &error_fatal);
        memory_region_add_subregion(s->root, 0x2a510000 + i * 0x10000,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(fmu[i]), 0));
    }
    /* This SI GIC has two GCIs and no ITS. */
    qdev_prop_set_uint32(gic, "present-mask", 0x2f);
    qdev_prop_set_uint32(gic, "gci-count", 2);
    object_property_add_child(OBJECT(s), "gic-fmu", OBJECT(gic));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gic), &error_fatal);
    memory_region_add_subregion(s->root, 0x32020000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(gic), 0));
    for (unsigned i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i,
                           qdev_get_gpio_in(fmu[4], i));
        for (unsigned child = 1; child < ARRAY_SIZE(fmu); child++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(fmu[child]), i,
                qdev_get_gpio_in_named(fmu[0], "record", 2 * (child - 1) + i));
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(fmu[0]), i,
                           qdev_get_gpio_in(DEVICE(s->gic), 128 - 32 + i));
    }
}

static void si_create_dma(ZenaSIDomain *s)
{
    DeviceState *dma = qdev_new(TYPE_ARM_DMA350);
    DeviceState *irqs = qdev_new(TYPE_OR_IRQ);

    object_property_add_child(OBJECT(s), "dma350", OBJECT(dma));
    object_property_add_child(OBJECT(s), "dma350-irqs", OBJECT(irqs));
    qdev_prop_set_uint16(irqs, "num-lines", 3);
    qdev_realize_and_unref(irqs, NULL, &error_fatal);
    qdev_prop_set_uint32(dma, "num-channels", 1);
    qdev_prop_set_uint32(dma, "address-width", 64);
    object_property_set_link(OBJECT(dma), "memory", OBJECT(s->root),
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
        if (!qtest_enabled()) {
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
                              const char *zephyr, bool direct, bool cl1_only)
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
    for (unsigned c = s->first_slot; c < 2; c++) {
        g_autofree char *name = g_strdup_printf("cluster%u", c);
        clusters[c] = qdev_new(TYPE_CPU_CLUSTER);
        object_property_add_child(OBJECT(s), name, OBJECT(clusters[c]));
        qdev_prop_set_uint32(clusters[c], "cluster-id", cluster_base + c);
        memory_region_init(&s->cpu_mem[c], OBJECT(s), name, UINT64_MAX);
        memory_region_init_alias(&s->cpu_alias[c], OBJECT(s), "si-bus", root,
                                 0, UINT64_MAX);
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
                                 i && !s->direct, &error_fatal);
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
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, si_timer_update, s);
    si_region(s, &s->timer_frame, 0, &si_timer_ops, "si-timer",
              0x2a720000, 0x10000);
    si_region(s, &s->timer_ctl, 1, &si_timer_ops, "si-timer-control",
              0x2a6f0000, 0x10000);
    if (!cl1_only) {
        memory_region_init_alias(&s->aliases[1], OBJECT(s), "cl0-timer-spp",
                                 &s->timer_frame.mr, 0, 0x10000);
        memory_region_add_subregion(root, 0x170720000ULL, &s->aliases[1]);
        si_region(s, &s->sysctl, 99, &si_control_ops, "si-system-control",
                  0x2a6b0000, 0x10000);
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
    qemu_register_resettable(OBJECT(s));
    s->initialized = true;
    return s;
}

ZenaSIDomain *zena_si_create(Object *parent, MemoryRegion *root,
                            unsigned first_cpu_index, unsigned cluster_base,
                            unsigned serial_base, const char *scp,
                            const char *zephyr, bool direct)
{
    return si_create(parent, root, first_cpu_index, cluster_base, serial_base,
                     scp, zephyr, direct, false);
}

static void si_domain_finalize(Object *obj)
{
    ZenaSIDomain *s = ZENA_SI_DOMAIN(obj);

    if (s->initialized) {
        qemu_unregister_resettable(obj);
        timer_del(s->timer);
        timer_free(s->timer);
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
                         s->cl1_only);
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
