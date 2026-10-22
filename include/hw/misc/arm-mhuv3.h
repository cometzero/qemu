/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ARM_MHUV3_H
#define HW_MISC_ARM_MHUV3_H

#include "hw/core/sysbus.h"

/* One unidirectional link: MMIO 0=PBX, 1=MBX; IRQ 0=ACK, 1=receive. */
#define TYPE_ARM_MHUV3 "arm-mhuv3"
OBJECT_DECLARE_SIMPLE_TYPE(ARMMHUv3State, ARM_MHUV3)

/* In-process peers use channel zero, doorbell zero. */
void arm_mhuv3_doorbell(ARMMHUv3State *s, bool assert);

#endif
