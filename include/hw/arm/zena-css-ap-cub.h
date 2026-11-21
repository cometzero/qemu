/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_AP_CUB_H
#define HW_ARM_ZENA_CSS_AP_CUB_H

#include "qemu/typedefs.h"
#include "hw/arm/zena-css-fabric.h"
#include "hw/arm/zena-css-si.h"

/* ROM-only AP power controls; AP CPUs must already exist and be held in reset. */
void zena_ap_cub_create(Object *parent, MemoryRegion *root, ZenaFabric *fabric,
                       unsigned ncpu, ZenaSIDomain *si, DeviceState *gic);

#endif
