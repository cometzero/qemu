/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_NI710AE_H
#define HW_MISC_ZENA_NI710AE_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_NI710AE "zena-ni710ae"

typedef enum ZenaNI710AEProfile {
    ZENA_NI710AE_PRIMARY,
    ZENA_NI710AE_SECONDARY,
    ZENA_NI710AE_MHU,
} ZenaNI710AEProfile;

/* Frame 0 is 1 MiB. Configuration only: no requester-ID traffic filtering. */
DeviceState *zena_ni710ae_create(Object *parent, const char *name,
                                ZenaNI710AEProfile profile);

#endif
