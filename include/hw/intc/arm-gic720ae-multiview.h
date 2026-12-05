/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_GIC720AE_MULTIVIEW_H
#define HW_ARM_GIC720AE_MULTIVIEW_H

#include "hw/core/sysbus.h"

#define TYPE_ARM_GIC720AE_MULTIVIEW "arm-gic720ae-multiview"

/* Four AP windows: distributor +0, ITS +0x40000, redistributors +0x80000. */
#define GIC720AE_VIEW_SIZE 0x800000

/* Management view GICT frame, relative to the distributor. */
#define GIC720AE_GICT_BASE 0x20000
#define GIC720AE_GICT_END  0x30000

/* Cfg2 management-view ECC records for the distributor, RD0 and ITS. */
typedef struct GIC720AERAS {
    qemu_irq fhi;
    qemu_irq eri;
    uint32_t control;
    uint32_t valid;
    uint32_t status[29];
    uint32_t misc[29];
    uint32_t inject_low[7];
    uint8_t recovery; /* Outstanding SPI, SGI and PPI RAM error flags. */
} GIC720AERAS;

bool gic720ae_ras_access(GIC720AERAS *s, hwaddr addr, uint64_t *value,
                         unsigned size, bool write, bool si);
void gic720ae_ras_reset(GIC720AERAS *s);
void gic720ae_multiview_enable_gict(DeviceState *dev,
                                    qemu_irq fhi, qemu_irq eri);

#endif
