/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_AP_SBIST_H
#define HW_MISC_ZENA_AP_SBIST_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_AP_SBIST "zena-ap-sbist"

/* One core's limited FVP firmware interface; output is an FMU ERR_IN event. */
void zena_ap_sbist_create(Object *parent, const char *name, MemoryRegion *root,
                         hwaddr base, qemu_irq fault);

#endif
