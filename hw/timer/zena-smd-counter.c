/*
 * Zena SMD REFCLK system counter, including the reference-design increment.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/timer/zena-smd-counter.h"
#include "migration/vmstate.h"

#define REFCLK_NS 8

struct ZenaSMDCounter {
    SysBusDevice parent_obj;
    MemoryRegion control, read;
    NotifierList consumers;
    uint32_t cr, fid, encr, incr;
    uint64_t ticks_then, ns_then;
};

uint64_t zena_smd_counter_read(ZenaSMDCounter *s)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!(s->cr & 1) || now <= s->ns_then) {
        return s->ticks_then;
    }
    return s->ticks_then + ((now - s->ns_then) / REFCLK_NS) * MAX(s->incr, 1);
}

static uint64_t counter_tick_to_time(ZenaSMDCounter *s, uint64_t tick,
                                     bool after_wrap)
{
    uint64_t delta, cycles, edge = s->ns_then;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t current = zena_smd_counter_read(s);

    if (!after_wrap && tick <= current) {
        return now;
    }
    /*
     * A complete additional 64-bit counter cycle cannot fit in QEMU's
     * signed nanosecond range, even at the maximum supported increment16.
     */
    if ((after_wrap && tick >= current) || !(s->cr & 1)) {
        return UINT64_MAX;
    }
    if (now > edge) {
        edge += ((now - edge) / REFCLK_NS) * REFCLK_NS;
    }
    delta = tick - current;
    cycles = delta / MAX(s->incr, 1) + (delta % MAX(s->incr, 1) != 0);
    if (edge > INT64_MAX ||
        cycles > (INT64_MAX - edge) / REFCLK_NS) {
        return UINT64_MAX;
    }
    return edge + cycles * REFCLK_NS;
}

uint64_t zena_smd_counter_tick_to_time(ZenaSMDCounter *s, uint64_t tick)
{
    return counter_tick_to_time(s, tick, false);
}

uint64_t zena_smd_counter_tick_to_time_after_wrap(ZenaSMDCounter *s,
                                                 uint64_t tick)
{
    return counter_tick_to_time(s, tick, true);
}

void zena_smd_counter_register_consumer(ZenaSMDCounter *s, Notifier *notifier)
{
    notifier_list_add(&s->consumers, notifier);
}

static void counter_sync(ZenaSMDCounter *s)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!(s->cr & 1)) {
        s->ns_then = now;
    } else if (now > s->ns_then) {
        uint64_t cycles = (now - s->ns_then) / REFCLK_NS;

        s->ticks_then += cycles * MAX(s->incr, 1);
        s->ns_then += cycles * REFCLK_NS;
    }
}

static uint32_t counter_id(hwaddr addr, bool control)
{
    static const uint8_t id[] = {
        4, 0, 0, 0, 0x9c, 0xb0, 0xb, 0, 0xd, 0xf0, 5, 0xb1,
    };

    return addr == 0xfe0 && !control ? 0x9d : id[(addr - 0xfd0) / 4];
}

