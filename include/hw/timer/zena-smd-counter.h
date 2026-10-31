/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TIMER_ZENA_SMD_COUNTER_H
#define HW_TIMER_ZENA_SMD_COUNTER_H

#include "hw/core/sysbus.h"
#include "qemu/notify.h"

#define TYPE_ZENA_SMD_COUNTER "zena-smd-counter"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaSMDCounter, ZENA_SMD_COUNTER)

/* Control frame0 / read frame1, each 64 KiB. Fixed 125 MHz REFCLK. */
ZenaSMDCounter *zena_smd_counter_create(Object *parent);
uint64_t zena_smd_counter_read(ZenaSMDCounter *s);
/* Absolute QEMU_CLOCK_VIRTUAL ns; UINT64_MAX if no reachable deadline. */
uint64_t zena_smd_counter_tick_to_time(ZenaSMDCounter *s, uint64_t tick);
/* Next occurrence of tick after the counter crosses UINT64_MAX. */
uint64_t zena_smd_counter_tick_to_time_after_wrap(ZenaSMDCounter *s,
                                                 uint64_t tick);
void zena_smd_counter_register_consumer(ZenaSMDCounter *s, Notifier *notifier);

#endif
