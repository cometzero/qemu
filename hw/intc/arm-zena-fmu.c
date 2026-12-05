/*
 * Zena CSS Safety Island System FMU, Cfg2 record and aggregation profile.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register contract: Zena CSS Developer Guide, section 9.5.1.
 * Record presence and type: FVP Cfg2 CTLR reset observation, checked against
 * the reference SCP config_fmu.c parent indices. FR follows the TRM; the
 * observed FVP reverses its FI/UE capability bits relative to actual CTLR.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/intc/arm-zena-fmu.h"
#include "migration/vmstate.h"

#define ST_V (1U << 30)
#define ST_UE (1U << 29)
#define ST_OF (1U << 27)
#define ST_CI (1U << 19)
#define CT_CI (1U << 13)
#define CT_ED 1
#define CT_NC 0x18

OBJECT_DECLARE_SIMPLE_TYPE(ARMZenaFMUState, ARM_ZENA_FMU)

struct ARMZenaFMUState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq[2];
    uint32_t number;
    bool critical[384];
    uint32_t critical_index;
    uint32_t noncritical_index;
    uint32_t ctl[384];
    uint32_t status[384];
    uint32_t impdef[384];
    uint32_t injected[384];
    bool level[384];
    bool unlocked;
    bool separate_ack;
    bool acknowledged[384];
};

static bool zena_fmu_present(ARMZenaFMUState *s, unsigned record)
{
    return record == 383 || record < (s->number ? 256 : 8);
}

static int zena_fmu_slot(ARMZenaFMUState *s, unsigned record)
{
    return zena_fmu_present(s, record) ? record : -1;
}

static void zena_fmu_update(ARMZenaFMUState *s)
{
    bool critical = false, noncritical = false;

    for (unsigned i = 0; i < 384; i++) {
        if (s->acknowledged[i] || !(s->status[i] & ST_V)) {
            continue;
        }
        if (s->status[i] & ST_CI) {
            critical |= (s->ctl[i] & CT_CI) != 0;
        } else if (s->status[i] & ST_UE) {
            noncritical |= (s->ctl[i] & CT_NC) == CT_NC;
        }
    }
    qemu_set_irq(s->irq[0], critical);
    qemu_set_irq(s->irq[1], noncritical);
}

static void zena_fmu_error(ARMZenaFMUState *s, unsigned slot, uint32_t syndrome)
{
    unsigned count = extract32(s->impdef[slot], 16, 8);
    unsigned threshold = extract32(s->impdef[slot], 24, 8);
    bool critical = s->critical[slot] ||
                    ((s->impdef[slot] & 1) && count >= threshold);

    /* Detection-enable bits correspond to syndrome bits shifted by four. */
    syndrome &= (s->impdef[slot] & 0x1f0) << 4;
    if (!syndrome || !(s->ctl[slot] & CT_ED)) {
        return;
    }
    if (!s->critical[slot] && count < 255) {
        s->impdef[slot] = deposit32(s->impdef[slot], 16, 8, count + 1);
    }
    if (s->acknowledged[slot]) {
        s->status[slot] = 0;
        s->acknowledged[slot] = false;
    }
    if (slot == 383 && (s->status[slot] & ST_V)) {
        s->status[slot] |= ST_OF;
    }
    if (!(s->status[slot] & ST_V)) {
        s->status[slot] = 0;
    }
    s->status[slot] |= ST_V | syndrome | 1 |
                       (critical ? ST_CI : ST_UE);
    zena_fmu_update(s);
}

static void zena_fmu_input(void *opaque, int slot, int level)
{
    ARMZenaFMUState *s = opaque;

    if (!zena_fmu_present(s, slot)) {
        return;
    }
    if (level && !s->level[slot]) {
        zena_fmu_error(s, slot, 1U << 12);
    }
    s->level[slot] = level;
}

/* Compatibility source pair, plus a named input for every record. */
static void zena_fmu_pair_input(void *opaque, int input, int level)
{
    ARMZenaFMUState *s = opaque;

    zena_fmu_input(s, input ? s->noncritical_index : s->critical_index, level);
}