static MemTxResult counter_control_read(void *opaque, hwaddr addr,
                                        uint64_t *value, unsigned size,
                                        MemTxAttrs attrs)
{
    ZenaSMDCounter *s = opaque;

    *value = 0;
    if ((!attrs.unspecified && !attrs.secure) ||
        (size == 8 && addr != 8 && addr != 0xc0 && addr != 0xd0)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = s->cr;
        break;
    case 4:
        *value = s->cr & 0x100; /* Frequency0 request is acknowledged. */
        break;
    case 8:
        *value = size == 8 ? zena_smd_counter_read(s) :
                 (uint32_t)zena_smd_counter_read(s);
        break;
    case 0xc:
        *value = zena_smd_counter_read(s) >> 32;
        break;
    case 0x10: /* Scaling is not implemented (CNTID.CNTSC=0). */
    case 0x1c:
    case 0x24: /* Frequency table terminator. */
    case 0xc4:
    case 0xd4:
        break;
    case 0x20:
        *value = s->fid;
        break;
    case 0xc0:
        *value = s->encr;
        break;
    case 0xc8:
        *value = (uint32_t)zena_smd_counter_read(s);
        break;
    case 0xcc:
        *value = zena_smd_counter_read(s) >> 32;
        break;
    case 0xd0:
        *value = s->incr;
        break;
    case 0xfd0 ... 0xffc:
        *value = counter_id(addr, true);
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult counter_control_write(void *opaque, hwaddr addr,
                                         uint64_t value, unsigned size,
                                         MemTxAttrs attrs)
{
    ZenaSMDCounter *s = opaque;

    /* FVP ignores firmware's 64-bit stores to these 32-bit extensions. */
    if (size == 8 && (addr == 0xc0 || addr == 0xd0) &&
        (attrs.unspecified || attrs.secure)) {
        return MEMTX_OK;
    }
    if ((!attrs.unspecified && !attrs.secure) ||
        (size == 8 && addr != 8 && addr != 0xc0 && addr != 0xd0) ||
        (size == 8 && addr != 8 && value >> 32)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        if (value & ~0x103U) {
            return MEMTX_ERROR;
        }
        counter_sync(s);
        if (!(s->cr & 1) && (value & 1) && s->encr) {
            s->ns_then = (s->ns_then / REFCLK_NS + 1) * REFCLK_NS;
        }
        s->cr = value;
        break;
    case 8:
    case 0xc:
        if (s->cr & 1) {
            return MEMTX_ERROR;
        }
        if (size == 8) {
            s->ticks_then = value;
        } else if (addr == 8) {
            s->ticks_then = (s->ticks_then & ~UINT64_C(0xffffffff)) | value;
        } else {
            s->ticks_then = (s->ticks_then & UINT32_MAX) | (value << 32);
        }
        break;
    case 0x20:
        s->fid = value; /* Frequency-table metadata, not the REFCLK source. */
        break;
    case 0xc0:
        if (value & ~1U) {
            return MEMTX_ERROR;
        }
        s->encr = value;
        break;
    case 0xd0:
        if (value > 16 || (value && (value & (value - 1)))) {
            return MEMTX_ERROR;
        }
        counter_sync(s);
        s->incr = value;
        break;
    case 0x10:
    case 0xc4:
    case 0xd4:
        return value ? MEMTX_ERROR : MEMTX_OK;
    default:
        return MEMTX_ERROR;
    }
    notifier_list_notify(&s->consumers, NULL);
    return MEMTX_OK;
}

static MemTxResult counter_read_read(void *opaque, hwaddr addr, uint64_t *value,
                                     unsigned size, MemTxAttrs attrs)
{
    ZenaSMDCounter *s = opaque;

    *value = 0;
    if (size == 8 && addr != 0) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = size == 8 ? zena_smd_counter_read(s) :
                 (uint32_t)zena_smd_counter_read(s);
        break;
    case 4:
        *value = zena_smd_counter_read(s) >> 32;
        break;
    case 0xfd0 ... 0xffc:
        *value = counter_id(addr, false);
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult counter_read_write(void *opaque, hwaddr addr, uint64_t value,
                                      unsigned size, MemTxAttrs attrs)
{
    return MEMTX_ERROR;
}

static const MemoryRegionOps counter_control_ops = {
    .read_with_attrs = counter_control_read,
    .write_with_attrs = counter_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

static const MemoryRegionOps counter_read_ops = {
    .read_with_attrs = counter_read_read,
    .write_with_attrs = counter_read_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

static void counter_reset_enter(Object *obj, ResetType type)
{
    ZenaSMDCounter *s = ZENA_SMD_COUNTER(obj);

    s->cr = s->fid = s->encr = s->incr = 0;
    s->ticks_then = 0;
    s->ns_then = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void counter_reset_hold(Object *obj, ResetType type)
{
    notifier_list_notify(&ZENA_SMD_COUNTER(obj)->consumers, NULL);
}

static void counter_init(Object *obj)
{
    ZenaSMDCounter *s = ZENA_SMD_COUNTER(obj);

    notifier_list_init(&s->consumers);
    memory_region_init_io(&s->control, obj, &counter_control_ops, s,
                          "zena-smd-counter-control", 0x10000);
    memory_region_init_io(&s->read, obj, &counter_read_ops, s,
                          "zena-smd-counter-read", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->control);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->read);
}

static const VMStateDescription vmstate_counter = {
    .name = TYPE_ZENA_SMD_COUNTER,
    .unmigratable = 1,
};

static void counter_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_counter;
    rc->phases.enter = counter_reset_enter;
    rc->phases.hold = counter_reset_hold;
}

static const TypeInfo counter_type = {
    .name = TYPE_ZENA_SMD_COUNTER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaSMDCounter),
    .instance_init = counter_init,
    .class_init = counter_class_init,
};

static void counter_register_types(void)
{
    type_register_static(&counter_type);
}

type_init(counter_register_types)

ZenaSMDCounter *zena_smd_counter_create(Object *parent)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_SMD_COUNTER);

    object_property_add_child(parent, "smd-counter", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    return ZENA_SMD_COUNTER(dev);
}
