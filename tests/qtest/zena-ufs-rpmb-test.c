/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "block/rpmb.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "scsi/constants.h"
#include "zena-ufs-test-utils.h"

#define BANK_SIZE (512 + 128 * 1024)
#define assert_array_equal(a, b) g_assert_cmpmem(a, sizeof(a), b, sizeof(b))

static char *empty_image(void)
{
    char *path;
    int fd = g_file_open_tmp("qtest-ufs-rpmb-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 2 * BANK_SIZE), ==, 0);
    close(fd);
    return path;
}

static QTestState *start(const char *path, bool fail_commit)
{
    /* The second bank's metadata sector is written last in a transaction. */
    const char *filter =
        "-blockdev driver=blkdebug,image=rpmbfile,node-name=fail,"
        "inject-error.0.event=none,inject-error.0.iotype=write,"
        "inject-error.0.sector=257,inject-error.0.once=on";
    QTestState *q = qtest_initf(
        "-M zena-css-full,ap-ufs=on -smp 10 -nodefaults "
        "-blockdev driver=file,filename=%s,node-name=rpmbfile "
        "%s -blockdev driver=raw,file=%s,node-name=rpmbstore "
        "-global sysbus-ufs.rpmb=rpmbstore -global sysbus-ufs.serial=UFS01",
        path, fail_commit ? filter : "", fail_commit ? "fail" : "rpmbfile");

    zena_ufs_enable(q, TEST_UFS_TABLE);
    return q;
}

static unsigned security(QTestState *q, bool out, RPMBDataFrame *frames,
                         unsigned n, uint16_t spsp)
{
    UtpUpiuReq req = { 0 };
    UtpUpiuRsp rsp;
    size_t len = n * sizeof(*frames);

    g_assert_cmpuint(len, <=, TEST_UFS_BLOCK);
    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.header.lun = UFS_UPIU_RPMB_WLUN;
    req.header.flags = out ? UFS_UPIU_CMD_FLAGS_WRITE : UFS_UPIU_CMD_FLAGS_READ;
    req.sc.exp_data_transfer_len = cpu_to_be32(len);
    req.sc.cdb[0] = out ? SECURITY_PROTOCOL_OUT : SECURITY_PROTOCOL_IN;
    req.sc.cdb[1] = 0xec;
    stw_be_p(req.sc.cdb + 2, spsp);
    stl_be_p(req.sc.cdb + 6, len);
    if (out) {
        qtest_memwrite(q, TEST_UFS_SRC, frames, len);
    }
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req,
                        out ? UFS_UTP_HOST_TO_DEVICE : UFS_UTP_DEVICE_TO_HOST,
                        out ? TEST_UFS_SRC : TEST_UFS_DST);
    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_RESPONSE);
    if (!out && rsp.header.scsi_status == GOOD) {
        g_assert_cmpuint(be32_to_cpu(rsp.sr.residual_transfer_count), ==, 0);
        qtest_memread(q, TEST_UFS_DST, frames, len);
    }
    return rsp.header.scsi_status;
}

static void out_frames(QTestState *q, RPMBDataFrame *frames, unsigned n)
{
    g_assert_cmpuint(security(q, true, frames, n, 1), ==, GOOD);
}

static void in_frames(QTestState *q, RPMBDataFrame *frames, unsigned n)
{
    g_assert_cmpuint(security(q, false, frames, n, 1), ==, GOOD);
}

/* Independent host-side computation over the JEDEC wire offsets. */
static void host_mac(const uint8_t *key, RPMBDataFrame *frames, unsigned n,
                     uint8_t mac[32])
{
    g_autoptr(GHmac) hmac = g_hmac_new(G_CHECKSUM_SHA256, key, 32);
    size_t size = 32;

    for (unsigned i = 0; i < n; i++) {
        g_hmac_update(hmac, (uint8_t *)&frames[i] + 228, 284);
    }
    g_hmac_get_digest(hmac, mac, &size);
}

static void verify_mac(const uint8_t *key, RPMBDataFrame *frames, unsigned n)
{
    uint8_t mac[32];

    host_mac(key, frames, n, mac);
    assert_array_equal(mac, frames[n - 1].key_mac);
}

static void request_result(QTestState *q, RPMBDataFrame *rsp, uint16_t op,
                           uint16_t result)
{
    RPMBDataFrame frame = { .req_resp = cpu_to_be16(RPMB_REQ_READ_RESULT) };

    out_frames(q, &frame, 1);
    in_frames(q, rsp, 1);
    g_assert_cmphex(be16_to_cpu(rsp->req_resp), ==, RPMB_RESP(op));
    g_assert_cmphex(be16_to_cpu(rsp->result), ==, result);
}

