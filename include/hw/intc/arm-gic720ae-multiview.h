/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_GIC720AE_MULTIVIEW_H
#define HW_ARM_GIC720AE_MULTIVIEW_H

#define TYPE_ARM_GIC720AE_MULTIVIEW "arm-gic720ae-multiview"

/* Four AP windows: distributor +0, ITS +0x40000, redistributors +0x80000. */
#define GIC720AE_VIEW_SIZE 0x800000

#endif
