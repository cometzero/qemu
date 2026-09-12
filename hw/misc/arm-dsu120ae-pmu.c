/*
 * DSU-120AE cluster performance monitors (TRM 107721/0001).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/arm-dsu120ae-pmu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

#define PMCR_E BIT(0)
#define PMCR_FZO BIT(9)
#define COUNTER_MASK 0x3f
#define EVENT_MASK 0xa000ffffU
#define CYCLES 0x11

static bool counting(ARMDSU120AEPMUState *s, unsigned n)
{
    /*
     * ponytail: only the unclassified CYCLES clock event has a source.
     * Transaction security filters apply to future transaction event sources,
     * not to the shared clock. No L3/CHI/cache transactions are synthesized.
     */
    return (s->control & PMCR_E) && (s->enabled & BIT(n)) &&
           !((s->control & PMCR_FZO) && s->overflow) &&
           (s->event[n] & 0xffff) == CYCLES;
}

static void pmu_update(ARMDSU120AEPMUState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t delta = now >= s->last_update ? now - s->last_update : 0;
    uint32_t overflow = 0;
    unsigned i;

    /* A fixed 1 GHz functional clock, consistent with the TCG CPU timebase. */
    if (s->control & PMCR_FZO) {
        for (i = 0; i < 6; i++) {
            uint64_t remaining = -s->counter[i];

            if (counting(s, i) && remaining && remaining < delta) {
                delta = remaining;
            }
        }
    }
    for (i = 0; i < 6; i++) {
        if (counting(s, i)) {
            uint64_t old = s->counter[i];

            s->counter[i] += delta;
            if (s->counter[i] < old) {
                overflow |= BIT(i);
            }
        }
    }
    s->overflow |= overflow;
    s->last_update = now;
}

static void pmu_schedule(ARMDSU120AEPMUState *s)
{
    uint64_t nearest = UINT64_MAX;
    unsigned i;

    timer_del(s->timer);
    qemu_set_irq(s->irq, (s->overflow & s->inten) != 0);
    for (i = 0; i < 6; i++) {
        uint64_t remaining = -s->counter[i];

        if (counting(s, i) && remaining) {
            nearest = MIN(nearest, remaining);
        }
    }
    if (nearest <= INT64_MAX - s->last_update) {
        timer_mod_ns(s->timer, s->last_update + nearest);
    }
}

static void pmu_tick(void *opaque)
{
    ARMDSU120AEPMUState *s = opaque;

    pmu_update(s);
    pmu_schedule(s);
}

uint64_t arm_dsu120ae_pmu_read(ARMDSU120AEPMUState *s,
                              enum ARMDSU120AEPMUReg reg)
{
    pmu_update(s);
    pmu_schedule(s);
    switch (reg) {
    case ARM_DSU120AE_PMU_PMCR:
        return s->control | (6 << 11);
    case ARM_DSU120AE_PMU_CNTENSET:
    case ARM_DSU120AE_PMU_CNTENCLR:
        return s->enabled;
    case ARM_DSU120AE_PMU_OVSSET:
    case ARM_DSU120AE_PMU_OVSCLR:
        return s->overflow;
    case ARM_DSU120AE_PMU_INTENSET:
    case ARM_DSU120AE_PMU_INTENCLR:
        return s->inten;
    case ARM_DSU120AE_PMU_SELR:
        return s->selector < 6 || s->selector == 31 ? s->selector : 0;
    case ARM_DSU120AE_PMU_XEVTYPER:
        return s->selector < 6 ? s->event[s->selector] : 0;
    case ARM_DSU120AE_PMU_XEVCNTR:
        return s->selector < 6 ? s->counter[s->selector] : 0;
    case ARM_DSU120AE_PMU_CEID0:
        /* Advertise only the event that this functional model counts. */
        return BIT(CYCLES);
    case ARM_DSU120AE_PMU_MDCR:
        return s->mdcr;
    default:
        return 0;
    }
}

void arm_dsu120ae_pmu_write(ARMDSU120AEPMUState *s,
                           enum ARMDSU120AEPMUReg reg, uint64_t value)
{
    pmu_update(s);
    switch (reg) {
    case ARM_DSU120AE_PMU_PMCR:
        s->control = value & (PMCR_E | PMCR_FZO);
        break;
    case ARM_DSU120AE_PMU_CNTENSET:
        s->enabled |= value & COUNTER_MASK;
        break;
    case ARM_DSU120AE_PMU_CNTENCLR:
        s->enabled &= ~(value & COUNTER_MASK);
        break;
    case ARM_DSU120AE_PMU_OVSSET:
        s->overflow |= value & COUNTER_MASK;
        break;
    case ARM_DSU120AE_PMU_OVSCLR:
        s->overflow &= ~(value & COUNTER_MASK);
        break;
    case ARM_DSU120AE_PMU_INTENSET:
        s->inten |= value & COUNTER_MASK;
        break;
    case ARM_DSU120AE_PMU_INTENCLR:
        s->inten &= ~(value & COUNTER_MASK);
        break;
    case ARM_DSU120AE_PMU_SELR:
        s->selector = value & 31;
        break;
    case ARM_DSU120AE_PMU_XEVTYPER:
        if (s->selector < 6) {
            s->event[s->selector] = value & EVENT_MASK;
        }
        break;
    case ARM_DSU120AE_PMU_XEVCNTR:
        if (s->selector < 6) {
            s->counter[s->selector] = value;
        }
        break;
    case ARM_DSU120AE_PMU_MDCR:
        s->mdcr = value & 3;
        break;
    default:
        break;
    }
    pmu_schedule(s);
}