static void read_counter(QTestState *q, const uint8_t *key, unsigned counter)
{
    RPMBDataFrame req = {
        .req_resp = cpu_to_be16(RPMB_REQ_READ_WRITE_COUNTER),
    };
    RPMBDataFrame rsp;

    memset(req.nonce, 0x5a + counter, sizeof(req.nonce));
    out_frames(q, &req, 1);
    in_frames(q, &rsp, 1);
    g_assert_cmphex(be16_to_cpu(rsp.req_resp), ==,
                    RPMB_RESP(RPMB_REQ_READ_WRITE_COUNTER));
    g_assert_cmphex(be16_to_cpu(rsp.result), ==,
                    key ? RPMB_RESULT_OK : RPMB_RESULT_NO_AUTH_KEY);
    g_assert_cmpuint(be32_to_cpu(rsp.write_counter), ==, counter);
    assert_array_equal(rsp.nonce, req.nonce);
    if (key) {
        verify_mac(key, &rsp, 1);
    }
}

static void read_blocks(QTestState *q, const uint8_t *key,
                        RPMBDataFrame expected[2])
{
    RPMBDataFrame req = { .req_resp = cpu_to_be16(RPMB_REQ_AUTH_DATA_READ),
                          .address = expected[0].address,
                          .block_count = cpu_to_be16(2) };
    RPMBDataFrame rsp[2];
    uint8_t zero[32] = { 0 };

    memset(req.nonce, 0xc2, sizeof(req.nonce));
    out_frames(q, &req, 1);
    g_assert_cmpuint(security(q, false, rsp, 1, 1), ==, CHECK_CONDITION);
    in_frames(q, rsp, 2);
    for (int i = 0; i < 2; i++) {
        g_assert_cmpuint(be16_to_cpu(rsp[i].result), ==, RPMB_RESULT_OK);
        g_assert_cmphex(be16_to_cpu(rsp[i].req_resp), ==,
                        RPMB_RESP(RPMB_REQ_AUTH_DATA_READ));
        g_assert_cmphex(rsp[i].address, ==, req.address);
        g_assert_cmpuint(be16_to_cpu(rsp[i].block_count), ==, 2);
        assert_array_equal(rsp[i].nonce, req.nonce);
        assert_array_equal(rsp[i].data, expected[i].data);
    }
    assert_array_equal(rsp[0].key_mac, zero);
    verify_mac(key, rsp, 2);
}

static void check_descriptors(QTestState *q)
{
    UtpUpiuReq req = { 0 };
    UtpUpiuRsp rsp;
    DeviceDescriptor dev;
    GeometryDescriptor geo;
    const uint8_t serial[] = { 12, 5, 0, 'U', 0, 'F', 0, 'S', 0, '0', 0, '1' };

    zena_ufs_descriptor(q, TEST_UFS_TABLE, UFS_QUERY_DESC_IDN_DEVICE,
                        &dev, sizeof(dev));
    zena_ufs_descriptor(q, TEST_UFS_TABLE, UFS_QUERY_DESC_IDN_GEOMETRY,
                        &geo, endof(GeometryDescriptor, rpmb_read_write_size));
    g_assert_cmpuint(dev.security_lu, ==, 1);
    g_assert_cmpuint(geo.rpmb_read_write_size, ==, 64);
    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = UFS_UPIU_QUERY_OPCODE_READ_DESC;
    req.qr.idn = UFS_QUERY_DESC_IDN_UNIT;
    req.qr.index = UFS_UPIU_RPMB_WLUN;
    req.qr.length = cpu_to_be16(sizeof(RpmbUnitDescriptor));
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(rsp.qr.data[0x03], ==, 1);
    g_assert_cmpuint(rsp.qr.data[0x09], ==, 1);
    g_assert_cmpuint(rsp.qr.data[0x0a], ==, 8);
    g_assert_cmpuint(ldq_be_p(&rsp.qr.data[0x0b]), ==, 512);
    g_assert_cmpuint(rsp.qr.data[0x13], ==, 1);
    req.qr.idn = UFS_QUERY_DESC_IDN_STRING;
    req.qr.index = dev.serial_number;
    req.qr.length = cpu_to_be16(sizeof(serial));
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpmem(rsp.qr.data, be16_to_cpu(rsp.qr.length),
                    serial, sizeof(serial));
}

