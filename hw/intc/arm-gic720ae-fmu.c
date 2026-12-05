/*
 * GIC-720AE and MHU-320AE software-visible Fault Management Unit.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Arm TRMs 102666/0201 and 107612/0001, FMU registers and mechanism IDs.
 * Software injection models error reporting, not the physical protection
 * mechanism. Protection-specific diagnostic pages, power transitions and
 * timeout clocks are not modeled.
 * ponytail: commands complete synchronously; add AXI5-Stream timing only when
 * modeling interconnect stalls and timeout fault sources.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/intc/arm-gic720ae-fmu.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define FMU_TYPES 6
#define FMU_RECORDS 12
#define FMU_MAX_GCI 64
#define FMU_BLOCKS (FMU_MAX_GCI + 5)
#define FMU_PROTECTIONS 80

#define ST_V BIT_ULL(30)
#define ST_UE BIT_ULL(29)
#define ST_OF BIT_ULL(27)
#define ST_W BIT_ULL(45)
#define ST_INJ BIT_ULL(44)
#define ST_OFB BIT_ULL(46)
#define ST_OFX BIT_ULL(47)
#define FAULT_ACTIVE 1
#define FAULT_REPEAT 2
#define FAULT_INJECTED 4
#define FAULT_CRITICAL 8

typedef struct FMUBlock {
    uint8_t enabled[FMU_PROTECTIONS];
    uint8_t critical[FMU_PROTECTIONS];
    uint8_t fault[FMU_PROTECTIONS];
    bool wire;
} FMUBlock;

OBJECT_DECLARE_SIMPLE_TYPE(ARMGIC720AEFMUState, ARM_GIC720AE_FMU)

struct ARMGIC720AEFMUState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq cri;
    qemu_irq eri;
    uint32_t present_mask;
    uint32_t mhu_profile;
    uint32_t gci_count;
    uint32_t ctlr[FMU_RECORDS];
    uint64_t status[FMU_RECORDS];
    FMUBlock block[FMU_BLOCKS];
    uint32_t command_status;
    uint32_t timeout;
    uint32_t fctlr;
    uint32_t wdata;
    bool unlocked;
};

static unsigned fmu_count(ARMGIC720AEFMUState *s, unsigned type)
{
    return (s->present_mask & (1U << type)) ?
           (type == 3 ? s->gci_count : 1) : 0;
}

static FMUBlock *fmu_block(ARMGIC720AEFMUState *s, unsigned type, unsigned id)
{
    return &s->block[type == 3 ? 5 + id : (type < 3 ? type : type - 1)];
}

static unsigned fmu_max_protid(ARMGIC720AEFMUState *s, unsigned type)
{
    static const uint8_t maximum[] = { 76, 10, 12, 37, 24, 14 };

    static const uint8_t mhu_maximum[] = { 21, 30, 14 };

    return s->mhu_profile ? mhu_maximum[type] : maximum[type];
}

static void fmu_update_irq(ARMGIC720AEFMUState *s)
{
    bool cri = false, eri = false;

    for (unsigned n = 0; n < FMU_RECORDS; n++) {
        if ((s->status[n] & ST_V) && (s->ctlr[n] & 1)) {
            if (n & 1) {
                eri |= (s->ctlr[n] & 4) != 0;
            } else {
                cri |= (s->ctlr[n] & (1U << 13)) != 0;
            }
        }
    }
    qemu_set_irq(s->cri, cri);
    qemu_set_irq(s->eri, eri);
}

static void fmu_update_wire(ARMGIC720AEFMUState *s, unsigned type)
{
    s->status[2 * type] &= ~ST_W;
    s->status[2 * type + 1] &= ~ST_W;
    for (unsigned id = 0; id < fmu_count(s, type); id++) {
        FMUBlock *b = fmu_block(s, type, id);

        if (!b->wire) {
            continue;
        }
        for (unsigned p = 1; p <= fmu_max_protid(s, type); p++) {
            unsigned n = 2 * type + !(b->fault[p] & FAULT_CRITICAL);

            if ((b->fault[p] & FAULT_ACTIVE) && (s->ctlr[n] & 2)) {
                s->status[n] |= ST_W;
            }
        }
    }
}

/* Keep the first report until software acknowledges it. */
static void fmu_report(ARMGIC720AEFMUState *s, unsigned type, unsigned id,
                       unsigned prot)
{
    FMUBlock *b = fmu_block(s, type, id);
    unsigned n = 2 * type + !(b->fault[prot] & FAULT_CRITICAL);
    uint64_t *status = &s->status[n];

    if (!(s->ctlr[n] & 1)) {
        return;
    }
    if (*status & ST_V) {
        if (extract64(*status, 32, 12) != id) {
            *status |= ST_OFX;
        } else if (extract64(*status, 8, 8) != prot) {
            *status |= ST_OFB;
        } else if (b->fault[prot] & FAULT_REPEAT) {
            *status |= ST_OF;
        }
        if (b->wire && (s->ctlr[n] & 2)) {
            *status |= ST_W;
        }
        return;
    }
    *status = (*status & ST_OFX) | ST_V | ST_UE | (3U << 20) |
              ((n & 1) ? 0 : (1U << 19)) | ((uint64_t)id << 32) |
              (prot << 8) | 1;
    if (b->wire && (s->ctlr[n] & 2)) {
        *status |= ST_W;
    }
    if (b->fault[prot] & FAULT_INJECTED) {
        *status |= ST_INJ;
    }
    if (b->fault[prot] & FAULT_REPEAT) {
        *status |= ST_OF;
    }
}

