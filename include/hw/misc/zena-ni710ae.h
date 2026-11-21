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

/* Frame 0 is 1 MiB. */
DeviceState *zena_ni710ae_create(Object *parent, const char *name,
                                ZenaNI710AEProfile profile);

/*
 * Attach a confirmed requester path to an APU. Full-RW RAM keeps direct fetch;
 * partially allowed pages use MMIO dispatch. Attributes and default-entity
 * policy are preserved. Confirmed Cfg2 primary paths use the installed FVP
 * profile's fixed APUID zero; explicit rules on unknown paths fail closed.
 * This profile does not define silicon or arbitrary MemTxAttrs requester IDs.
 */
MemoryRegion *zena_ni710ae_filter(DeviceState *dev, unsigned apu_offset,
                                 MemoryRegion *downstream);

/*
 * Transaction-dispatched version for bounded leaf exports. The caller maps
 * only the target aperture, preserving its original physical address.
 */
MemoryRegion *zena_ni710ae_filter_io(DeviceState *dev, unsigned apu_offset,
                                    MemoryRegion *downstream);

/* The board owns both devices and supplies the matching NI-local FMU. */
void zena_ni710ae_set_fmu(DeviceState *dev, DeviceState *fmu);

#endif