static void test_protocol(void)
{
    RPMBDataFrame key_req = {
        .req_resp = cpu_to_be16(RPMB_REQ_PROGRAM_AUTH_KEY),
    };
    RPMBDataFrame write[2] = { 0 }, rsp;
    uint8_t key[32];
    g_autofree char *path = empty_image();
    QTestState *q = start(path, false);
    check_descriptors(q);
    read_counter(q, NULL, 0);
    for (size_t i = 0; i < sizeof(key); i++) {
        key[i] = i;
    }
    memcpy(key_req.key_mac, key, sizeof(key));
    g_assert_cmpuint(security(q, true, &key_req, 1, 0x101), ==,
                     CHECK_CONDITION);
    out_frames(q, &key_req, 1);
    g_assert_cmpuint(security(q, false, &rsp, 1, 1), ==, CHECK_CONDITION);
    request_result(q, &rsp, RPMB_REQ_PROGRAM_AUTH_KEY, RPMB_RESULT_OK);
    read_counter(q, key, 0);

    rsp = (RPMBDataFrame) {
        .req_resp = cpu_to_be16(RPMB_REQ_READ_WRITE_COUNTER),
    };
    out_frames(q, &rsp, 1);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmpuint(security(q, false, &rsp, 1, 1), ==, CHECK_CONDITION);
    read_counter(q, key, 0);

    for (unsigned i = 0; i < 2; i++) {
        write[i].req_resp = cpu_to_be16(RPMB_REQ_AUTH_DATA_WRITE);
        write[i].address = cpu_to_be16(510);
        write[i].block_count = cpu_to_be16(2);
        memset(write[i].data, 0xa0 + i, sizeof(write[i].data));
    }
    host_mac(key, write, 2, write[1].key_mac);
    out_frames(q, write, 2);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE, RPMB_RESULT_OK);
    g_assert_cmpuint(be32_to_cpu(rsp.write_counter), ==, 1);
    verify_mac(key, &rsp, 1);
    read_blocks(q, key, write);

    /* Each rejected operation leaves the stored data and counter intact. */
    out_frames(q, write, 2);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE,
                   RPMB_RESULT_COUNTER_FAILURE);
    write[0].data[0] ^= 0xff;
    out_frames(q, write, 2);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE, RPMB_RESULT_AUTH_FAILURE);
    write[0].data[0] ^= 0xff;
    write[0].address = write[1].address = cpu_to_be16(511);
    write[0].write_counter = write[1].write_counter = cpu_to_be32(1);
    host_mac(key, write, 2, write[1].key_mac);
    out_frames(q, write, 2);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE,
                   RPMB_RESULT_ADDRESS_FAILURE);
    write[0].address = write[1].address = cpu_to_be16(510);
    zena_ufs_powerdown(q);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    read_counter(q, key, 1);
    read_blocks(q, key, write);
    qtest_quit(q);

    q = start(path, false);
    key_req.key_mac[0] ^= 0xff;
    out_frames(q, &key_req, 1);
    request_result(q, &rsp, RPMB_REQ_PROGRAM_AUTH_KEY,
                   RPMB_RESULT_GENERAL_FAILURE);
    read_counter(q, key, 1);
    read_blocks(q, key, write);
    qtest_quit(q);
    unlink(path);
}

static void test_commit_failure(void)
{
    RPMBDataFrame key = { .req_resp = cpu_to_be16(RPMB_REQ_PROGRAM_AUTH_KEY) };
    RPMBDataFrame write = { .req_resp = cpu_to_be16(RPMB_REQ_AUTH_DATA_WRITE),
                            .block_count = cpu_to_be16(1) };
    RPMBDataFrame read = { .req_resp = cpu_to_be16(RPMB_REQ_AUTH_DATA_READ) };
    RPMBDataFrame rsp;
    uint8_t zero[256] = { 0 };
    g_autofree char *path = empty_image();
    QTestState *q = start(path, true);
    memset(key.key_mac, 0xe5, sizeof(key.key_mac));
    out_frames(q, &key, 1);
    request_result(q, &rsp, RPMB_REQ_PROGRAM_AUTH_KEY, RPMB_RESULT_OK);
    memset(write.data, 0x70, sizeof(write.data));
    host_mac(key.key_mac, &write, 1, write.key_mac);
    out_frames(q, &write, 1);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE,
                   RPMB_RESULT_WRITE_FAILURE);
    g_assert_cmpuint(security(q, true, &write, 1, 1), ==, CHECK_CONDITION);
    qtest_quit(q);

    /* Data for block 0 reached the inactive bank; its header did not. */
    q = start(path, false);
    read_counter(q, key.key_mac, 0);
    out_frames(q, &read, 1);
    in_frames(q, &rsp, 1);
    g_assert_cmpuint(be16_to_cpu(rsp.result), ==, RPMB_RESULT_OK);
    assert_array_equal(rsp.data, zero);
    verify_mac(key.key_mac, &rsp, 1);
    out_frames(q, &write, 1);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE, RPMB_RESULT_OK);
    read_counter(q, key.key_mac, 1);
    qtest_quit(q);
    unlink(path);
}

