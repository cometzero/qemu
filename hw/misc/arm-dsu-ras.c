/*
 * Arm RAS record storage shared by the CPU and DSU register views.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/arm-dsu-ras.h"
#include "hw/misc/arm-ras-poison.h"
#include "qemu/module.h"
#include "system/reset.h"
#include "qemu/bitops.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"

bool arm_ras_record_generate(ARMRASErrorRecord *r)
{
    bool uc = r->pfgctl & BIT(1);
    bool de = r->pfgctl & BIT(5);
    bool ce = extract64(r->pfgctl, 6, 2) == 1;
    bool valid = r->status & BIT(30);
    unsigned old_priority = !valid ? 0 : (r->status & BIT(29)) ? 3 :
                            (r->status & BIT(23)) ? 2 : 1;
    unsigned priority = uc ? 3 : de ? 2 : ce ? 1 : 0;

    if (!(r->ctlr & 1) || !priority) {
        return false;
    }
    if (!valid) {
        r->status = 0;
    }

    if (ce) {
        /* The pseudo corrected error is an L1 data RAM single-bit error. */
        bool repeat = !valid ||
                      ((r->status & BIT(26)) &&
                       (r->misc[0] & 0x3ff0000ffffffffULL) ==
                       0x200000000000001ULL);
        unsigned shift = repeat ? 32 : 40;
        unsigned count = (extract64(r->misc[0], shift, 7) + 1) & 127;

        r->misc[0] = deposit64(r->misc[0], shift, 7, count);
        if (!count) {
            r->misc[0] |= BIT_ULL(shift + 7);
            r->status |= BIT(27);
        }
        r->status |= 2U << 24;
    }
    if (priority > old_priority) {
        /* Keep accumulated flags; replace the highest-priority syndrome. */
        r->status &= ~(BIT_ULL(31) | BIT_ULL(26) | 0x1f1fULL);
        r->status |= 0x12;
        if (priority == 1) {
            r->status |= BIT(26);
            r->misc[0] = (r->misc[0] & 0xffff00000000ULL) |
                         0x200000000000001ULL;
        }
    }
    if (valid && priority > 1) {
        r->status |= BIT(27);
    }
    r->status |= BIT(30) | (uc ? BIT(29) : 0) | (de ? BIT(23) : 0);
    return uc;
}

const VMStateDescription vmstate_arm_ras_record = {
    .name = "arm-ras-record",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(ctlr, ARMRASErrorRecord),
        VMSTATE_UINT64(status, ARMRASErrorRecord),
        VMSTATE_UINT64(addr, ARMRASErrorRecord),
        VMSTATE_UINT64_ARRAY(misc, ARMRASErrorRecord, 4),
        VMSTATE_UINT64(pfgctl, ARMRASErrorRecord),
        VMSTATE_UINT64(pfgcdn, ARMRASErrorRecord),
        VMSTATE_END_OF_LIST()
    },
};

uint64_t arm_ras_record_read(ARMRASErrorRecord *r, bool dsu,
                             enum ARMRASErrorRegister reg)
{
    switch (reg) {
    case ARM_RAS_FR:
        return dsu ? 0x90a9a6 : 0x10a9a2;
    case ARM_RAS_CTLR:
        return r->ctlr;
    case ARM_RAS_STATUS:
        return r->status;
    case ARM_RAS_ADDR:
        return r->addr;
    case ARM_RAS_PFGF:
        return dsu ? 0x60001563 : 0x40000062;
    case ARM_RAS_PFGCTL:
        return r->pfgctl;
    case ARM_RAS_PFGCDN:
        return r->pfgcdn;
    case ARM_RAS_MISC0:
        return r->misc[0];
    case ARM_RAS_MISC1:
        return r->misc[1];
    case ARM_RAS_MISC2:
        return r->misc[2];
    case ARM_RAS_MISC3:
        return r->misc[3];
    default:
        g_assert_not_reached();
    }
}

void arm_ras_record_write(ARMRASErrorRecord *r, bool dsu,
                          enum ARMRASErrorRegister reg, uint64_t value)
{
    uint64_t mask;

