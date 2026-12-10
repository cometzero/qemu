/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "zena-ufs-test-utils.h"
#include "scsi/constants.h"

uint32_t zena_ufs_uic(QTestState *q, uint32_t command, uint32_t attr,
                      uint32_t value)
{
    qtest_writel(q, TEST_UFS_HC + A_IS, UINT32_MAX);
    qtest_writel(q, TEST_UFS_HC + A_UCMDARG1, attr << 16);
    qtest_writel(q, TEST_UFS_HC + A_UCMDARG3, value);
    qtest_writel(q, TEST_UFS_HC + A_UICCMD, command);
    return qtest_readl(q, TEST_UFS_HC + A_UCMDARG2);
}

void zena_ufs_enable(QTestState *q, uint32_t table)
{
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    qtest_clock_step(q, 1000);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_LINK_STARTUP, 0, 0), ==,
                     0);
    g_assert_true(qtest_readl(q, TEST_UFS_HC + A_HCS) & R_HCS_DP_MASK);
    qtest_writel(q, TEST_UFS_HC + A_IS, UINT32_MAX);
    qtest_writel(q, TEST_UFS_HC + A_UTRLBA, table);
    qtest_writel(q, TEST_UFS_HC + A_UTRLRSR, 1);
}

static UtpTransferReqDesc prepare_upiu(QTestState *q, uint32_t table,
                                       const UtpUpiuReq *req,
                                       uint32_t direction, uint32_t data)
{
    UtpTransferReqDesc tr = {0};
    uint32_t len = direction == UFS_UTP_NO_DATA_TRANSFER ? 0 :
                   be32_to_cpu(req->sc.exp_data_transfer_len);
    UfshcdSgEntry prd = {
        .addr = cpu_to_le64(data),
        .size = cpu_to_le32(MAX(TEST_UFS_BLOCK, len) - 1),
    };
    tr.prd_table_length = cpu_to_le16(direction != UFS_UTP_NO_DATA_TRANSFER);
    tr.header.dword_0 =
        cpu_to_le32(1U << 28 | direction | UFS_UTP_REQ_DESC_INT_CMD);
    tr.header.dword_2 = cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
    tr.command_desc_base_addr_lo = cpu_to_le32(TEST_UFS_CMD(table));
    tr.response_upiu_offset =
        cpu_to_le16((TEST_UFS_RSP(table) - TEST_UFS_CMD(table)) / 4);
    tr.response_upiu_length = cpu_to_le16(sizeof(UtpUpiuRsp) / 4);
    tr.prd_table_offset =
        cpu_to_le16((TEST_UFS_PRD(table) - TEST_UFS_CMD(table)) / 4);
    qtest_memwrite(q, TEST_UFS_CMD(table), req, sizeof(*req));
    qtest_memwrite(q, TEST_UFS_PRD(table), &prd, sizeof(prd));
    qtest_memset(q, TEST_UFS_RSP(table), 0xcc, sizeof(UtpUpiuRsp));
    return tr;
}

static void submit_upiu(QTestState *q, uint32_t table, const UtpUpiuReq *req,
                        uint32_t direction, uint32_t data)
{
    UtpTransferReqDesc tr = prepare_upiu(q, table, req, direction, data);

    qtest_memwrite(q, table, &tr, sizeof(tr));
    qtest_writel(q, TEST_UFS_HC + A_IS, UINT32_MAX);
    qtest_writel(q, TEST_UFS_HC + A_UTRLCNR, 1);
    qtest_writel(q, TEST_UFS_HC + A_UTRLDBR, 1);
}

static UtpUpiuRsp wait_for_completion(QTestState *q, uint32_t table,
                                      unsigned *ocs)
{
    UtpTransferReqDesc tr;
    UtpUpiuRsp rsp;
    int64_t end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (qtest_readl(q, TEST_UFS_HC + A_UTRLDBR) &&
           g_get_monotonic_time() < end) {
        qtest_clock_step(q, 1000);
    }
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 1);
    g_assert_true(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UTRCS_MASK);
    qtest_memread(q, table, &tr, sizeof(tr));
    qtest_memread(q, TEST_UFS_RSP(table), &rsp, sizeof(rsp));
    *ocs = le32_to_cpu(tr.header.dword_2) & UFS_MASK_OCS;
    return rsp;
}