static void fmu_resend(ARMGIC720AEFMUState *s, unsigned type, unsigned id)
{
    FMUBlock *b = fmu_block(s, type, id);

    for (unsigned p = 1; p <= fmu_max_protid(s, type); p++) {
        if (b->fault[p] & FAULT_ACTIVE) {
            fmu_report(s, type, id, p);
        }
    }
}

static void fmu_error(ARMGIC720AEFMUState *s, unsigned type, unsigned id,
                      unsigned prot, bool injected)
{
    FMUBlock *b = fmu_block(s, type, id);

    if (!b->enabled[prot]) {
        return;
    }
    if (b->fault[prot] & FAULT_ACTIVE) {
        b->fault[prot] |= FAULT_REPEAT;
    } else {
        b->fault[prot] = FAULT_ACTIVE |
                         (injected ? FAULT_INJECTED : 0) |
                         (b->critical[prot] ? FAULT_CRITICAL : 0);
    }
    fmu_report(s, type, id, prot);
    fmu_update_irq(s);
}

static void fmu_clear(ARMGIC720AEFMUState *s, unsigned n, uint32_t value)
{
    uint64_t old = s->status[n];
    uint64_t required = old & (ST_V | ST_UE | ST_OF);
    unsigned id = extract64(old, 32, 12);
    unsigned prot = extract64(old, 8, 8);

    if (!(old & ST_V) || (value & required) != required || !prot ||
        (!(old & ST_W) && (s->ctlr[n] & 2))) {
        return;
    }
    fmu_block(s, n / 2, id)->fault[prot] = 0;
    s->status[n] = (old & ST_OFX) | 1;
    /* Same-block queued errors resend on clear; other blocks need ERRUPDATE. */
    fmu_resend(s, n / 2, id);
}

