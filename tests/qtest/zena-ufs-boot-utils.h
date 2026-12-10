/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ZENA_UFS_BOOT_UTILS_H
#define ZENA_UFS_BOOT_UTILS_H

#include "zena-ufs-test-utils.h"

UtpUpiuRsp zena_ufs_query_desc(QTestState *q, bool write, uint8_t id,
                               uint8_t index, uint8_t selector, uint16_t len,
                               const UfsConfigDescriptor *config);
UfsConfigDescriptor zena_ufs_read_config(QTestState *q, uint8_t index);
unsigned zena_ufs_write_config(QTestState *q, unsigned index,
                               const UfsConfigDescriptor *config);
unsigned zena_ufs_attr(QTestState *q, bool write, uint8_t id, uint32_t value,
                       unsigned expected);
void zena_ufs_select_boot(QTestState *q, unsigned id);

#endif
