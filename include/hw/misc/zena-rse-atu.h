/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_RSE_ATU_H
#define HW_MISC_ZENA_RSE_ATU_H

#include "hw/arm/zena-css-fabric.h"
#include "hw/core/irq.h"

typedef struct ZenaRSEATU ZenaRSEATU;

/*
 * Map the RSE's 32-region, 8 KiB-granule ATU. The config frame is at
 * 0x50150000 and upstream windows retain their logical addresses:
 * 0x12000000/16 MiB, 0x60000000/256 MiB, 0x70000000/256 MiB.
 * Regions reset disabled. The board must export permitted fabric targets.
 */
ZenaRSEATU *zena_rse_atu_create(Object *parent, MemoryRegion *rse_root,
                               ZenaFabric *fabric, qemu_irq irq);

/* SI PCMA: config at 0x31000000, translated window 0x80000000..0xffffffff. */
void zena_si_atu_create(Object *parent, MemoryRegion *si_root,
                        ZenaFabric *fabric, bool secure_user_config);

/* Host configuration is exposed only through the Secure fabric. */
void zena_host_atu_create(Object *parent, const char *name, MemoryRegion *root,
                          hwaddr base, uint64_t size, ZenaFabric *fabric,
                          hwaddr config_phys, qemu_irq irq,
                          bool secure_user_config, ZenaFabricMaster master);

#endif