static uint64_t fmu_read(ARMGIC720AEFMUState *s, hwaddr offset)
{
    unsigned n = offset / 64;

    if (n < FMU_RECORDS) {
        if (!fmu_count(s, n / 2)) {
            return 0;
        }
        switch (offset % 64) {
        case 0:
            return (n & 1) ? 0x22 : 0x800002;
        case 4:
            return fmu_count(s, n / 2) - 1;
        case 8:
            return s->ctlr[n];
        case 0x10:
            return (uint32_t)s->status[n];
        case 0x14:
            return s->status[n] >> 32;
        default:
            return 0;
        }
    }
    switch (offset) {
    case 0xe00: {
        uint32_t value = 0;

        for (unsigned i = 0; i < FMU_RECORDS; i++) {
            value |= !!(s->status[i] & ST_V) << i;
        }
        return value;
    }
    case 0xe10:
        return s->mhu_profile ? ((0x49b + s->mhu_profile) << 20) | 0x43b :
                                0x49a0043b;
    case 0xf10:
        return s->wdata;
    case 0xf1c:
        return s->command_status;
    case 0xf20:
        return s->unlocked ? 0xbe : 0;
    case 0xf24:
        return s->timeout;
    case 0xf2c:
        return s->fctlr;
    case 0xfc8:
        return s->mhu_profile ? 6 : 12;
    case 0xfd0:
        return 4;
    case 0xfe0:
        return s->mhu_profile ? 0x9b + s->mhu_profile : 0x9a;
    case 0xfe4:
        return 0xb4;
    case 0xfe8:
        return 0xb;
    case 0xff0:
        return 0xd;
    case 0xff4:
        return 0xf0;
    case 0xff8:
        return 5;
    case 0xffc:
        return 0xb1;
    default:
        return 0;
    }
}

static void fmu_command(ARMGIC720AEFMUState *s, hwaddr offset, uint32_t value)
{
    unsigned type = extract32(value, 28, 3);
    unsigned id = extract32(value, 16, 12);
    unsigned prot = extract32(value, 8, 8);
    FMUBlock *b;

    s->command_status = value & 0x7fffff00;
    if (type >= FMU_TYPES || !fmu_count(s, type) ||
        id >= fmu_count(s, type)) {
        s->command_status |= 8;
        fmu_error(s, s->mhu_profile ? 2 : 5, 0, 11, false);
        return;
    }
    if (offset == 0xf28) {
        if (value & 4) {
            s->status[2 * type] &= ~ST_OFX;
        }
        if (value & 2) {
            s->status[2 * type + 1] &= ~ST_OFX;
        }
        for (; id < fmu_count(s, type); id++) {
            fmu_resend(s, type, id);
        }
        s->command_status = (type << 28) | ((id - 1) << 16);
        return;
    }
    if (!prot || (prot != 255 && prot > fmu_max_protid(s, type))) {
        s->command_status |= 16;
        if (!prot) {
            fmu_error(s, s->mhu_profile ? 2 : 5, 0, 11, false);
        }
        return;
    }
    b = fmu_block(s, type, id);
    if (prot == 255 && offset != 0xf14) {
        if (offset == 0xf00) {
            b->wire = value & 1;
        }
        fmu_resend(s, type, id);
        fmu_update_wire(s, type);
        return;
    }
    switch (offset) {
    case 0xf00:
        b->enabled[prot] = value & 1;
        break;
    case 0xf04:
        fmu_error(s, type, id, prot, true);
        break;
    case 0xf08:
        b->critical[prot] = value & 1;
        break;
    default:
        /* Do not invent protection-specific diagnostic register contents. */
        qemu_log_mask(LOG_UNIMP, TYPE_ARM_GIC720AE_FMU
                      ": diagnostic page access is not implemented\n");
        s->command_status |= 16;
        break;
    }
}

static MemTxResult fmu_read_attrs(void *opaque, hwaddr offset, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    ARMGIC720AEFMUState *s = opaque;

    if (!attrs.secure && !attrs.unspecified) {
        fmu_error(s, s->mhu_profile ? 2 : 5, 0, 9, false);
        *value = 0;
    } else {
        *value = fmu_read(s, offset & ~3ULL) >> ((offset & 3) * 8);
    }
    return MEMTX_OK;
}

