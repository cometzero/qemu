/*
 * Safety Island SSU, Zena CSS Software Developer Guide section 9.5.3.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/misc/zena-ssu.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(ZenaSSU, ZENA_SSU)

struct ZenaSSU {
    SysBusDevice parent_obj;
    MemoryRegion regs;
    qemu_irq state_out[4];
    uint32_t control, mask, error, state, detail;
    bool unlocked, input[2];
};

#define SSU_VALID (1U << 30)
#define SSU_OVERFLOW (1U << 27)

static void ssu_update(ZenaSSU *s)
{
    for (unsigned i = 0; i < 4; i++) {
        qemu_set_irq(s->state_out[i], (s->state >> i) & 1);
    }
}

static void ssu_record(ZenaSSU *s, uint32_t syndrome)
{
    if (!s->control) {
        return;
    }
    if (s->error & SSU_VALID) {
        s->error |= SSU_OVERFLOW;
    } else {
        s->error = SSU_VALID | syndrome | 1;
    }
}

static void ssu_faults(ZenaSSU *s)
{
    if (!s->control || s->state == 8) {
        return;
    }
    if (s->input[0] && (s->mask & 1)) {
        s->state = 8;
    } else if (s->input[1] && (s->mask & 2)) {
        s->state = 4;
    }
    ssu_update(s);
}

static void ssu_input(void *opaque, int n, int level)
{
    ZenaSSU *s = opaque;

    if (level && !s->input[n] && (s->mask & (1U << n))) {
        ssu_record(s, 1U << 12);
    }
    s->input[n] = level;
    ssu_faults(s);
}

static MemTxResult ssu_read(void *opaque, hwaddr addr, uint64_t *value,
                           unsigned size, MemTxAttrs attrs)
{
    ZenaSSU *s = opaque;
    static const uint8_t ids[] = {
        4, 0, 0, 0, 0xd1, 0xb3, 0xb, 0, 0xd, 0xf0, 5, 0xb1,
    };

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = 2;
        break;
    case 8:
        *value = s->control;
        break;
    case 0x10:
        *value = s->error;
        break;
    case 0x800:
        *value = s->mask;
        break;
    case 0x804:
        *value = s->unlocked ? 0xbe : 0;
        break;
    case 0x808:
        *value = s->state;
        break;
    case 0x810:
        break;
    case 0x814:
        *value = s->detail;
        break;
    case 0xfd0 ... 0xffc:
        *value = ids[(addr - 0xfd0) / 4];
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult ssu_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size, MemTxAttrs attrs)
{
    ZenaSSU *s = opaque;
    bool unlocked = s->unlocked;

    s->unlocked = false;
    if ((!attrs.unspecified && !attrs.secure) ||
        (addr == 0x804 ? unlocked || value != 0xbe : !unlocked)) {
        if (s->mask & (1U << 5)) {
            ssu_record(s, 1U << 9);
        }
        return attrs.unspecified || attrs.secure ? MEMTX_OK : MEMTX_ERROR;
    }
    switch (addr) {
    case 0x804:
        s->unlocked = true;
        break;
    case 8:
        s->control = value & 1;
        break;
    case 0x10:
        if (s->error & SSU_VALID) {
            s->error = (s->error & (SSU_VALID | SSU_OVERFLOW)) |
                       (value & 0x17ff);
            s->error &= ~(value & (SSU_VALID | SSU_OVERFLOW));
        }
        break;
    case 0x800:
        /* shortcut: APB parity has no bus signal; add it for parity tests. */
        s->mask = value & 0x73;
        break;
    case 0x810:
        if ((value & 3) == 3) {
            if (s->mask & (1U << 4)) {
                ssu_record(s, 1U << 8);
            }
        } else if (s->control && s->state != 8) {
            s->state = 2U << (value & 3);
        }
        break;
    case 0x814:
        s->detail = value & 0xffff;
        break;
    default:
        if (s->mask & (1U << 4)) {
            ssu_record(s, 1U << 8);
        }
        return MEMTX_ERROR;
    }
    ssu_faults(s);
    ssu_update(s);
    return MEMTX_OK;
}

static const MemoryRegionOps ssu_ops = {
    .read_with_attrs = ssu_read,
    .write_with_attrs = ssu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void ssu_reset_enter(Object *obj, ResetType type)
{
    ZenaSSU *s = ZENA_SSU(obj);

    s->control = 1;
    s->mask = 0x71;
    s->error = s->detail = 0;
    s->state = 1;
    s->unlocked = false;
    memset(s->input, 0, sizeof(s->input));
}

static void ssu_reset_hold(Object *obj, ResetType type)
{
    ssu_update(ZENA_SSU(obj));
}

static void ssu_init(Object *obj)
{
    ZenaSSU *s = ZENA_SSU(obj);

    memory_region_init_io(&s->regs, obj, &ssu_ops, s, "zena-ssu", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->regs);
    qdev_init_gpio_in(DEVICE(obj), ssu_input, 2);
    qdev_init_gpio_out_named(DEVICE(obj), s->state_out, "state", 4);
}

static const VMStateDescription vmstate_ssu = {
    .name = TYPE_ZENA_SSU,
    .unmigratable = 1,
};

static void ssu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_ssu;
    rc->phases.enter = ssu_reset_enter;
    rc->phases.hold = ssu_reset_hold;
}

static const TypeInfo ssu_type = {
    .name = TYPE_ZENA_SSU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaSSU),
    .instance_init = ssu_init,
    .class_init = ssu_class_init,
};

static void ssu_register_types(void)
{
    type_register_static(&ssu_type);
}

type_init(ssu_register_types)

DeviceState *zena_ssu_create(Object *parent, MemoryRegion *root)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_SSU);

    object_property_add_child(parent, "ssu", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(root, 0x2a500000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
    return dev;
}
