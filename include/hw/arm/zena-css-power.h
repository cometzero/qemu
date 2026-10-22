/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_POWER_H
#define HW_ARM_ZENA_CSS_POWER_H

#include "hw/core/boards.h"

void zena_css_power_create(MachineState *ms, Object *parent, MemoryRegion *root,
                           DeviceState *gic, unsigned ncpu);

#endif
