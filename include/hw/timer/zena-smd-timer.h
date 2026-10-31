/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TIMER_ZENA_SMD_TIMER_H
#define HW_TIMER_ZENA_SMD_TIMER_H

#include "hw/core/sysbus.h"
#include "hw/timer/zena-smd-counter.h"

#define TYPE_ZENA_SMD_TIMER "zena-smd-timer"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaSMDTimer, ZENA_SMD_TIMER)

/* MMIO0: control; MMIO1..2: physical timer frames, with one IRQ per frame. */
ZenaSMDTimer *zena_smd_timer_create(Object *parent, const char *name,
                                  unsigned frames, uint32_t frequency);
void zena_smd_timer_set_counter(ZenaSMDTimer *s, ZenaSMDCounter *counter);

#endif
