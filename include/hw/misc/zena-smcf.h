/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_SMCF_H
#define HW_MISC_ZENA_SMCF_H

#include "hw/core/sysbus.h"
#include "system/memory.h"

#define TYPE_ZENA_SMCF "zena-smcf"

/*
 * One monitor, twelve packed 8-bit values. Frame 0 is 64 KiB, IRQ 0 is level.
 */
DeviceState *zena_smcf_create(Object *parent, const char *name,
                              AddressSpace *dma_as, qemu_irq irq,
                              bool test_source);

#endif
