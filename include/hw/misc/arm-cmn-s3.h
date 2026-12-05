/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ARM_CMN_S3_H
#define HW_MISC_ARM_CMN_S3_H

#include "hw/core/sysbus.h"

#define TYPE_ARM_CMN_S3 "arm-cmn-s3"
OBJECT_DECLARE_SIMPLE_TYPE(ARMCMNS3State, ARM_CMN_S3)

/* A requester applies its SAM before forwarding to the downstream link. */
MemoryRegion *arm_cmn_s3_requester(ARMCMNS3State *s, unsigned nodeid);

void arm_cmn_s3_enable_ras(ARMCMNS3State *s, qemu_irq irq[4]);

/* Board direct-boot policy: use HN-D 4 and release this requester on reset. */
void arm_cmn_s3_boot_default(ARMCMNS3State *s, unsigned nodeid);

void arm_cmn_s3_enable_dtc(ARMCMNS3State *s, qemu_irq irq);

#endif