static MemTxResult zena_fmu_read(void *opaque, hwaddr addr, uint64_t *value,
                                unsigned size, MemTxAttrs attrs)
{
    ARMZenaFMUState *s = opaque;
    int slot;

    *value = 0;
    if ((!attrs.secure && !attrs.unspecified) || size != 4 || (addr & 3)) {
        zena_fmu_error(s, 383, 1U << 8);
        return MEMTX_OK;
    }
    if (addr < 384 * 64) {
        slot = zena_fmu_slot(s, addr / 64);
        if (slot < 0) {
            return MEMTX_OK;
        }
        switch (addr % 64) {
        case 0:
            *value = 0x800002 | (s->critical[slot] ? 0 : 0x280);
            break;
        case 8:
            *value = s->ctl[slot];
            break;
        case 0x10:
            *value = s->status[slot];
            break;
        }
    } else if (addr >= 0x8000 && addr < 0x8c00 && !(addr & 7)) {
        slot = zena_fmu_slot(s, (addr - 0x8000) / 8);
        if (slot >= 0) {
            *value = s->impdef[slot];
        }
    } else if (addr == 0x8bfc) {
        *value = s->unlocked ? 0xbe : 0;
    } else if (addr >= 0xe000 && addr < 0xe030) {
        unsigned first = (addr - 0xe000) * 8;

        for (unsigned i = 0; i < 384; i++) {
            unsigned record = i;

            if (record >= first && record < first + 32 &&
                !s->acknowledged[i] && (s->status[i] & ST_V)) {
                *value |= 1U << (record - first);
            }
        }
    } else if (addr >= 0xffd0) {
        static const uint8_t id[] = {
            4, 0, 0, 0, 0xd0, 0xb3, 0xb, 0, 0xd, 0x90, 5, 0xb1,
        };

        *value = id[(addr - 0xffd0) / 4];
    }
    return MEMTX_OK;
}

static MemTxResult zena_fmu_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    ARMZenaFMUState *s = opaque;
    bool unlocked = s->unlocked;
    int slot;

    s->unlocked = false;
    if ((!attrs.secure && !attrs.unspecified) || size != 4 || (addr & 3)) {
        zena_fmu_error(s, 383, 1U << 8);
        return MEMTX_OK;
    }
    if (addr == 0x8bfc) {
        s->unlocked = value == 0xbe;
        if (!s->unlocked) {
            zena_fmu_error(s, 383, 1U << 9);
        }
        return MEMTX_OK;
    }
    if (!unlocked) {
        zena_fmu_error(s, 383, 1U << 9);
        return MEMTX_OK;
    }
    if (addr < 384 * 64) {
        slot = zena_fmu_slot(s, addr / 64);
        if (slot < 0) {
            return MEMTX_OK;
        }
        if (addr % 64 == 8) {
            s->ctl[slot] = value & (CT_CI | CT_ED |
                                   (s->critical[slot] ? 0 : CT_NC));
        } else if (addr % 64 == 0x10 && (s->status[slot] & ST_V)) {
            uint32_t old = s->status[slot];

            s->status[slot] &= ~(value & (ST_V | ST_UE | ST_OF | ST_CI));
            s->status[slot] = (s->status[slot] & ~0x1fffU) |
                             (value & (slot == 383 ? 0x7ff : 0x18ff));
            /* A live level remains pending without counting a new event. */
            if (slot < 383 && (s->level[slot] || s->injected[slot])) {
                s->status[slot] |= old;
            }
        }
    } else if (addr >= 0x8000 && addr < 0x8c00 && !(addr & 7)) {
        slot = zena_fmu_slot(s, (addr - 0x8000) / 8);
        if (slot < 0) {
            return MEMTX_OK;
        }
        s->impdef[slot] = value & (slot == 383 ? 0xffff0071 :
                                  s->critical[slot] ? 0x180 : 0xffff0181);
        if (slot < 383) {
            s->injected[slot] &= ~((value & 0xc) << 9);
            s->injected[slot] |= (value & 0x3000) >> 1;
            zena_fmu_error(s, slot, (value & 0x3000) >> 1);
            /*
             * Cfg2 v2.3 IC acknowledges the summary and output even when
             * the source is high. SCP still reads the complete STATUS here.
             */
            if (s->separate_ack && (s->status[slot] & ((value & 0xc) << 9)) &&
                !s->injected[slot]) {
                s->acknowledged[slot] = true;
            } else if ((value & 0xc) && !s->level[slot] &&
                       !s->injected[slot]) {
                /* SCP reads the last syndrome after acknowledging injection. */
                s->status[slot] &= 0x1fff;
            }
        } else {
            zena_fmu_error(s, slot, (value & 0xe00) >> 1);
        }
    }
    zena_fmu_update(s);
    return MEMTX_OK;
}

