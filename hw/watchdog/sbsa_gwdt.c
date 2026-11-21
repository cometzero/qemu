/*
 * Generic watchdog device model for SBSA
 *
 * The watchdog device has been implemented as revision 1 variant of
 * the ARM SBSA specification v6.0
 * (https://developer.arm.com/documentation/den0029/d?lang=en)
 *
 * Copyright Linaro.org 2020
 *
 * Authors:
 *  Shashi Mallela <shashi.mallela@linaro.org>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or (at your
 * option) any later version.  See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "system/reset.h"
#include "system/watchdog.h"
#include "hw/core/qdev-properties.h"
#include "hw/watchdog/sbsa_gwdt.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "trace.h"

static const VMStateDescription vmstate_sbsa_gwdt = {
    .name = "sbsa-gwdt",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, SBSA_GWDTState),
        VMSTATE_UINT32(wcs, SBSA_GWDTState),
        VMSTATE_UINT32(worl, SBSA_GWDTState),
        VMSTATE_UINT32(woru, SBSA_GWDTState),
        VMSTATE_UINT32(wcvl, SBSA_GWDTState),
        VMSTATE_UINT32(wcvu, SBSA_GWDTState),
        VMSTATE_END_OF_LIST()
    }
};

typedef enum WdtRefreshType {
    EXPLICIT_REFRESH = 0,
    TIMEOUT_REFRESH = 1,
} WdtRefreshType;

static MemTxResult sbsa_gwdt_rread(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned int size, MemTxAttrs attrs)
{
    SBSA_GWDTState *s = SBSA_GWDT(opaque);
    uint32_t ret = 0;

    *value = 0;
    if (s->secure_only && !attrs.unspecified && !attrs.secure) {
        return MEMTX_OK;
    }
    switch (addr) {
    case SBSA_GWDT_WRR:
        /* watch refresh read has no effect and returns 0 */
        ret = 0;
        break;
    case SBSA_GWDT_W_IIDR:
        ret = s->id;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "bad address in refresh frame read :"
                        " 0x%x\n", (int)addr);
    }
    trace_sbsa_gwdt_refresh_read(addr, ret);
    *value = ret;
    return MEMTX_OK;
}

static MemTxResult sbsa_gwdt_read(void *opaque, hwaddr addr, uint64_t *value,
                                 unsigned int size, MemTxAttrs attrs)
{
    SBSA_GWDTState *s = SBSA_GWDT(opaque);
    uint32_t ret = 0;

    *value = 0;
    if (s->secure_only && !attrs.unspecified && !attrs.secure) {
        return MEMTX_OK;
    }
    switch (addr) {
    case SBSA_GWDT_WCS:
        ret = s->wcs;
        break;
    case SBSA_GWDT_WOR:
        ret = s->worl;
        break;
    case SBSA_GWDT_WORU:
         ret = s->woru;
         break;
    case SBSA_GWDT_WCV:
        ret = s->wcvl;
        break;
    case SBSA_GWDT_WCVU:
        ret = s->wcvu;
        break;
    case SBSA_GWDT_W_IIDR:
        ret = s->id;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "bad address in control frame read :"
                        " 0x%x\n", (int)addr);
    }
    trace_sbsa_gwdt_control_read(addr, ret);
    *value = ret;
    return MEMTX_OK;
}

static void sbsa_gwdt_set_timer(SBSA_GWDTState *s, uint64_t deadline)
{
    /*
     * WCV is an unsigned 64-bit compare value, but QEMUTimer stores the
     * expiry as a signed int64_t. A deadline with bit 63 set would be seen
     * as already expired and fire the watchdog immediately. Such a deadline
     * is unreachable within any guest runtime, so treat it as "never" and
     * leave the timer disarmed instead.
     */
    if (s->counter_read) {
        deadline = s->counter_deadline(s->counter_opaque, deadline);
    } else if (s->counter) {
        deadline = sse_counter_tick_to_time(s->counter, deadline);
    }
    if (deadline <= INT64_MAX) {
        timer_mod(s->timer, deadline);
    } else {
        timer_del(s->timer);
    }
}

