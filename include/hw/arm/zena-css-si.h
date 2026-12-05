/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_SI_H
#define HW_ARM_ZENA_CSS_SI_H

#include "hw/core/irq.h"
#include "qemu/typedefs.h"

typedef struct ZenaSIDomain ZenaSIDomain;
typedef struct ZenaSMDCounter ZenaSMDCounter;

/*
 * Create the five-CPU Safety Island as parent-owned child "si". Map all SI
 * memory and peripherals in root, including firmware loads. The caller must
 * create preceding CPUs first: the SI CPUs receive indices first_cpu_index..+4.
 * cluster_base and cluster_base + 1 must be unused QEMU CPU cluster IDs.
 * Guest MPIDRs retain the SI-local CL0/CL1 affinity. serial_base selects the
 * CL0 UART, followed by the CL1 UART. boot_hold permits absent ELF inputs
 * and keeps both clusters powered off for firmware-owned boot.
 * This domain does not support migration.
 */
ZenaSIDomain *zena_si_create(Object *parent, MemoryRegion *root,
                            unsigned first_cpu_index, unsigned cluster_base,
                            unsigned serial_base, const char *scp,
                            const char *zephyr, bool direct, bool boot_hold);

/* Cfg2 v2.3 RSE BL2 programs SI power controls using Secure user access. */
void zena_si_set_cfg2_v23(ZenaSIDomain *s, bool enable);

/* Get a shared peripheral input by architectural interrupt ID (32..991). */
qemu_irq zena_si_get_irq(ZenaSIDomain *s, unsigned intid);

/* Existing system FMU ERR_IN input, indexed by FMU0..4 and record0..383. */
qemu_irq zena_si_get_fmu_record(ZenaSIDomain *s, unsigned fmu, unsigned record);

/*
 * Attach the ROM system counter to the SI MMIO timer after domain creation.
 * The full board separately connects CPU architectural counter callbacks.
 */
void zena_si_set_counter(ZenaSIDomain *s, ZenaSMDCounter *counter);

#endif
