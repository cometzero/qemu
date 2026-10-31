/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_GIC720AE_FMU_H
#define HW_ARM_GIC720AE_FMU_H

#define TYPE_ARM_GIC720AE_FMU "arm-gic720ae-fmu"

/* mhu-profile: 0 GIC (default), 1 MHU sender, 2 MHU receiver. */
/* MHU profile covers register/error injection only, not physical protection. */
/* SysBus MMIO 0 is the 4KB APB window; IRQ 0 is CRI, IRQ 1 is ERI. */

#endif
