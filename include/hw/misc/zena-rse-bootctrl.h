/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_RSE_BOOTCTRL_H
#define HW_MISC_ZENA_RSE_BOOTCTRL_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_RSE_BOOTCTRL "zena-rse-bootctrl"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSEBootCtrl, ZENA_RSE_BOOTCTRL)

/* MMIO indices; CPUCTRL covers the three CPU-local control frames. */
enum {
    ZENA_RSE_BOOT_SYSCTRL,
    ZENA_RSE_BOOT_CPUCTRL,
    ZENA_RSE_BOOT_LCM,
    ZENA_RSE_BOOT_SAM,
    /* 12 KiB: ILCU, OTP wrapper and DCSU control APB frames. */
    ZENA_RSE_BOOT_INTEGRATION,
    ZENA_RSE_BOOT_INTEGRATION_SYSCTRL,
    ZENA_RSE_BOOT_NUM_REGIONS,
};

/* IRQ 0: local reset; 1: severe; 2: critical; 3: NMI; 4: cold reset; 5: CPUWAIT. */

/* Hardware key consumers bypass the software-readable OTP key filter. */
bool zena_rse_bootctrl_otp_read(ZenaRSEBootCtrl *s, unsigned offset,
                              void *buffer, size_t size);

/* Finalized during reset enter; the board applies it before resetting CPU. */
uint32_t zena_rse_bootctrl_reset_vector(ZenaRSEBootCtrl *s);

/* Reset-time automatic boot pins; address zero disables the request. */
uint32_t zena_rse_bootctrl_dma_boot(ZenaRSEBootCtrl *s, uint32_t *attributes);
bool zena_rse_bootctrl_cpu_wait(ZenaRSEBootCtrl *s);

#endif