static bool mmio_sysreg(hwaddr offset, enum ARMDSU120AEPMUReg *reg)
{
    switch (offset) {
    case 0xc00:
        *reg = ARM_DSU120AE_PMU_CNTENSET;
        break;
    case 0xc20:
        *reg = ARM_DSU120AE_PMU_CNTENCLR;
        break;
    case 0xc40:
        *reg = ARM_DSU120AE_PMU_INTENSET;
        break;
    case 0xc60:
        *reg = ARM_DSU120AE_PMU_INTENCLR;
        break;
    case 0xc80:
        *reg = ARM_DSU120AE_PMU_OVSCLR;
        break;
    case 0xcc0:
        *reg = ARM_DSU120AE_PMU_OVSSET;
        break;
    default:
        return false;
    }
    return true;
}

static uint32_t mmio_read(ARMDSU120AEPMUState *s, hwaddr offset)
{
    enum ARMDSU120AEPMUReg reg;

    if (offset < 0x30) {
        return s->counter[offset / 8] >> ((offset & 4) * 8);
    }
    if (offset >= 0x400 && offset < 0x418) {
        return s->event[(offset - 0x400) / 4];
    }
    if (offset >= 0x600 && offset < 0x630) {
        return s->snapshot[(offset - 0x600) / 8] >> ((offset & 4) * 8);
    }
    if (mmio_sysreg(offset, &reg)) {
        return arm_dsu120ae_pmu_read(s, reg);
    }
    switch (offset) {
    case 0x638: return s->no_capture;
    case 0x640: return s->snapshot_overflow;
    case 0xe00: return 0x00603f05;
    case 0xe04: return s->control;
    case 0xe08: return 0x4ec0143b;
    case 0xe20: return BIT(CYCLES);
    case 0xe38: return s->snapshot_reset;
    case 0xfa8: return s->affinity;
    case 0xfac: return s->affinity >> 32;
    case 0xfb8: return 0xf0; /* Secure debug enabled; no NS invasive debug. */
    case 0xfbc: return 0x47702a16;
    case 0xfcc: return 0x16;
    case 0xfd0: return 4;
    case 0xfe0: return 0xec;
    case 0xfe4: return 0xb4;
    case 0xfe8: return 0x1b;
    case 0xff0: return 0x0d;
    case 0xff4: return 0x90;
    case 0xff8: return 0x05;
    case 0xffc: return 0xb1;
    default: return 0;
    }
}

static void mmio_write(ARMDSU120AEPMUState *s, hwaddr offset, uint32_t value)
{
    enum ARMDSU120AEPMUReg reg;
    unsigned i;

    if (offset < 0x30) {
        i = offset / 8;
        s->counter[i] = deposit64(s->counter[i], (offset & 4) * 8, 32, value);
        return;
    }
    if (offset >= 0x400 && offset < 0x418) {
        s->event[(offset - 0x400) / 4] = value & EVENT_MASK;
        return;
    }
    if (mmio_sysreg(offset, &reg)) {
        arm_dsu120ae_pmu_write(s, reg, value);
        return;
    }
    switch (offset) {
    case 0xe04:
        /* External PMCR.P exists; the internal register marks it RES0. */
        if (value & BIT(1)) {
            memset(s->counter, 0, sizeof(s->counter));
        }
        s->control = value & (PMCR_E | PMCR_FZO);
        break;
    case 0xe30:
        if (value & 1) {
            memcpy(s->snapshot, s->counter, sizeof(s->snapshot));
            s->snapshot_overflow = s->overflow;
            s->no_capture = false;
            for (i = 0; i < 6; i++) {
                if (s->snapshot_reset & BIT(i)) {
                    s->counter[i] = 0;
                }
            }
            s->overflow &= ~s->snapshot_reset;
        }
        break;
    case 0xe38:
        s->snapshot_reset = value & COUNTER_MASK;
        break;
    }
}

static bool access_allowed(ARMDSU120AEPMUState *s, hwaddr offset,
                           MemTxAttrs attrs)
{
    /* The board supplies a powered, unlocked debug interface. */
    return offset == 0xe08 || offset >= 0xfa8 || attrs.unspecified ||
           attrs.secure || !(s->mdcr & BIT(1));
}