    switch (reg) {
    case ARM_RAS_CTLR:
        /* A720AE TRM B.6.2; the DSU ED field is RES1. */
        r->ctlr = (value & (dsu ? 0x20000210cULL : 0x20000010dULL)) | dsu;
        break;
    case ARM_RAS_STATUS:
        /* RAS v1.1: a partial clear must not lose a newly recorded error. */
        mask = r->status & (dsu ? 0x6bc80000 : 0x6b800000);
        if ((value & mask) != mask) {
            break;
        }
        r->status &= ~(value & 0xfff80000);
        mask = dsu ? 0xffff : 0x1f1f;
        r->status = (r->status & ~mask) | (value & mask);
        break;
    case ARM_RAS_ADDR:
        if (!(r->status & (1ULL << 31))) {
            r->addr = value & 0x8000ffffffffffffULL;
        }
        break;
    case ARM_RAS_MISC0:
        /* Corrected-error counters remain writable when syndrome is valid. */
        mask = (r->status & (1ULL << 26)) ? 0xffff00000000ULL :
                            dsu ? 0xfffff0ffffcfULL : 0x3ffffffffffffffULL;
        r->misc[0] = (r->misc[0] & ~mask) | (value & mask);
        break;
    case ARM_RAS_PFGCTL:
        /* Generation is connected separately from register-bank storage. */
        r->pfgctl = dsu ? value & 0xc00015e3 :
                         (value & 0xc00000e2) | 0x1000;
        break;
    case ARM_RAS_PFGCDN:
        r->pfgcdn = (uint32_t)value;
        break;
    default:
        /* Feature registers are RO; core MISC1..3 are RES0. */
        break;
    }
}

void arm_dsu_ras_update_irq(ARMDSURASState *s)
{
    ARMRASErrorRecord *r = &s->record;
    bool valid = (r->status & BIT(30)) &&
                 (!s->dsu120ae || (r->ctlr & 1));
    bool critical = (r->status & BIT(19)) && (r->ctlr & BIT(13));

    /* Follow the CFI/FI field definitions in TRM Table B-70. */
    qemu_set_irq(s->fhi, valid &&
                 ((r->ctlr & BIT(3)) ||
                  ((r->ctlr & BIT(8)) &&
                   (r->misc[0] & (BIT_ULL(39) | BIT_ULL(47))))));
    /* CI=0 treats a critical error as UC; CI=1 uses the dedicated output. */
    qemu_set_irq(s->eri, valid && !critical && (r->ctlr & BIT(2)) &&
                 (r->status & BIT(29)));
    qemu_set_irq(s->crit, valid && critical);
}

static void arm_dsu_ras_schedule(ARMDSURASState *s)
{
    if (s->record.pfgctl & BIT(31)) {
        /* Functional 1GHz clock; cache and LTDB timing are not modeled. */
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  MAX(s->record.pfgcdn, 1));
    } else {
        timer_del(s->timer);
    }
}

static void arm_dsu_ras_expired(void *opaque)
{
    ARMDSURASState *s = opaque;
    ARMRASErrorRecord *r = &s->record;
    bool uc = r->pfgctl & BIT(1);
    bool de = r->pfgctl & BIT(5);
    bool ce = extract64(r->pfgctl, 6, 2) == 1;
    bool ci = uc && (r->pfgctl & BIT(8));
    bool valid = r->status & BIT(30);
    unsigned old = !valid ? 0 : (r->status & BIT(29)) ? 3 :
                   (r->status & BIT(23)) ? 2 : 1;
    unsigned priority = uc ? 3 : de ? 2 : ce ? 1 : 0;
    uint64_t syndrome = s->dsu120ae ? r->status & 0xffff : ci ? 0x207 : 2;

    if ((r->ctlr & 1) && priority) {
        if (!valid) {
            /* DSU-120AE PFGF.SYN preserves the software-seeded syndrome. */
            r->status = s->dsu120ae ? syndrome : 0;
        }
        if (ce) {
            bool repeat = !valid ||
                ((r->status & BIT(26)) &&
                 (r->status & 0xffff) == syndrome &&
                 (s->dsu120ae || !(r->misc[0] & 0xf0ffffc0ULL)));
            unsigned shift = repeat ? 32 : 40;
            unsigned count = (extract64(r->misc[0], shift, 7) + 1) & 127;

            r->misc[0] = deposit64(r->misc[0], shift, 7, count);
            if (!count) {
                r->misc[0] |= BIT_ULL(shift + 7);
                r->status |= BIT(27);
            }
            r->status |= 2U << 24;
        }
        if (priority > old) {
            r->status &= ~(BIT_ULL(26) | 0xffffULL);
            r->status |= syndrome;
            if (r->pfgctl & BIT(12)) {
                r->status |= BIT(26);
                if (!s->dsu120ae) {
                    r->misc[0] = (r->misc[0] & 0xffff00000000ULL) | 4;
                }
            }
        }
        r->status |= BIT(30) | (uc ? BIT(29) : 0) | (de ? BIT(23) : 0);
        if ((valid && priority > 1) || (r->pfgctl & 1)) {
            r->status |= BIT(27);
        }
        if ((uc || de) && (r->pfgctl & BIT(10))) {
            r->status |= BIT(22);
        }
        if (ci) {
            r->status |= BIT(19);
        }
        arm_dsu_ras_update_irq(s);
    }
    if (r->pfgctl & BIT(30)) {
        arm_dsu_ras_schedule(s);
    }
}

