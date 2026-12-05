/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_NI710AE_H
#define HW_MISC_ZENA_NI710AE_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_NI710AE "zena-ni710ae"

typedef enum ZenaNI710AEProfile {
    ZENA_NI710AE_PRIMARY,
    ZENA_NI710AE_SECONDARY,
    ZENA_NI710AE_MHU,
    ZENA_NI710AE_SYSCTRL,
    ZENA_NI710AE_PERIPHERAL,
    ZENA_NI710AE_DSU,
    ZENA_NI710AE_SMD,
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

/* Attach a port whose requester ID is wired by the board. */
MemoryRegion *zena_ni710ae_filter_id(DeviceState *dev, unsigned apu_offset,
                                    MemoryRegion *downstream, int apuid,
                                    int output_secure);

/*
 * Transaction-dispatched version for bounded leaf exports. The caller maps
 * only the target aperture, preserving its original physical address.
 */
MemoryRegion *zena_ni710ae_filter_io(DeviceState *dev, unsigned apu_offset,
                                    MemoryRegion *downstream);

/* The board owns both devices and supplies the matching NI-local FMU. */
void zena_ni710ae_set_fmu(DeviceState *dev, DeviceState *fmu);

#endif
