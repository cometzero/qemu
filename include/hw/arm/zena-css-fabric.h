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
typedef enum ZenaFabricMaster {
    ZENA_MASTER_AP,
    ZENA_MASTER_SMB_EXP,
    ZENA_MASTER_SI,
    ZENA_MASTER_RSE,
    ZENA_MASTER_COUNT,
} ZenaFabricMaster;

AddressSpace *zena_fabric_as(ZenaFabric *s, ZenaFabricMaster master,
                             bool secure, bool user);
void zena_fabric_set_master_as(ZenaFabric *s, ZenaFabricMaster master,
                               unsigned view, AddressSpace *as);

/*
 * Export a contiguous portion of one leaf RAM/MMIO region. Containers and
 * IOMMUs cannot be exported: the fabric must not feed another domain's ATU
 * back into itself. access selects one or both ZENA_FABRIC_* security states.
 */
void zena_fabric_export(ZenaFabric *s, const char *name, hwaddr physical,
                        MemoryRegion *source_root, hwaddr source_offset,
                        uint64_t size, unsigned access);

#endif