static void zena_fmu_reset_hold(Object *obj, ResetType type)
{
    ARMZenaFMUState *s = ARM_ZENA_FMU(obj);

    memset(s->status, 0, sizeof(s->status));
    memset(s->injected, 0, sizeof(s->injected));
    memset(s->acknowledged, 0, sizeof(s->acknowledged));
    memset(s->level, 0, sizeof(s->level));
    for (unsigned i = 0; i < 384; i++) {
        s->ctl[i] = CT_CI | CT_ED | (s->critical[i] ? 0 : CT_NC);
        s->impdef[i] = i == 383 ? 0x70 : 0x180;
    }
    s->unlocked = false;
    zena_fmu_update(s);
}

static const MemoryRegionOps zena_fmu_ops = {
    .read_with_attrs = zena_fmu_read,
    .write_with_attrs = zena_fmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void zena_fmu_init(Object *obj)
{
    ARMZenaFMUState *s = ARM_ZENA_FMU(obj);

    memory_region_init_io(&s->mmio, obj, &zena_fmu_ops, s,
                          TYPE_ARM_ZENA_FMU, 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_in(DEVICE(s), zena_fmu_pair_input, 2);
    qdev_init_gpio_in_named(DEVICE(s), zena_fmu_input, "record", 384);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[0]);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[1]);
}

static void zena_fmu_realize(DeviceState *dev, Error **errp)
{
    ARMZenaFMUState *s = ARM_ZENA_FMU(dev);

    /* Cfg2 critical input masks, validated by FVP CTLR reset and injection. */
    static const uint32_t critical[5][8] = {
        { 0x00000055 },
        { 0 },
        { 0 },
        { 0xff7fbffe, 0x00000003, 0, 0, 0xfbff7ffe, 0x0003efbe },
        { 0x55555555, 0x00000555, 0, 0, 0xbf603dfb, 0x00006c07,
          0xe79994ff, 0x0000003f },
    };

    if (s->number >= ARRAY_SIZE(critical)) {
        error_setg(errp, "Zena System FMU number must be 0..4");
        return;
    }
    for (unsigned i = 0; i < 256; i++) {
        s->critical[i] = (critical[s->number][i / 32] >> (i % 32)) & 1;
    }
    if (s->critical_index >= 383 || s->noncritical_index >= 383 ||
        s->critical_index == s->noncritical_index) {
        error_setg(errp, "System FMU indices must differ and be in 0..382");
    }
}

static const Property zena_fmu_properties[] = {
    DEFINE_PROP_BOOL("separate-record-ack", ARMZenaFMUState,
                     separate_ack, false),
    DEFINE_PROP_UINT32("fmu-number", ARMZenaFMUState, number, 0),
    DEFINE_PROP_UINT32("critical-index", ARMZenaFMUState, critical_index, 0),
    DEFINE_PROP_UINT32("noncritical-index", ARMZenaFMUState,
                       noncritical_index, 1),
};

static const VMStateDescription vmstate_zena_fmu = {
    .name = TYPE_ARM_ZENA_FMU,
    .unmigratable = 1,
};

static void zena_fmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = zena_fmu_realize;
    dc->user_creatable = false;
    dc->vmsd = &vmstate_zena_fmu;
    rc->phases.hold = zena_fmu_reset_hold;
    device_class_set_props(dc, zena_fmu_properties);
}

static const TypeInfo zena_fmu_type = {
    .name = TYPE_ARM_ZENA_FMU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMZenaFMUState),
    .instance_init = zena_fmu_init,
    .class_init = zena_fmu_class_init,
};

static void zena_fmu_register_types(void)
{
    type_register_static(&zena_fmu_type);
}
type_init(zena_fmu_register_types)
