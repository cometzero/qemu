/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_ZENA_CSS_SI_H
#define HW_ARM_ZENA_CSS_SI_H

#include "hw/core/irq.h"
#include "qemu/typedefs.h"

typedef struct ZenaSIDomain ZenaSIDomain;

/*
 * Create the five-CPU Safety Island as parent-owned child "si". Map all SI
 * memory and peripherals in root, including firmware loads. The caller must
 * create preceding CPUs first: the SI CPUs receive indices first_cpu_index..+4.
 * cluster_base and cluster_base + 1 must be unused QEMU CPU cluster IDs.
 * Guest MPIDRs retain the SI-local CL0/CL1 affinity. serial_base selects the
 * CL0 UART, followed by the CL1 UART. This domain does not support migration.
 */
ZenaSIDomain *zena_si_create(Object *parent, MemoryRegion *root,
                            unsigned first_cpu_index, unsigned cluster_base,
                            unsigned serial_base, const char *scp,
                            const char *zephyr, bool direct);

/* Get a shared peripheral input by architectural interrupt ID (32..511). */
qemu_irq zena_si_get_irq(ZenaSIDomain *s, unsigned intid);

#endif
