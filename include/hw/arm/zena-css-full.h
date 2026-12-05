/*
 * Shared Zena CSS application-processor domain construction.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_ZENA_CSS_FULL_H
#define HW_ARM_ZENA_CSS_FULL_H

#include "hw/core/boards.h"
#include "hw/arm/zena-css-fabric.h"
#include "hw/core/irq.h"
#include "system/memory.h"

typedef struct ZenaAPDomain ZenaAPDomain;

#define ZENA_PRIMECELL_SIZE 0x10000
#define ZENA_PRIMECELL_ALIASES 15

/* The AP integration decodes only A[11:0] within each 64 KiB window. */
void zena_ap_map_primecell(MemoryRegion *root, Object *owner,
                           MemoryRegion *native, MemoryRegion *aliases,
                           hwaddr base);

/* AP CPUs occupy the first ncpu global CPU indices. */
ZenaAPDomain *zena_ap_create(MachineState *ms, Object *parent,
                            MemoryRegion *root, unsigned ncpu,
                            unsigned serial_index, bool clusters,
                            bool direct_boot, MemoryRegion *cpu_memory);
qemu_irq zena_ap_create_ufs(ZenaAPDomain *s);
void zena_ap_load_kernel(ZenaAPDomain *s);
void zena_ap_destroy(ZenaAPDomain *s);
qemu_irq zena_ap_irq(ZenaAPDomain *s, unsigned spi);
void zena_cfg2_pmcg_create(Object *parent, MemoryRegion *root, qemu_irq irq);
void zena_cfg2_mpam_create(Object *parent, MemoryRegion *root,
                           ZenaFabric *fabric, unsigned ncpu);
void zena_ap_enable_cfg2_gict(ZenaAPDomain *s, qemu_irq fhi, qemu_irq eri);
DeviceState *zena_ap_gic(ZenaAPDomain *s);

#endif
