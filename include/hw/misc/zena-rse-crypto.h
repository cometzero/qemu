/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_RSE_CRYPTO_H
#define HW_MISC_ZENA_RSE_CRYPTO_H

#include "hw/core/sysbus.h"

#define TYPE_ZENA_RSE_CRYPTO "zena-rse-crypto"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSECryptoState, ZENA_RSE_CRYPTO)
#define TYPE_ZENA_RSE_KMU "zena-rse-kmu"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSEKMUState, ZENA_RSE_KMU)

#endif