static void sbsa_gwdt_wor_update_timer(SBSA_GWDTState *s, WdtRefreshType rtype)
{
    uint64_t timeout = 0;

    timer_del(s->timer);

    if (rtype == EXPLICIT_REFRESH) {
        s->wcs &= ~(SBSA_GWDT_WCS_WS0 | SBSA_GWDT_WCS_WS1);
        qemu_set_irq(s->irq, 0);
        qemu_set_irq(s->ws1, 0);
    }

    if (!(s->wcs & SBSA_GWDT_WCS_EN)) {
        return;
    }

    /*
     * Extract the upper 16 bits from woru & 32 bits from worl
     * registers to construct the 48 bit offset value
     */
    timeout = s->woru;
    timeout <<= 32;
    timeout |= s->worl;
    if (s->counter_read) {
        timeout += s->counter_read(s->counter_opaque);
    } else if (s->counter) {
        timeout += sse_counter_for_timestamp(s->counter,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    } else {
        timeout = muldiv64(timeout, NANOSECONDS_PER_SECOND, s->freq);
        timeout += qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }

    /*
     * We only call this function for an explicit refresh (which
     * clears WS0 and WS1) or after the first timeout setting WS0;
     * so we can always load the compare registers with the new
     * timeout value (which is not permitted when the second timeout
     * that sets WS1 happens).
     */
    g_assert(!(s->wcs & SBSA_GWDT_WCS_WS1));

    s->wcvu = timeout >> 32;
    s->wcvl = timeout;

    sbsa_gwdt_set_timer(s, timeout);
}

static void sbsa_gwdt_wcv_update_timer(SBSA_GWDTState *s)
{
    if (s->wcs & SBSA_GWDT_WCS_EN) {
        sbsa_gwdt_set_timer(s, (uint64_t)s->wcvu << 32 | s->wcvl);
    }
}

static MemTxResult sbsa_gwdt_rwrite(void *opaque, hwaddr offset, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    SBSA_GWDTState *s = SBSA_GWDT(opaque);

    if (s->secure_only && !attrs.unspecified && !attrs.secure) {
        return MEMTX_OK;
    }
    trace_sbsa_gwdt_refresh_write(offset, data);
    if (offset == SBSA_GWDT_WRR) {
        sbsa_gwdt_wor_update_timer(s, EXPLICIT_REFRESH);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "bad address in refresh frame write :"
                        " 0x%x\n", (int)offset);
    }
    return MEMTX_OK;
}

static MemTxResult sbsa_gwdt_write(void *opaque, hwaddr offset, uint64_t data,
                                  unsigned size, MemTxAttrs attrs)
{
    SBSA_GWDTState *s = SBSA_GWDT(opaque);

    if (s->secure_only && !attrs.unspecified && !attrs.secure) {
        return MEMTX_OK;
    }
    trace_sbsa_gwdt_control_write(offset, data);
    switch (offset) {
    case SBSA_GWDT_WCS:
        s->wcs = data & SBSA_GWDT_WCS_EN;
        sbsa_gwdt_wor_update_timer(s, EXPLICIT_REFRESH);
        break;

    case SBSA_GWDT_WOR:
        s->worl = data;
        sbsa_gwdt_wor_update_timer(s, EXPLICIT_REFRESH);
        break;

    case SBSA_GWDT_WORU:
        s->woru = data & SBSA_GWDT_WOR_MASK;
        sbsa_gwdt_wor_update_timer(s, EXPLICIT_REFRESH);
        break;

    case SBSA_GWDT_WCV:
        s->wcvl = data;
        sbsa_gwdt_wcv_update_timer(s);
        break;

    case SBSA_GWDT_WCVU:
        s->wcvu = data;
        sbsa_gwdt_wcv_update_timer(s);
        break;

    default:
        qemu_log_mask(LOG_GUEST_ERROR, "bad address in control frame write :"
                " 0x%x\n", (int)offset);
    }
    return MEMTX_OK;
}

static void wdt_sbsa_gwdt_reset(DeviceState *dev)
{
    SBSA_GWDTState *s = SBSA_GWDT(dev);

    trace_sbsa_gwdt_reset();
    timer_del(s->timer);

    s->wcs  = 0;
    s->wcvl = 0;
    s->wcvu = 0;
    s->worl = 0;
    s->woru = 0;
    s->id = SBSA_GWDT_ID;
    qemu_set_irq(s->irq, 0);
    qemu_set_irq(s->ws1, 0);
}

static void sbsa_gwdt_timer_sysinterrupt(void *opaque)
{
    SBSA_GWDTState *s = SBSA_GWDT(opaque);

    if (!(s->wcs & SBSA_GWDT_WCS_WS0)) {
        s->wcs |= SBSA_GWDT_WCS_WS0;
        trace_sbsa_gwdt_ws0_asserted();
        sbsa_gwdt_wor_update_timer(s, TIMEOUT_REFRESH);
        qemu_set_irq(s->irq, 1);
    } else {
        s->wcs |= SBSA_GWDT_WCS_WS1;
        trace_sbsa_gwdt_ws1_asserted();
        qemu_set_irq(s->ws1, 1);
        if (!s->ws1_action) {
            return;
        }
        qemu_log_mask(CPU_LOG_RESET, "Watchdog timer expired.\n");
        /*
         * Reset the watchdog only if the guest gets notified about
         * expiry. watchdog_perform_action() may temporarily relinquish
         * the BQL; reset before triggering the action to avoid races with
         * sbsa_gwdt instructions.
         */
        switch (get_watchdog_action()) {
        case WATCHDOG_ACTION_DEBUG:
        case WATCHDOG_ACTION_NONE:
        case WATCHDOG_ACTION_PAUSE:
            break;
        default:
            wdt_sbsa_gwdt_reset(DEVICE(s));
        }
        watchdog_perform_action();
    }
}

