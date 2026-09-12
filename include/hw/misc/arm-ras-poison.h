/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_RAS_POISON_H
#define HW_ARM_RAS_POISON_H

#include "hw/misc/arm-dsu-ras.h"

void arm_ras_poison_init(ARMDSURASState *s);
void arm_ras_poison_reset(ARMDSURASState *s);
extern const VMStateDescription vmstate_arm_ras_poison;

#endif
