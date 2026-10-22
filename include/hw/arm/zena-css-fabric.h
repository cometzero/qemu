/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_FABRIC_H
#define HW_ARM_ZENA_CSS_FABRIC_H

#include "qemu/typedefs.h"
#include "exec/hwaddr.h"

typedef struct ZenaFabric ZenaFabric;

#define ZENA_FABRIC_SECURE 1
#define ZENA_FABRIC_NONSECURE 2

/*
 * A fixed export allowlist for the development machine, not an NI-710AE APU.
 * Separate downstream views apply ATU output security/privilege attributes.
 */
ZenaFabric *zena_fabric_create(Object *parent);
AddressSpace *zena_fabric_as(ZenaFabric *s, bool secure, bool user);

/*
 * Export a contiguous portion of one leaf RAM/MMIO region. Containers and
 * IOMMUs cannot be exported: the fabric must not feed another domain's ATU
 * back into itself. access selects one or both ZENA_FABRIC_* security states.
 */
void zena_fabric_export(ZenaFabric *s, const char *name, hwaddr physical,
                        MemoryRegion *source_root, hwaddr source_offset,
                        uint64_t size, unsigned access);

#endif