static const MemoryRegionOps sbsa_gwdt_rops = {
    .read_with_attrs = sbsa_gwdt_rread,
    .write_with_attrs = sbsa_gwdt_rwrite,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .valid.unaligned = false,
};

static const MemoryRegionOps sbsa_gwdt_ops = {
    .read_with_attrs = sbsa_gwdt_read,
    .write_with_attrs = sbsa_gwdt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .valid.unaligned = false,
};

void sbsa_gwdt_counter_changed(SBSA_GWDTState *s)
{
    if (!(s->wcs & SBSA_GWDT_WCS_WS1)) {
        sbsa_gwdt_wcv_update_timer(s);
    }
}

static void sbsa_gwdt_sse_counter_changed(Notifier *notifier, void *data)
{
    SBSA_GWDTState *s = container_of(notifier, SBSA_GWDTState,
                                    counter_notifier);

    sbsa_gwdt_counter_changed(s);
}

void sbsa_gwdt_set_counter(SBSA_GWDTState *s,
                           uint64_t (*read)(void *opaque),
                           uint64_t (*deadline)(void *opaque, uint64_t tick),
                           void *opaque)
{
    assert(!s->counter && !s->counter_read && read && deadline);
    s->counter_read = read;
    s->counter_deadline = deadline;
    s->counter_opaque = opaque;
    sbsa_gwdt_counter_changed(s);
}

static void wdt_sbsa_gwdt_realize(DeviceState *dev, Error **errp)
{
    SBSA_GWDTState *s = SBSA_GWDT(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->rmmio, OBJECT(dev),
                          &sbsa_gwdt_rops, s,
                          "sbsa_gwdt.refresh",
                          SBSA_GWDT_RMMIO_SIZE);

    memory_region_init_io(&s->cmmio, OBJECT(dev),
                          &sbsa_gwdt_ops, s,
                          "sbsa_gwdt.control",
                          SBSA_GWDT_CMMIO_SIZE);

    sysbus_init_mmio(sbd, &s->rmmio);
    sysbus_init_mmio(sbd, &s->cmmio);

    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->ws1);

    /*
     * WDAT spec: "The clock interval that the WDT uses must be
     * greater than or equal to 1 millisecond."
     */
    if (s->wdat) {
        s->freq = 1000;
    }

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sbsa_gwdt_timer_sysinterrupt,
                dev);
    if (s->counter) {
        s->counter_notifier.notify = sbsa_gwdt_sse_counter_changed;
        sse_counter_register_consumer(s->counter, &s->counter_notifier);
    }
}

static const Property wdt_sbsa_gwdt_props[] = {
    DEFINE_PROP_BOOL("ws1-action", SBSA_GWDTState, ws1_action, true),
    DEFINE_PROP_BOOL("secure-only", SBSA_GWDTState, secure_only, false),
    DEFINE_PROP_LINK("counter", SBSA_GWDTState, counter, TYPE_SSE_COUNTER,
                     SSECounter *),
    /*
     * Timer frequency in Hz. This must match the frequency used by
     * the CPU's generic timer.
     */
    DEFINE_PROP_UINT64("clock-frequency", struct SBSA_GWDTState, freq,
                       1000000000),
    DEFINE_PROP_BOOL("wdat", struct SBSA_GWDTState, wdat, false),
};

static void wdt_sbsa_gwdt_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = wdt_sbsa_gwdt_realize;
    device_class_set_legacy_reset(dc, wdt_sbsa_gwdt_reset);
    dc->hotpluggable = false;
    /* requires machine-specific wiring (MMIO/IRQ/FDT) at plug time */
    dc->user_creatable = true;
    set_bit(DEVICE_CATEGORY_WATCHDOG, dc->categories);
    dc->vmsd = &vmstate_sbsa_gwdt;
    dc->desc = "SBSA-compliant generic watchdog device";
    device_class_set_props(dc, wdt_sbsa_gwdt_props);
}

static const TypeInfo wdt_sbsa_gwdt_info = {
    .class_init = wdt_sbsa_gwdt_class_init,
    .parent = TYPE_SYS_BUS_DEVICE,
    .name  = TYPE_WDT_SBSA,
    .instance_size  = sizeof(SBSA_GWDTState),
    .secure = true,
};

static void wdt_sbsa_gwdt_register_types(void)
{
    type_register_static(&wdt_sbsa_gwdt_info);
}

type_init(wdt_sbsa_gwdt_register_types)
