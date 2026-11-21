/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DMA_ARM_DMA350_H
#define HW_DMA_ARM_DMA350_H

#include "hw/core/sysbus.h"

#define TYPE_ARM_DMA350 "arm-dma350"
OBJECT_DECLARE_SIMPLE_TYPE(ARMDMA350State, ARM_DMA350)
#define ARM_DMA350_CHANNELS 4

/* Sample the automatic-boot interface after device reset release. */
void arm_dma350_boot(ARMDMA350State *s, uint32_t address, uint32_t attributes);

#endif
