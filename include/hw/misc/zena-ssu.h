/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_SSU_H
#define HW_MISC_ZENA_SSU_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_SSU "zena-ssu"

/* GPIO inputs: critical, noncritical; outputs: four one-hot status bits. */
DeviceState *zena_ssu_create(Object *parent, MemoryRegion *root);

#endif