static MemTxResult pmu_read_attrs(void *opaque, hwaddr offset, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    ARMDSU120AEPMUState *s = opaque;

    if (!access_allowed(s, offset, attrs)) {
        *value = 0;
        return MEMTX_ERROR;
    }
    pmu_update(s);
    *value = mmio_read(s, offset);
    pmu_schedule(s);
    return MEMTX_OK;
}

static MemTxResult pmu_write_attrs(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    ARMDSU120AEPMUState *s = opaque;

    if (!access_allowed(s, offset, attrs)) {
        return MEMTX_ERROR;
    }
    pmu_update(s);
    mmio_write(s, offset, value);
    pmu_schedule(s);
    return MEMTX_OK;
}

static const MemoryRegionOps pmu_ops = {
    .read_with_attrs = pmu_read_attrs,
    .write_with_attrs = pmu_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void pmu_reset(DeviceState *dev)
{
    ARMDSU120AEPMUState *s = ARM_DSU120AE_PMU(dev);

    memset(s->counter, 0, sizeof(s->counter));
    memset(s->snapshot, 0, sizeof(s->snapshot));
    memset(s->event, 0, sizeof(s->event));
    s->control = s->enabled = s->overflow = s->inten = 0;
    s->selector = s->mdcr = s->snapshot_overflow = s->snapshot_reset = 0;
    s->no_capture = true;
    s->last_update = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    pmu_schedule(s);
}

static int pmu_pre_save(void *opaque)
{
    pmu_tick(opaque);
    return 0;
}

static int pmu_post_load(void *opaque, int version_id)
{
    ARMDSU120AEPMUState *s = opaque;
    unsigned i;

    if ((s->control & ~(PMCR_E | PMCR_FZO)) ||
        ((s->enabled | s->overflow | s->inten | s->snapshot_overflow |
          s->snapshot_reset) & ~COUNTER_MASK) || s->selector > 31 ||
        s->mdcr > 3 || s->last_update < 0) {
        return -EINVAL;
    }
    for (i = 0; i < 6; i++) {
        if (s->event[i] & ~EVENT_MASK) {
            return -EINVAL;
        }
    }
    pmu_schedule(s);
    return 0;
}

static const VMStateDescription vmstate_pmu = {
    .name = TYPE_ARM_DSU120AE_PMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = pmu_pre_save,
    .post_load = pmu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_EQUAL(affinity, ARMDSU120AEPMUState),
        VMSTATE_UINT64_ARRAY(counter, ARMDSU120AEPMUState, 6),
        VMSTATE_UINT64_ARRAY(snapshot, ARMDSU120AEPMUState, 6),
        VMSTATE_UINT32_ARRAY(event, ARMDSU120AEPMUState, 6),
        VMSTATE_UINT32(control, ARMDSU120AEPMUState),
        VMSTATE_UINT32(enabled, ARMDSU120AEPMUState),
        VMSTATE_UINT32(overflow, ARMDSU120AEPMUState),
        VMSTATE_UINT32(inten, ARMDSU120AEPMUState),
        VMSTATE_UINT32(selector, ARMDSU120AEPMUState),
        VMSTATE_UINT32(mdcr, ARMDSU120AEPMUState),
        VMSTATE_UINT32(snapshot_overflow, ARMDSU120AEPMUState),
        VMSTATE_UINT32(snapshot_reset, ARMDSU120AEPMUState),
        VMSTATE_BOOL(no_capture, ARMDSU120AEPMUState),
        VMSTATE_INT64(last_update, ARMDSU120AEPMUState),
        VMSTATE_TIMER_PTR(timer, ARMDSU120AEPMUState),
        VMSTATE_END_OF_LIST()
    },
};

static void pmu_init(Object *obj)
{
    ARMDSU120AEPMUState *s = ARM_DSU120AE_PMU(obj);

    memory_region_init_io(&s->mmio, obj, &pmu_ops, s,
                          TYPE_ARM_DSU120AE_PMU, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pmu_tick, s);
}

static void pmu_finalize(Object *obj)
{
    timer_free(ARM_DSU120AE_PMU(obj)->timer);
}

static const Property pmu_properties[] = {
    DEFINE_PROP_UINT64("affinity", ARMDSU120AEPMUState, affinity, 0),
};

static void pmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_pmu;
    device_class_set_props(dc, pmu_properties);
    device_class_set_legacy_reset(dc, pmu_reset);
}

static const TypeInfo pmu_type = {
    .name = TYPE_ARM_DSU120AE_PMU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMDSU120AEPMUState),
    .instance_init = pmu_init,
    .instance_finalize = pmu_finalize,
    .class_init = pmu_class_init,
};

static void pmu_register_types(void)
{
    type_register_static(&pmu_type);
}
type_init(pmu_register_types)