uint64_t arm_dsu_ras_read(ARMDSURASState *s, enum ARMRASErrorRegister reg)
{
    if (s->dsu120ae && reg == ARM_RAS_ADDR) {
        return 0;
    }
    return arm_ras_record_read(&s->record, true, reg);
}

void arm_dsu_ras_write(ARMDSURASState *s, enum ARMRASErrorRegister reg,
                       uint64_t value)
{
    if (s->dsu120ae && reg == ARM_RAS_CTLR) {
        /* DSU-120AE ERR0CTLR: ED is RW and bits [63:14] are RES0. */
        s->record.ctlr = value & 0x210d;
    } else if (!(s->dsu120ae && reg == ARM_RAS_ADDR)) {
        arm_ras_record_write(&s->record, true, reg, value);
    }
    if (reg == ARM_RAS_PFGCTL) {
        arm_dsu_ras_schedule(s);
    }
    arm_dsu_ras_update_irq(s);
}

bool arm_ras_mmio_register(hwaddr offset, enum ARMRASErrorRegister *reg)
{
    switch (offset & ~7ULL) {
    case 0x000:
        *reg = ARM_RAS_FR;
        break;
    case 0x008:
        *reg = ARM_RAS_CTLR;
        break;
    case 0x010:
        *reg = ARM_RAS_STATUS;
        break;
    case 0x018:
        *reg = ARM_RAS_ADDR;
        break;
    case 0x020:
        *reg = ARM_RAS_MISC0;
        break;
    case 0x028:
        *reg = ARM_RAS_MISC1;
        break;
    case 0x030:
        *reg = ARM_RAS_MISC2;
        break;
    case 0x038:
        *reg = ARM_RAS_MISC3;
        break;
    case 0x800:
        *reg = ARM_RAS_PFGF;
        break;
    case 0x808:
        *reg = ARM_RAS_PFGCTL;
        break;
    case 0x810:
        *reg = ARM_RAS_PFGCDN;
        break;
    default:
        return false;
    }
    return true;
}

uint64_t arm_ras_mmio_id(hwaddr offset, uint32_t iidr, uint64_t affinity)
{
    switch (offset) {
    case 0xe10: return iidr;
    case 0xfa8: return affinity;
    case 0xfac: return affinity >> 32;
    case 0xfbc: return 0x47710a00;
    case 0xfc8: return 1;
    case 0xfd0: return 4;
    case 0xfe0: return extract32(iidr, 20, 8);
    case 0xfe4: return 0xb0 | extract32(iidr, 28, 4);
    case 0xfe8: return 0xb | (extract32(iidr, 16, 4) << 4);
    case 0xfec: return extract32(iidr, 12, 4) << 4;
    case 0xff0: return 0xd;
    case 0xff4: return 0x90;
    case 0xff8: return 5;
    case 0xffc: return 0xb1;
    default: return 0;
    }
}

static uint64_t arm_dsu_ras_mmio_read(void *opaque, hwaddr offset,
                                     unsigned size)
{
    ARMDSURASState *s = opaque;
    enum ARMRASErrorRegister reg;
    uint64_t value;

    if (arm_ras_mmio_register(offset, &reg)) {
        value = arm_dsu_ras_read(s, reg);
        return value >> ((offset & 4) * 8);
    }
    if (offset == 0xe00) {
        return !!(s->record.status & BIT(30));
    }
    return arm_ras_mmio_id(offset, 0x4ec0143b, s->affinity);
}