static MemTxResult fmu_write_attrs(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    ARMGIC720AEFMUState *s = opaque;
    unsigned n = offset / 64;
    bool high = n < FMU_RECORDS &&
                (offset % 64 == 0xc || offset % 64 == 0x14);
    bool unlocked = s->unlocked;

    if (!attrs.secure && !attrs.unspecified) {
        fmu_error(s, s->mhu_profile ? 2 : 5, 0, 9, false);
        return MEMTX_OK;
    }
    /* The reserved cfg2 pages read zero; an unlocked write consumes the key. */
    if (offset >= 0x1000) {
        s->unlocked = false;
        return unlocked ? MEMTX_OK : MEMTX_ERROR;
    }
    if (offset == 0xf20) {
        s->unlocked = size == 4 && (value & 0xff) == 0xbe;
        if (size != 4) {
            fmu_error(s, s->mhu_profile ? 2 : 5, 0, 12, false);
        }
        return MEMTX_OK;
    }
    if (size != 4 || (offset & 3)) {
        fmu_error(s, s->mhu_profile ? 2 : 5, 0, 12, false);
        return MEMTX_OK;
    }
    if (!high) {
        s->unlocked = false;
    }
    /* Upper halves have no writable fields and never require/consume a key. */
    if (high) {
        return MEMTX_OK;
    }
    if (!unlocked) {
        fmu_error(s, s->mhu_profile ? 2 : 5, 0, 8, false);
        return MEMTX_OK;
    }
    if (n < FMU_RECORDS &&
        (offset % 64 == 8 || offset % 64 == 0x10)) {
        if (fmu_count(s, n / 2)) {
            if (offset % 64 == 8) {
                s->ctlr[n] = value & ((n & 1) ? 7 : 0x2003);
            } else {
                fmu_clear(s, n, value);
            }
            fmu_update_wire(s, n / 2);
        }
    } else {
        switch (offset) {
        case 0xf00:
        case 0xf04:
        case 0xf08:
        case 0xf0c:
        case 0xf14:
        case 0xf28:
            fmu_command(s, offset, value);
            break;
        case 0xf10:
            s->wdata = value;
            break;
        case 0xf24:
            s->timeout = value;
            break;
        case 0xf2c:
            s->fctlr = value & 5;
            break;
        default:
            fmu_error(s, s->mhu_profile ? 2 : 5, 0, 10, false);
            break;
        }
    }
    fmu_update_irq(s);
    return MEMTX_OK;
}

static void fmu_reset_hold(Object *obj, ResetType type)
{
    ARMGIC720AEFMUState *s = ARM_GIC720AE_FMU(obj);

    /* Functional GIC reset is independent of this device's reset. */
    memset(s->block, 0, sizeof(s->block));
    for (unsigned t = 0; t < FMU_TYPES; t++) {
        for (unsigned id = 0; id < fmu_count(s, t); id++) {
            FMUBlock *b = fmu_block(s, t, id);

            b->wire = true;
            memset(b->enabled, 1, sizeof(b->enabled));
            memset(b->critical, 1, sizeof(b->critical));
            if (s->mhu_profile) {
                if (t == 0) {
                    b->critical[17] = b->critical[18] = 0;
                } else if (t == 1) {
                    for (unsigned p = 17; p <= 26; p += 3) {
                        b->critical[p] = b->critical[p + 1] = 0;
                    }
                }
            } else if (t == 0) {
                for (unsigned p = 24; p <= 69; p += 3) {
                    b->critical[p] = 0;
                }
            } else if (t == 3) {
                b->critical[13] = 0;
            } else if (t == 4) {
                b->critical[12] = b->critical[15] = b->critical[18] = 0;
            }
        }
    }
    for (unsigned n = 0; n < FMU_RECORDS; n++) {
        s->ctlr[n] = fmu_count(s, n / 2) ? 3 : 0;
        s->status[n] = fmu_count(s, n / 2) ? 1 : 0;
    }
    s->command_status = 0;
    s->timeout = UINT32_MAX;
    s->fctlr = 0;
    s->wdata = 0;
    s->unlocked = false;
    fmu_update_irq(s);
}

static int fmu_post_load(void *opaque, int version_id)
{
    ARMGIC720AEFMUState *s = opaque;

    for (unsigned n = 0; n < FMU_RECORDS; n++) {
        if ((s->status[n] & ST_V) &&
            (extract64(s->status[n], 32, 12) >= fmu_count(s, n / 2) ||
             extract64(s->status[n], 8, 8) > fmu_max_protid(s, n / 2))) {
            return -EINVAL;
        }
    }
    fmu_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_fmu_block = {
    .name = TYPE_ARM_GIC720AE_FMU "/block",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(enabled, FMUBlock, FMU_PROTECTIONS),
        VMSTATE_UINT8_ARRAY(critical, FMUBlock, FMU_PROTECTIONS),
        VMSTATE_UINT8_ARRAY(fault, FMUBlock, FMU_PROTECTIONS),
        VMSTATE_BOOL(wire, FMUBlock),
        VMSTATE_END_OF_LIST()
    },
};

