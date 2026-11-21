/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_NI710AE_FMU_H
#define HW_MISC_ZENA_NI710AE_FMU_H

#include "hw/core/sysbus.h"

typedef enum ZenaNIFMUProfile {
    ZENA_NI_FMU_CLUSTER,
    ZENA_NI_FMU_SYSCTRL,
    ZENA_NI_FMU_SMD,
    ZENA_NI_FMU_SI_PRIMARY,
} ZenaNIFMUProfile;

/* MMIO0: 64 KiB Secure FMU frame. IRQ0: CRI; IRQ1: ERI; IRQ2: FHI. */
DeviceState *zena_ni710ae_fmu_create(Object *parent, const char *name,
                                   ZenaNIFMUProfile profile);

/* Report an endpoint fault without changing software's SMINFO selector. */
void zena_ni710ae_fmu_report(DeviceState *dev, uint32_t node,
                            unsigned mechanism);

#endif