static void test_disabled(void)
{
    QTestState *q = qtest_init("-M zena-css-full,ap-ufs=on -smp 10 "
                               "-nodefaults");
    DeviceDescriptor dev;
    GeometryDescriptor geo;
    UtpUpiuReq req = { 0 };
    UtpUpiuRsp rsp;
    RPMBDataFrame frame = {
        .req_resp = cpu_to_be16(RPMB_REQ_READ_WRITE_COUNTER),
    };

    zena_ufs_enable(q, TEST_UFS_TABLE);
    zena_ufs_descriptor(q, TEST_UFS_TABLE, UFS_QUERY_DESC_IDN_DEVICE,
                        &dev, sizeof(dev));
    zena_ufs_descriptor(q, TEST_UFS_TABLE, UFS_QUERY_DESC_IDN_GEOMETRY,
                        &geo, endof(GeometryDescriptor, rpmb_read_write_size));
    g_assert_cmpuint(dev.security_lu, ==, 0);
    g_assert_cmpuint(geo.rpmb_read_write_size, ==, 0);
    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = UFS_UPIU_QUERY_OPCODE_READ_DESC;
    req.qr.idn = UFS_QUERY_DESC_IDN_UNIT;
    req.qr.index = UFS_UPIU_RPMB_WLUN;
    req.qr.length = cpu_to_be16(sizeof(RpmbUnitDescriptor));
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(rsp.qr.data[3], ==, 0);
    g_assert_cmpuint(rsp.qr.data[9], ==, 0);
    g_assert_cmpuint(security(q, true, &frame, 1, 1), ==, CHECK_CONDITION);
    qtest_quit(q);
}

static void assert_image_rejected(const char *path, const char *message)
{
    QTestState *q = qtest_initf(
        "-M virt -nodefaults -device pcie-root-port,id=p "
        "-drive if=none,format=raw,id=img,file=%s", path);
    g_autoptr(QDict) err = qtest_qmp_assert_failure_ref(
        q, "{'execute':'device_add','arguments':{'driver':'ufs',"
           "'id':'h','bus':'p','rpmb':'img'}}");

    g_assert_nonnull(strstr(qdict_get_str(err, "desc"), message));
    qtest_quit(q);
}

/* Refuse to re-provision garbled media or roll back a newer counter. */
static void test_corrupt_image(void)
{
    g_autofree char *path = empty_image();
    int fd = open(path, O_RDWR);
    RPMBDataFrame key = { .req_resp = cpu_to_be16(RPMB_REQ_PROGRAM_AUTH_KEY) };
    RPMBDataFrame write = { .req_resp = cpu_to_be16(RPMB_REQ_AUTH_DATA_WRITE),
                            .block_count = cpu_to_be16(1) };
    RPMBDataFrame rsp;
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pwrite(fd, "X", 1, 0), ==, 1);
    assert_image_rejected(path, "no valid bank");
    g_assert_cmpint(pwrite(fd, "", 1, 0), ==, 1);

    q = start(path, false);
    memset(key.key_mac, 0x25, sizeof(key.key_mac));
    out_frames(q, &key, 1);
    request_result(q, &rsp, RPMB_REQ_PROGRAM_AUTH_KEY, RPMB_RESULT_OK);
    host_mac(key.key_mac, &write, 1, write.key_mac);
    out_frames(q, &write, 1);
    request_result(q, &rsp, RPMB_REQ_AUTH_DATA_WRITE, RPMB_RESULT_OK);
    qtest_quit(q);

    /* The older bank still validates. A damaged, newer bank must block use. */
    g_assert_cmpint(pwrite(fd, "X", 1, BANK_SIZE + 512), ==, 1);
    assert_image_rejected(path, "inconsistent bank headers");
    close(fd);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena-ufs/rpmb/protocol-persistence", test_protocol);
    qtest_add_func("/zena-ufs/rpmb/commit-failure", test_commit_failure);
    qtest_add_func("/zena-ufs/rpmb/disabled", test_disabled);
    qtest_add_func("/zena-ufs/rpmb/corrupt-image", test_corrupt_image);
    return g_test_run();
}
