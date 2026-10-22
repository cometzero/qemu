/*
 * Shared Zena CSS application-processor domain construction.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_ZENA_CSS_FULL_H
#define HW_ARM_ZENA_CSS_FULL_H

#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "system/memory.h"

typedef struct ZenaAPDomain ZenaAPDomain;

/* AP CPUs occupy the first ncpu global CPU indices. */
ZenaAPDomain *zena_ap_create(MachineState *ms, Object *parent,
                            MemoryRegion *root, unsigned ncpu,
                            unsigned serial_index, bool clusters);
void zena_ap_load_kernel(ZenaAPDomain *s);
void zena_ap_destroy(ZenaAPDomain *s);
qemu_irq zena_ap_irq(ZenaAPDomain *s, unsigned spi);

#endif