TestUfsQueue zena_ufs_mcq_init(QTestState *q, unsigned id)
{
    uint32_t cap = qtest_readl(q, TEST_UFS_HC + A_MCQCAP);
    uint32_t cfg = TEST_UFS_HC + FIELD_EX32(cap, MCQCAP, QCFGPTR) * 0x200 +
                   id * sizeof(UfsMcqReg);
    TestUfsQueue queue = {
        .cfg = cfg,
        .sq = TEST_UFS_HC + qtest_readl(q, cfg + A_SQDAO),
        .cq = TEST_UFS_HC + qtest_readl(q, cfg + A_CQDAO),
        .irq = TEST_UFS_HC + qtest_readl(q, cfg + A_CQISAO),
        .sq_addr = TEST_UFS_TABLE + 0x20000 + id * 0x10000,
    };

    queue.cq_addr = queue.sq_addr + 0x1000;
    queue.cmd_addr = queue.sq_addr + 0x2000;
    g_assert_cmpuint(queue.irq + sizeof(UfsMcqCqIntReg), <=,
                     TEST_UFS_HC + 0x2000);
    qtest_writel(q, cfg + A_CQLBA, queue.cq_addr);
    qtest_writel(q, cfg + A_CQATTR, R_CQATTR_CQEN_MASK |
                 (ZENA_MCQ_ENTRIES * sizeof(UfsCqEntry) / 4 - 1));
    qtest_writel(q, cfg + A_SQLBA, queue.sq_addr);
    qtest_writel(q, cfg + A_SQATTR, R_SQATTR_SQEN_MASK |
                 (id << R_SQATTR_CQID_SHIFT) |
                 (ZENA_MCQ_ENTRIES * sizeof(UfsSqEntry) / 4 - 1));
    return queue;
}

UtpUpiuRsp zena_ufs_xfer_ocs(QTestState *q, const TestUfsQueue *queue,
                             const UtpUpiuReq *req, uint32_t direction,
                             uint32_t data, unsigned *ocs)
{
    UfsCqEntry cqe;
    UtpUpiuRsp rsp;
    uint32_t tail, head;
    UtpTransferReqDesc desc;
    int64_t end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    if (!queue) {
        submit_upiu(q, TEST_UFS_TABLE, req, direction, data);
        return wait_for_completion(q, TEST_UFS_TABLE, ocs);
    }
    desc = prepare_upiu(q, TEST_UFS_TABLE, req, direction, data);
    tail = qtest_readl(q, queue->sq + offsetof(UfsMcqSqReg, tp));
    head = qtest_readl(q, queue->cq);
    qtest_memwrite(q, queue->sq_addr + tail, &desc, sizeof(desc));
    tail = (tail + sizeof(desc)) % (ZENA_MCQ_ENTRIES * sizeof(desc));
    qtest_writel(q, queue->sq + offsetof(UfsMcqSqReg, tp), tail);
    do {
        tail = qtest_readl(q, queue->cq + offsetof(UfsMcqCqReg, tp));
        if (head != tail) {
            break;
        }
        qtest_clock_step(q, 1000);
    } while (g_get_monotonic_time() < end);
    g_assert_cmpuint(tail, ==,
                     (head + sizeof(cqe)) % (ZENA_MCQ_ENTRIES * sizeof(cqe)));
    qtest_memread(q, queue->cq_addr + head, &cqe, sizeof(cqe));
    *ocs = cqe.status;
    qtest_memread(q, TEST_UFS_RSP(TEST_UFS_TABLE), &rsp, sizeof(rsp));
    qtest_writel(q, queue->cq, tail);
    return rsp;
}