static bool fmu_mhu_needed(void *opaque)
{
    return ARM_GIC720AE_FMU(opaque)->mhu_profile != 0;
}

static const VMStateDescription vmstate_fmu_mhu = {
    .name = TYPE_ARM_GIC720AE_FMU "/mhu-profile",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = fmu_mhu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(mhu_profile, ARMGIC720AEFMUState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_fmu = {
    .name = TYPE_ARM_GIC720AE_FMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = fmu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(present_mask, ARMGIC720AEFMUState),
        VMSTATE_UINT32_EQUAL(gci_count, ARMGIC720AEFMUState),
        VMSTATE_UINT32_ARRAY(ctlr, ARMGIC720AEFMUState, FMU_RECORDS),
        VMSTATE_UINT64_ARRAY(status, ARMGIC720AEFMUState, FMU_RECORDS),
        VMSTATE_STRUCT_ARRAY(block, ARMGIC720AEFMUState, FMU_BLOCKS, 1,
                             vmstate_fmu_block, FMUBlock),
        VMSTATE_UINT32(command_status, ARMGIC720AEFMUState),
        VMSTATE_UINT32(timeout, ARMGIC720AEFMUState),
        VMSTATE_UINT32(fctlr, ARMGIC720AEFMUState),
        VMSTATE_UINT32(wdata, ARMGIC720AEFMUState),
        VMSTATE_BOOL(unlocked, ARMGIC720AEFMUState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_fmu_mhu,
        NULL
    },
};

static const MemoryRegionOps fmu_ops = {
    .read_with_attrs = fmu_read_attrs,
    .write_with_attrs = fmu_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void fmu_init(Object *obj)
{
    ARMGIC720AEFMUState *s = ARM_GIC720AE_FMU(obj);
    SysBusDevice *dev = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &fmu_ops, s,
                          TYPE_ARM_GIC720AE_FMU, 0x1000);
    sysbus_init_mmio(dev, &s->mmio);
    sysbus_init_irq(dev, &s->cri);
    sysbus_init_irq(dev, &s->eri);
}

static void fmu_realize(DeviceState *dev, Error **errp)
{
    ARMGIC720AEFMUState *s = ARM_GIC720AE_FMU(dev);

    if (s->mhu_profile) {
        if (s->mhu_profile > 2) {
            error_setg(errp, "MHU FMU profile must be 1 (sender) "
                       "or 2 (receiver)");
        }
        s->present_mask = 7;
        return;
    }
    if ((s->present_mask & ~0x3f) || !(s->present_mask & (1U << 5)) ||
        s->gci_count < 1 || s->gci_count > FMU_MAX_GCI) {
        error_setg(errp, "FMU requires present-mask within 0x3f including FMU "
                   "and gci-count in 1..%d", FMU_MAX_GCI);
    }
}

static const Property fmu_properties[] = {
    DEFINE_PROP_UINT32("mhu-profile", ARMGIC720AEFMUState, mhu_profile, 0),
    DEFINE_PROP_UINT32("present-mask", ARMGIC720AEFMUState, present_mask, 0x3f),
    DEFINE_PROP_UINT32("gci-count", ARMGIC720AEFMUState, gci_count, 1),
};

static void fmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = fmu_realize;
    dc->vmsd = &vmstate_fmu;
    dc->user_creatable = false;
    rc->phases.hold = fmu_reset_hold;
    device_class_set_props(dc, fmu_properties);
}

static const TypeInfo fmu_type = {
    .name = TYPE_ARM_GIC720AE_FMU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMGIC720AEFMUState),
    .instance_init = fmu_init,
    .class_init = fmu_class_init,
};

static void fmu_register_types(void)
{
    type_register_static(&fmu_type);
}
type_init(fmu_register_types)
