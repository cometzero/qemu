/*
 * Zena physical memory-mapped timers, shared by the AP and Safety Island.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/timer/zena-smd-timer.h"
#include "migration/vmstate.h"

#define MAX_FRAMES 2

typedef struct TimerFrame {
    MemoryRegion mr;
    ZenaSMDTimer *s;
    QEMUTimer *timer;
    qemu_irq irq;
    uint64_t cval;
    uint32_t control, access;
    unsigned index;
} TimerFrame;

struct ZenaSMDTimer {
    SysBusDevice parent_obj;
    MemoryRegion control;
    TimerFrame frame[MAX_FRAMES];
    ZenaSMDCounter *counter;
    Notifier counter_notifier;
    uint32_t num_frames, frequency, cntfrq, cntnsar;
};

static uint64_t timer_counter(ZenaSMDTimer *s)
{
    if (s->counter) {
        return zena_smd_counter_read(s->counter);
    }
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
           (NANOSECONDS_PER_SECOND / s->frequency);
}

static bool zena_timer_pending(TimerFrame *f)
{
    return (f->control & 1) && timer_counter(f->s) >= f->cval;
}

static void timer_update(void *opaque)
{
    TimerFrame *f = opaque;
    ZenaSMDTimer *s = f->s;
    uint64_t period = NANOSECONDS_PER_SECOND / s->frequency;
    uint64_t count = timer_counter(s);
    bool pending = (f->control & 1) && count >= f->cval;

    timer_del(f->timer);
    qemu_set_irq(f->irq, pending && !(f->control & 2));
    if ((f->control & 1) && (!pending || (s->counter && f->cval))) {
        uint64_t deadline;

        if (s->counter) {
            deadline = pending ?
                zena_smd_counter_tick_to_time_after_wrap(s->counter, 0) :
                zena_smd_counter_tick_to_time(s->counter, f->cval);
            if (pending && timer_counter(s) < count) {
                deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
        } else {
            deadline = f->cval <= INT64_MAX / period ?
                       f->cval * period : UINT64_MAX;
        }
        if (deadline <= INT64_MAX) {
            timer_mod_ns(f->timer, deadline);
        }
    }
}

static void counter_changed(Notifier *notifier, void *data)
{
    ZenaSMDTimer *s = container_of(notifier, ZenaSMDTimer, counter_notifier);

    for (unsigned i = 0; i < s->num_frames; i++) {
        timer_update(&s->frame[i]);
    }
}

void zena_smd_timer_set_counter(ZenaSMDTimer *s, ZenaSMDCounter *counter)
{
    assert(!s->counter);
    object_ref(OBJECT(counter));
    s->counter = counter;
    s->counter_notifier.notify = counter_changed;
    zena_smd_counter_register_consumer(counter, &s->counter_notifier);
    counter_changed(&s->counter_notifier, NULL);
}

static MemTxResult control_read(void *opaque, hwaddr addr, uint64_t *value,
                                 unsigned size, MemTxAttrs attrs)
{
    ZenaSMDTimer *s = opaque;

    *value = 0;
    if (addr >= 0x40 && addr < 0x40 + 4 * s->num_frames &&
        !attrs.unspecified && !attrs.secure &&
        !(s->cntnsar & (1U << ((addr - 0x40) / 4)))) {
        return MEMTX_OK; /* Ungranted CNTACR is RAZ/WI to Non-secure. */
    }
    switch (addr) {
    case 0:
        *value = s->cntfrq;
        break;
    case 4:
        *value = s->cntnsar;
        break;
    case 8:
        for (unsigned i = 0; i < s->num_frames; i++) {
            *value |= UINT32_C(1) << (i * 4); /* Physical timer only. */
        }
        break;
    case 0x40 ... 0x44:
        if ((addr - 0x40) / 4 >= s->num_frames) {
            return MEMTX_ERROR;
        }
        *value = s->frame[(addr - 0x40) / 4].access;
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult control_write(void *opaque, hwaddr addr, uint64_t value,
                                  unsigned size, MemTxAttrs attrs)
{
    ZenaSMDTimer *s = opaque;

    if (!attrs.unspecified && !attrs.secure) {
        if (addr < 0x40 || addr >= 0x40 + 4 * s->num_frames) {
            return MEMTX_ERROR;
        }
        if (!(s->cntnsar & (1U << ((addr - 0x40) / 4)))) {
            return MEMTX_OK;
        }
    }
    switch (addr) {
    case 0:
        /* CNTFRQ is metadata; it does not control the counter clock. */
        s->cntfrq = value;
        break;
    case 4:
        s->cntnsar = value & ((1U << s->num_frames) - 1);
        break;
    case 0x40 ... 0x44:
        if ((addr - 0x40) / 4 >= s->num_frames) {
            return MEMTX_ERROR;
        }
        s->frame[(addr - 0x40) / 4].access = value & 0x25;
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult frame_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    TimerFrame *f = opaque;
    ZenaSMDTimer *s = f->s;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure &&
        !(s->cntnsar & (1U << f->index))) {
        /* CNTNSAR.NSn=0 makes the entire frame RAZ/WI to Non-secure. */
        return MEMTX_OK;
    }
    if (size == 8 && addr != 0 && addr != 0x20) {
        return MEMTX_ERROR;
    }
    if (!attrs.unspecified &&
        !((addr < 8 && (f->access & 1)) ||
          (addr == 0x10 && (f->access & 4)) ||
          (addr >= 0x20 && (f->access & 0x20)))) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = size == 8 ? timer_counter(s) : (uint32_t)timer_counter(s);
        break;
    case 4:
        *value = timer_counter(s) >> 32;
        break;
    case 0x10:
        *value = s->cntfrq;
        break;
    case 0x20:
        *value = size == 8 ? f->cval : (uint32_t)f->cval;
        break;
    case 0x24:
        *value = f->cval >> 32;
        break;
    case 0x28:
        *value = (uint32_t)(f->cval - timer_counter(s));
        break;
    case 0x2c:
        *value = f->control | (zena_timer_pending(f) << 2);
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult frame_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    TimerFrame *f = opaque;
    ZenaSMDTimer *s = f->s;

    if (!attrs.unspecified && !attrs.secure &&
        !(s->cntnsar & (1U << f->index))) {
        return MEMTX_OK;
    }
    if ((size == 8 && addr != 0x20) ||
        (!attrs.unspecified && !(f->access & 0x20))) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x20:
        f->cval = size == 8 ? value : deposit64(f->cval, 0, 32, value);
        break;
    case 0x24:
        f->cval = deposit64(f->cval, 32, 32, value);
        break;
    case 0x28:
        f->cval = timer_counter(s) + (int32_t)value;
        break;
    case 0x2c:
        f->control = value & 3;
        break;
    default:
        return MEMTX_ERROR;
    }
    timer_update(f);
    return MEMTX_OK;
}