UtpUpiuRsp zena_ufs_xfer(QTestState *q, uint32_t table, const UtpUpiuReq *req,
                         uint32_t direction, uint32_t data)
{
    unsigned ocs;
    UtpUpiuRsp rsp;

    submit_upiu(q, table, req, direction, data);
    rsp = wait_for_completion(q, table, &ocs);
    g_assert_cmpuint(ocs, ==,
                     rsp.header.trans_type == UFS_UPIU_TRANSACTION_QUERY_RSP &&
                     rsp.header.response != UFS_QUERY_RESULT_SUCCESS ?
                     UFS_OCS_INVALID_CMD_TABLE_ATTR : UFS_OCS_SUCCESS);
    return rsp;
}

void zena_ufs_submit(QTestState *q, uint32_t table, uint8_t op, uint32_t data)
{
    UtpUpiuReq req = {0};
    uint32_t direction = UFS_UTP_NO_DATA_TRANSFER;

    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.sc.cdb[0] = op;
    if (op == WRITE_10 || op == READ_10) {
        req.header.flags =
            op == WRITE_10 ? UFS_UPIU_CMD_FLAGS_WRITE : UFS_UPIU_CMD_FLAGS_READ;
        req.sc.exp_data_transfer_len = cpu_to_be32(TEST_UFS_BLOCK);
        req.sc.cdb[5] = 16;
        req.sc.cdb[8] = 1;
        direction =
            op == WRITE_10 ? UFS_UTP_HOST_TO_DEVICE : UFS_UTP_DEVICE_TO_HOST;
    }
    submit_upiu(q, table, &req, direction, data);
}

unsigned zena_ufs_complete(QTestState *q, uint32_t table)
{
    unsigned ocs;
    UtpUpiuRsp rsp = wait_for_completion(q, table, &ocs);

    g_assert_cmpuint(ocs, ==, UFS_OCS_SUCCESS);

    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_RESPONSE);
    return rsp.header.scsi_status;
}

void zena_ufs_descriptor(QTestState *q, uint32_t table, uint8_t id,
                         void *result, unsigned len)
{
    UtpUpiuReq req = {0};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = UFS_UPIU_QUERY_OPCODE_READ_DESC;
    req.qr.idn = id;
    req.qr.length = cpu_to_be16(len);
    rsp = zena_ufs_xfer(q, table, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_QUERY_RSP);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(be16_to_cpu(rsp.qr.length), ==, len);
    memcpy(result, rsp.qr.data, len);
}

void zena_ufs_powerdown(QTestState *q)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.header.lun = UFS_UPIU_UFS_DEVICE_WLUN;
    req.sc.cdb[0] = START_STOP;
    req.sc.cdb[4] = UFS_POWERDOWN_PWR_MODE << 4;
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
}

void zena_ufs_ready(QTestState *q, uint32_t table)
{
    unsigned status;

    zena_ufs_submit(q, table, TEST_UNIT_READY, 0);
    status = zena_ufs_complete(q, table);
    if (status == CHECK_CONDITION) {
        zena_ufs_submit(q, table, TEST_UNIT_READY, 0);
        status = zena_ufs_complete(q, table);
    }
    g_assert_cmpuint(status, ==, GOOD);
}

static void fill_pattern(uint8_t *buf)
{
    for (unsigned i = 0; i < TEST_UFS_BLOCK; i++) {
        buf[i] = i ^ (i >> 8);
    }
}

void zena_ufs_park_read(QTestState *q)
{
    uint8_t pattern[TEST_UFS_BLOCK];

    zena_ufs_enable(q, TEST_UFS_TABLE);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    fill_pattern(pattern);
    qtest_memwrite(q, TEST_UFS_SRC, pattern, sizeof(pattern));
    zena_ufs_submit(q, TEST_UFS_TABLE, WRITE_10, TEST_UFS_SRC);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    qtest_memset(q, TEST_UFS_DST, 0xcd, sizeof(pattern));
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
}

void zena_ufs_finish_read(QTestState *q)
{
    uint8_t expected[TEST_UFS_BLOCK], actual[TEST_UFS_BLOCK];

    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    qtest_memread(q, TEST_UFS_DST, actual, sizeof(actual));
    memset(expected, 0xcd, sizeof(expected));
    g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, actual, sizeof(actual));
    fill_pattern(expected);
    g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
}
