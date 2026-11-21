/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_RSE_H
#define HW_ARM_ZENA_CSS_RSE_H

#include "hw/core/irq.h"
#include "hw/arm/zena-css-fabric.h"
#include "qemu/typedefs.h"
#include "target/arm/cpu-qom.h"

typedef struct ZenaRSEDomain ZenaRSEDomain;

/*
 * Create the runtime RSE domain as parent-owned child "rse". The caller owns
 * root and must create preceding CPUs first. cluster_id must be an unused
 * QEMU CPU cluster ID. All RAM, peripherals and ELF loads use root; the CPU
 * starts at the Secure VM vector table (0x31000000). Loading ns_elf does not
 * change the Secure reset vector or initial CPU state. serial_index selects
 * the RSE UART backend. Guest SYSRESETREQ resets only this domain.
 *
 * This domain does not implement the ROM boot chain or support migration.
 */
ZenaRSEDomain *zena_rse_create(Object *parent, MemoryRegion *root,
                              unsigned cluster_id, unsigned serial_index,
                              const char *secure_elf, const char *ns_elf);

/* ROM entry in the private RSE address space; external boot is board-owned. */
ZenaRSEDomain *zena_rse_create_rom(Object *parent, MemoryRegion *root,
                                  unsigned cluster, unsigned serial,
                                  ZenaFabric *fabric, const char *rom,
                                  const char *flash, const char *otp,
                                  const char *provisioning,
                                  const char *flash_drive,
                                  const char *otp_output);

/* Get an NVIC external interrupt input (0..191). */
qemu_irq zena_rse_get_irq(ZenaRSEDomain *s, unsigned irq);
ARMCPU *zena_rse_get_cpu(ZenaRSEDomain *s);

/* Secure-only board peripheral mapping; PPC reconfiguration is not modeled. */
void zena_rse_map_secure_mmio(ZenaRSEDomain *s, MemoryRegion *mr, hwaddr base,
                              const char *name);

/* Board-owned devices reset with this runtime domain, with retained RAM. */
void zena_rse_register_reset_device(ZenaRSEDomain *s, DeviceState *dev);

#endif
