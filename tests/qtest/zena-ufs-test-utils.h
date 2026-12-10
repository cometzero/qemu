/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TESTS_ZENA_UFS_UTILS_H
#define TESTS_ZENA_UFS_UTILS_H

#include "libqtest.h"
#include "block/ufs.h"

#define TEST_UFS_HC 0x09000000
#define TEST_UFS_TABLE 0x81000000
#define TEST_UFS_SRC 0x81201000
#define TEST_UFS_DST 0x81205000
#define TEST_UFS_BLOCK 4096
#define TEST_UFS_CMD(t) ((t) + 0x1000)
#define TEST_UFS_RSP(t) (TEST_UFS_CMD(t) + 0x400)
#define TEST_UFS_PRD(t) (TEST_UFS_CMD(t) + 0x800)
#define TEST_UFS_HOST "/machine/ap/ufs0"

typedef struct TestUfsQueue {
    uint32_t cfg, sq, cq, irq;
    uint32_t sq_addr, cq_addr, cmd_addr;
} TestUfsQueue;

#define ZENA_MCQ_ENTRIES 4

TestUfsQueue zena_ufs_mcq_init(QTestState *q, unsigned id);
UtpUpiuRsp zena_ufs_xfer_ocs(QTestState *q, const TestUfsQueue *queue,
                             const UtpUpiuReq *req, uint32_t direction,
                             uint32_t data, unsigned *ocs);
uint32_t zena_ufs_uic(QTestState *q, uint32_t command, uint32_t attr,
                      uint32_t value);
void zena_ufs_enable(QTestState *q, uint32_t table);
UtpUpiuRsp zena_ufs_xfer(QTestState *q, uint32_t table, const UtpUpiuReq *req,
                         uint32_t direction, uint32_t data);
void zena_ufs_submit(QTestState *q, uint32_t table, uint8_t op, uint32_t data);
unsigned zena_ufs_complete(QTestState *q, uint32_t table);
void zena_ufs_ready(QTestState *q, uint32_t table);
void zena_ufs_powerdown(QTestState *q);
void zena_ufs_descriptor(QTestState *q, uint32_t table, uint8_t id,
                         void *result, unsigned len);

void zena_ufs_park_read(QTestState *q);
void zena_ufs_finish_read(QTestState *q);

#endif