static const MemoryRegionOps control_ops = {
    .read_with_attrs = control_read,
    .write_with_attrs = control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps frame_ops = {
    .read_with_attrs = frame_read,
    .write_with_attrs = frame_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

static void timer_reset_enter(Object *obj, ResetType type)
{
    ZenaSMDTimer *s = ZENA_SMD_TIMER(obj);

    s->cntfrq = s->frequency;
    s->cntnsar = 0;
    for (unsigned i = 0; i < s->num_frames; i++) {
        s->frame[i].control = 0;
        s->frame[i].cval = 0;
        s->frame[i].access = 0x25;
    }
}

static void timer_reset_hold(Object *obj, ResetType type)
{
    ZenaSMDTimer *s = ZENA_SMD_TIMER(obj);

    for (unsigned i = 0; i < s->num_frames; i++) {
        timer_update(&s->frame[i]);
    }
}

static void timer_realize(DeviceState *dev, Error **errp)
{
    ZenaSMDTimer *s = ZENA_SMD_TIMER(dev);

    if (!s->num_frames || s->num_frames > MAX_FRAMES || !s->frequency ||
        NANOSECONDS_PER_SECOND % s->frequency) {
        error_setg(errp, "Zena timer requires 1..2 frames and an integral "
                         "nanosecond counter period");
        return;
    }
    memory_region_init_io(&s->control, OBJECT(s), &control_ops, s,
                          "zena-timer-control", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->control);
    for (unsigned i = 0; i < s->num_frames; i++) {
        TimerFrame *f = &s->frame[i];

        f->s = s;
        f->index = i;
        f->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_update, f);
        memory_region_init_io(&f->mr, OBJECT(s), &frame_ops, f,
                              "zena-timer-frame", 0x10000);
        sysbus_init_mmio(SYS_BUS_DEVICE(s), &f->mr);
        sysbus_init_irq(SYS_BUS_DEVICE(s), &f->irq);
    }
}

static void timer_finalize(Object *obj)
{
    ZenaSMDTimer *s = ZENA_SMD_TIMER(obj);

    if (s->counter) {
        notifier_remove(&s->counter_notifier);
        object_unref(OBJECT(s->counter));
    }
    for (unsigned i = 0; i < MAX_FRAMES; i++) {
        if (s->frame[i].timer) {
            timer_free(s->frame[i].timer);
        }
    }
}

static const Property timer_properties[] = {
    DEFINE_PROP_UINT32("frames", ZenaSMDTimer, num_frames, 1),
    DEFINE_PROP_UINT32("frequency", ZenaSMDTimer, frequency, 100000000),
};

static const VMStateDescription vmstate_timer = {
    .name = TYPE_ZENA_SMD_TIMER,
    .unmigratable = 1,
};

static void timer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = timer_realize;
    dc->user_creatable = false;
    dc->vmsd = &vmstate_timer;
    device_class_set_props(dc, timer_properties);
    rc->phases.enter = timer_reset_enter;
    rc->phases.hold = timer_reset_hold;
}

static const TypeInfo timer_type = {
    .name = TYPE_ZENA_SMD_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaSMDTimer),
    .instance_finalize = timer_finalize,
    .class_init = timer_class_init,
};

static void timer_register_types(void)
{
    type_register_static(&timer_type);
}

type_init(timer_register_types)

ZenaSMDTimer *zena_smd_timer_create(Object *parent, const char *name,
                                  unsigned frames, uint32_t frequency)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_SMD_TIMER);

    object_property_add_child(parent, name, OBJECT(dev));
    qdev_prop_set_uint32(dev, "frames", frames);
    qdev_prop_set_uint32(dev, "frequency", frequency);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    return ZENA_SMD_TIMER(dev);
}
