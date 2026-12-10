/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "zena-ufs-boot-utils.h"

UtpUpiuRsp zena_ufs_query_desc(QTestState *q, bool write, uint8_t id,
                               uint8_t index, uint8_t selector, uint16_t len,
                               const UfsConfigDescriptor *config)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = write ? UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST
                                  : UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = write ? UFS_UPIU_QUERY_OPCODE_WRITE_DESC
                          : UFS_UPIU_QUERY_OPCODE_READ_DESC;
    req.qr.idn = id;
    req.qr.index = index;
    req.qr.selector = selector;
    req.qr.length = cpu_to_be16(len);
    if (write) {
        req.header.data_segment_length = cpu_to_be16(sizeof(*config));
        memcpy(req.qr.data, config, sizeof(*config));
    }
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmphex(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_QUERY_RSP);
    if (write || rsp.header.response) {
        g_assert_cmpuint(rsp.header.data_segment_length, ==, 0);
    }
    return rsp;
}

UfsConfigDescriptor zena_ufs_read_config(QTestState *q, uint8_t index)
{
    UfsConfigDescriptor config;
    UtpUpiuRsp rsp =
        zena_ufs_query_desc(q, false, UFS_QUERY_DESC_IDN_CONFIGURATION, index,
                            0, sizeof(config), NULL);

    g_assert_cmphex(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(be16_to_cpu(rsp.header.data_segment_length), ==,
                     sizeof(config));
    g_assert_cmpuint(be16_to_cpu(rsp.qr.length), ==, sizeof(config));
    memcpy(&config, rsp.qr.data, sizeof(config));
    return config;
}

unsigned zena_ufs_write_config(QTestState *q, unsigned index,
                               const UfsConfigDescriptor *config)
{
    return zena_ufs_query_desc(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, index,
                               0, sizeof(*config), config)
        .header.response;
}

unsigned zena_ufs_attr(QTestState *q, bool write, uint8_t id, uint32_t value,
                       unsigned expected)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = write ? UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST
                                  : UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = write ? UFS_UPIU_QUERY_OPCODE_WRITE_ATTR
                          : UFS_UPIU_QUERY_OPCODE_READ_ATTR;
    req.qr.idn = id;
    req.qr.value = cpu_to_be32(value);
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmphex(rsp.header.response, ==, expected);
    g_assert_cmpuint(rsp.header.data_segment_length, ==, 0);
    return be32_to_cpu(rsp.qr.value);
}

void zena_ufs_select_boot(QTestState *q, unsigned id)
{
    zena_ufs_attr(q, true, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, id,
                  UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                                   UFS_QUERY_RESULT_SUCCESS),
                     ==, id);
}