static void arm_dsu_ras_mmio_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    ARMDSURASState *s = opaque;
    enum ARMRASErrorRegister reg;

    if (!arm_ras_mmio_register(offset, &reg)) {
        return;
    }
    if (size == 4) {
        unsigned shift = (offset & 4) * 8;
        uint64_t old = arm_dsu_ras_read(s, reg);

        /* STATUS has W1C flags: an untouched half must not clear them. */
        if (reg == ARM_RAS_STATUS) {
            old &= ~0xfff80000ULL;
        }
        value = deposit64(old, shift, 32, value);
    }
    arm_dsu_ras_write(s, reg, value);
}

static MemTxResult arm_dsu_ras_read_attrs(void *opaque, hwaddr offset,
                                         uint64_t *value, unsigned size,
                                         MemTxAttrs attrs)
{
    /* DSU-120AE TRM Table 12-4: cluster RAS is Secure-only. */
    *value = (attrs.secure || attrs.unspecified) ?
             arm_dsu_ras_mmio_read(opaque, offset, size) : 0;
    return MEMTX_OK;
}

static MemTxResult arm_dsu_ras_write_attrs(void *opaque, hwaddr offset,
                                          uint64_t value, unsigned size,
                                          MemTxAttrs attrs)
{
    if (attrs.secure || attrs.unspecified) {
        arm_dsu_ras_mmio_write(opaque, offset, value, size);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps arm_dsu_ras_ops = {
    .read_with_attrs = arm_dsu_ras_read_attrs,
    .write_with_attrs = arm_dsu_ras_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void arm_dsu_ras_reset_hold(Object *obj, ResetType type)
{
    ARMDSURASState *s = ARM_DSU_RAS(obj);

    arm_ras_poison_reset(s);
    memset(&s->record, 0, sizeof(s->record));
    s->record.ctlr = 1;
    s->record.pfgctl = 0;
    timer_del(s->timer);
    arm_dsu_ras_update_irq(s);
}

static int arm_dsu_ras_post_load(void *opaque, int version_id)
{
    arm_dsu_ras_update_irq(opaque);
    return 0;
}

const VMStateDescription vmstate_arm_dsu_ras = {
    .name = "arm-dsu-ras",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = arm_dsu_ras_post_load,
    .subsections = (const VMStateDescription * const []) {
        &vmstate_arm_ras_poison,
        NULL
    },
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(record, ARMDSURASState, 0,
                       vmstate_arm_ras_record, ARMRASErrorRecord),
        VMSTATE_TIMER_PTR(timer, ARMDSURASState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property arm_dsu_ras_properties[] = {
    DEFINE_PROP_UINT64("affinity", ARMDSURASState, affinity, 0),
};

static void arm_dsu_ras_init(Object *obj)
{
    ARMDSURASState *s = ARM_DSU_RAS(obj);

    memory_region_init_io(&s->mmio, obj, &arm_dsu_ras_ops, s,
                          "arm-dsu-ras", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    qdev_init_gpio_out_named(DEVICE(obj), &s->fhi, "ras-fhi", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->eri, "ras-eri", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->crit, "ras-crit", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, arm_dsu_ras_expired, s);
    arm_ras_poison_init(s);
}

static void arm_dsu_ras_finalize(Object *obj)
{
    arm_ras_poison_reset(ARM_DSU_RAS(obj));
    timer_free(ARM_DSU_RAS(obj)->timer);
}

static void arm_dsu_ras_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_arm_dsu_ras;
    device_class_set_props(dc, arm_dsu_ras_properties);
    rc->phases.hold = arm_dsu_ras_reset_hold;
}

static const TypeInfo arm_dsu_ras_type = {
    .name = TYPE_ARM_DSU_RAS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMDSURASState),
    .instance_init = arm_dsu_ras_init,
    .instance_finalize = arm_dsu_ras_finalize,
    .class_init = arm_dsu_ras_class_init,
};

static void arm_dsu_ras_register_types(void)
{
    type_register_static(&arm_dsu_ras_type);
}
type_init(arm_dsu_ras_register_types)
