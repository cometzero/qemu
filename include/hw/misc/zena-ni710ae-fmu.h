/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_NI710AE_FMU_H
#define HW_MISC_ZENA_NI710AE_FMU_H

#include "hw/core/sysbus.h"

typedef enum ZenaNIFMUProfile {
    ZENA_NI_FMU_CLUSTER,
    ZENA_NI_FMU_SYSCTRL,
    ZENA_NI_FMU_SMD,
} ZenaNIFMUProfile;

/* MMIO0: 64 KiB Secure FMU frame. IRQ0: CRI; IRQ1: ERI; IRQ2: FHI. */
DeviceState *zena_ni710ae_fmu_create(Object *parent, const char *name,
                                   ZenaNIFMUProfile profile);

#endif
