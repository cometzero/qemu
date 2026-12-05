/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_ROM_MHU_H
#define HW_ARM_ZENA_CSS_ROM_MHU_H

#include "hw/arm/zena-css-full.h"
#include "hw/arm/zena-css-si.h"
#include "hw/arm/zena-css-rse.h"

/* Firmware-owned transport; no SCMI or PSA messages are synthesized. */
void zena_rom_mhu_create(Object *parent, MemoryRegion *si_root,
                         ZenaAPDomain *ap, ZenaSIDomain *si,
                         ZenaRSEDomain *rse, ZenaFabric *fabric, bool cfg2_v23);

#endif
