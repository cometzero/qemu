/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "scsi/constants.h"
#include "zena-ufs-test-utils.h"

static char *make_image(size_t size, uint8_t marker)
{
    char *name;
    int fd = g_file_open_tmp("zena-ufs-boot.XXXXXX", &name, NULL);
    uint8_t block[TEST_UFS_BLOCK];

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, size), ==, 0);
    memset(block, marker, sizeof(block));
    g_assert_cmpint(write(fd, block, sizeof(block)), ==, sizeof(block));
    g_assert_cmpint(close(fd), ==, 0);
    return name;
}

static QTestState *start(const char *a, const char *b, const char *nv)
{
    QTestState *q = qtest_initf(
        "-M zena-css-full,ap-ufs=on -smp 10 -nodefaults "
        "-drive if=none,format=raw,file=%s,id=lu0 "
        "-drive if=none,format=raw,file=%s,id=lu1 "
        "-blockdev driver=null-co,node-name=lu8,read-zeroes=on,size=4194304 "
        "-drive if=none,format=raw,file=%s,id=cfg "
        "-global sysbus-ufs.lu-config=cfg "
        "-device ufs-lu,bus=ufs0,drive=lu0,lun=0 "
        "-device ufs-lu,bus=ufs0,drive=lu1,lun=1 "
        "-device ufs-lu,bus=ufs0,drive=lu8,lun=8", a, b, nv);

    zena_ufs_enable(q, TEST_UFS_TABLE);
    return q;
}

static UtpUpiuRsp descriptor(QTestState *q, bool write, uint8_t id,
                             uint8_t index, uint8_t selector, uint16_t len,
                             const UfsConfigDescriptor *config)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = write ? UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST :
                                    UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = write ? UFS_UPIU_QUERY_OPCODE_WRITE_DESC :
                            UFS_UPIU_QUERY_OPCODE_READ_DESC;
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

static UfsConfigDescriptor read_page(QTestState *q, uint8_t index)
{
    UfsConfigDescriptor config;
    UtpUpiuRsp rsp = descriptor(q, false, UFS_QUERY_DESC_IDN_CONFIGURATION,
                                index, 0, sizeof(config), NULL);

    g_assert_cmphex(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(be16_to_cpu(rsp.header.data_segment_length), ==,
                     sizeof(config));
    g_assert_cmpuint(be16_to_cpu(rsp.qr.length), ==, sizeof(config));
    memcpy(&config, rsp.qr.data, sizeof(config));
    return config;
}

static unsigned write_page(QTestState *q, unsigned index,
                           const UfsConfigDescriptor *config)
{
    return descriptor(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, index, 0,
                      sizeof(*config), config).header.response;
}

static unsigned attribute(QTestState *q, bool write, uint8_t id,
                          uint32_t value, unsigned expected)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = write ? UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST :
                                    UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = write ? UFS_UPIU_QUERY_OPCODE_WRITE_ATTR :
                            UFS_UPIU_QUERY_OPCODE_READ_ATTR;
    req.qr.idn = id;
    req.qr.value = cpu_to_be32(value);
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmphex(rsp.header.response, ==, expected);
    g_assert_cmpuint(rsp.header.data_segment_length, ==, 0);
    return be32_to_cpu(rsp.qr.value);
}

static void select_boot(QTestState *q, unsigned id)
{
    attribute(q, true, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, id,
              UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpuint(attribute(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                               UFS_QUERY_RESULT_SUCCESS), ==, id);
}

static unsigned command(QTestState *q, uint8_t lun, uint8_t op)
{
    UtpUpiuReq req = {};
    uint32_t direction = UFS_UTP_NO_DATA_TRANSFER;
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.header.lun = lun;
    req.sc.cdb[0] = op;
    if (op != TEST_UNIT_READY) {
        direction = op == WRITE_10 ? UFS_UTP_HOST_TO_DEVICE :
                                     UFS_UTP_DEVICE_TO_HOST;
        req.header.flags = op == WRITE_10 ? UFS_UPIU_CMD_FLAGS_WRITE :
                                           UFS_UPIU_CMD_FLAGS_READ;
        req.sc.exp_data_transfer_len = cpu_to_be32(TEST_UFS_BLOCK);
        req.sc.cdb[op == READ_6 ? 4 : op == READ_16 ? 13 : 8] = 1;
    }
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, direction, TEST_UFS_DST);
    g_assert_cmphex(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_RESPONSE);
    g_assert_cmphex(rsp.header.lun, ==, lun);
    return rsp.header.scsi_status;
}

static void expect_boot(QTestState *q, uint8_t opcode, uint8_t marker)
{
    uint8_t expected[TEST_UFS_BLOCK], actual[TEST_UFS_BLOCK];

    if (command(q, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY) == CHECK_CONDITION) {
        /* The mapped SCSI LU can report power-on Unit Attention once. */
        g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY), ==,
                        GOOD);
    }
    qtest_memset(q, TEST_UFS_DST, ~marker, sizeof(actual));
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, opcode), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, actual, sizeof(actual));
    memset(expected, marker, sizeof(expected));
    g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
}

static void expect_bad_launch(const char *nv, const char *lu,
                              const char *reason)
{
    g_autofree char *dtb = make_image(TEST_UFS_BLOCK, 0);
    g_autofree char *machine =
        g_strdup_printf("zena-css-full,ap-ufs=on,dumpdtb=%s", dtb);
    g_autofree char *metadata =
        g_strdup_printf("if=none,id=cfg,format=raw,file=%s", nv);
    const char *argv[] = {
        qtest_qemu_binary(NULL), "-M", machine, "-smp", "10", "-accel", "qtest",
        "-display", "none", "-nodefaults", "-drive", metadata,
        "-global", "sysbus-ufs.lu-config=cfg",
        "-blockdev", "driver=null-co,node-name=data,size=4194304",
        "-device", lu, NULL,
    };
    g_autoptr(GError) error = NULL;
    g_autofree char *message = NULL;
    int status;

    /* dumpdtb exits on success, after the cold-plug topology is complete. */
    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL,
                              G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                              NULL, &message, &status, &error));
    g_assert_no_error(error);
    g_assert_false(g_spawn_check_exit_status(status, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 1);
    g_assert_nonnull(strstr(message, reason));
    unlink(dtb);
}

static void test_boot(void)
{
    g_autofree char *a = make_image(4 << 20, 0xa1);
    g_autofree char *b = make_image(4 << 20, 0xb2);
    g_autofree char *nv = make_image(4096, 0);
    QTestState *q = start(a, b, nv);
    UfsConfigDescriptor first = read_page(q, 0), next = read_page(q, 1), bad;
    UtpUpiuRsp rsp;

    g_assert_cmpint(first.boot_enable, ==, 0);
    g_assert_cmpint(first.units[0].lu_enable, ==, 1);
    g_assert_cmpint(be32_to_cpu(first.units[0].num_alloc_units), ==, 1);
    g_assert_cmpint(first.units[0].logical_block_size, ==, 12);
    g_assert_cmpint(next.units[0].lu_enable, ==, 1);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY), ==,
                    CHECK_CONDITION);
    attribute(q, true, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 1,
              UFS_QUERY_RESULT_INVALID_VALUE);
    first.boot_enable = 1;
    first.units[0].boot_lun_id = 1;
    first.units[1].boot_lun_id = 2;

    /* Duplicate ID, unbacked LU, geometry change and malformed envelopes. */
    bad = first;
    bad.units[1].boot_lun_id = 1;
    g_assert_cmpint(write_page(q, 0, &bad), ==, UFS_QUERY_RESULT_INVALID_VALUE);
    bad = first;
    bad.units[2].lu_enable = 1;
    g_assert_cmpint(write_page(q, 0, &bad), ==, UFS_QUERY_RESULT_INVALID_VALUE);
    bad = first;
    bad.units[0].num_alloc_units = cpu_to_be32(8);
    g_assert_cmpint(write_page(q, 0, &bad), ==, UFS_QUERY_RESULT_INVALID_VALUE);
    rsp = descriptor(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, 0, 0,
                     sizeof(first) - 1, &first);
    g_assert_cmpint(rsp.header.response, ==, UFS_QUERY_RESULT_INVALID_LENGTH);
    rsp = descriptor(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, 0, 1,
                     sizeof(first), &first);
    g_assert_cmpint(rsp.header.response, ==, UFS_QUERY_RESULT_INVALID_SELECTOR);
    g_assert_cmpint(write_page(q, 4, &first), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(read_page(q, 0).boot_enable, ==, 0);

    /* A complete page provisions two boot LUs immediately. */
    g_assert_cmpint(write_page(q, 0, &first), ==, UFS_QUERY_RESULT_SUCCESS);
    rsp = descriptor(q, false, UFS_QUERY_DESC_IDN_UNIT, 1, 0,
                     sizeof(UnitDescriptor), NULL);
    g_assert_cmpint(rsp.qr.data[offsetof(UnitDescriptor, boot_lun_id)], ==, 2);
    select_boot(q, 1);
    expect_boot(q, READ_6, 0xa1);
    select_boot(q, 2);
    expect_boot(q, READ_16, 0xb2);
    qtest_memset(q, TEST_UFS_DST, 0x5a, TEST_UFS_BLOCK);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, WRITE_10), ==,
                    CHECK_CONDITION);
    expect_boot(q, READ_10, 0xb2);
    select_boot(q, 0);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, READ_10), ==,
                    CHECK_CONDITION);

    /* Do not expose an intermediate mapping. Reset abandons staged pages. */
    first.conf_desc_continue = 1;
    first.units[0].lu_enable = 0;
    first.units[0].boot_lun_id = 0;
    next.units[0].boot_lun_id = 1;
    g_assert_cmpint(write_page(q, 0, &first), ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(write_page(q, 2, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(write_page(q, 1, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(write_page(q, 0, &first), ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(read_page(q, 0).units[0].lu_enable, ==, 1);
    attribute(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 1,
              UFS_QUERY_RESULT_GENERAL_FAILURE);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmpint(write_page(q, 1, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(write_page(q, 0, &first), ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(write_page(q, 1, &next), ==, UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(command(q, 0, TEST_UNIT_READY), ==, CHECK_CONDITION);
    rsp = descriptor(q, false, UFS_QUERY_DESC_IDN_DEVICE, 0, 0,
                     sizeof(DeviceDescriptor), NULL);
    g_assert_cmpint(rsp.qr.data[offsetof(DeviceDescriptor, device_sub_class)],
                    ==, 0);
    g_assert_cmpint(rsp.qr.data[offsetof(DeviceDescriptor, number_lu)], ==, 2);
    select_boot(q, 1);
    expect_boot(q, READ_10, 0);
    select_boot(q, 2);
    attribute(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 1,
              UFS_QUERY_RESULT_SUCCESS);
    zena_ufs_powerdown(q);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmphex(attribute(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                              UFS_QUERY_RESULT_SUCCESS), ==, 0x33);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmphex(attribute(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                              UFS_QUERY_RESULT_SUCCESS), ==, 0x11);
    g_assert_cmpuint(attribute(q, false, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 0,
                               UFS_QUERY_RESULT_SUCCESS), ==, 1);
    g_assert_cmpuint(attribute(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                               UFS_QUERY_RESULT_SUCCESS), ==, 2);
    g_assert_cmpuint(read_page(q, 0).units[1].boot_lun_id, ==, 2);
    expect_boot(q, READ_10, 0xb2);
    qtest_quit(q);

    /* Restart with the same data and independent metadata backends. */
    q = start(a, b, nv);
    g_assert_cmpint(read_page(q, 1).units[0].boot_lun_id, ==, 1);
    g_assert_cmpuint(attribute(q, false, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 0,
                               UFS_QUERY_RESULT_SUCCESS), ==, 1);
    g_assert_cmpuint(attribute(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                               UFS_QUERY_RESULT_SUCCESS), ==, 2);
    g_assert_cmpint(write_page(q, 0, &first), ==,
                    UFS_QUERY_RESULT_NOT_WRITEABLE);
    attribute(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 0,
              UFS_QUERY_RESULT_INVALID_VALUE);
    expect_boot(q, READ_10, 0xb2);
    select_boot(q, 1);
    expect_boot(q, READ_10, 0);
    qtest_quit(q);
    expect_bad_launch(nv, "ufs-lu,bus=ufs0,drive=data,lun=8",
                      "UFS lu-config expects Boot LU B at LUN 1");
    unlink(a);
    unlink(b);
    unlink(nv);
}

static void test_lun_range(void)
{
    g_autofree char *nv = make_image(4096, 0);

    expect_bad_launch(nv, "ufs-lu,bus=ufs0,drive=data,lun=32",
                      "lun must be between 0 and 31");
    expect_bad_launch(nv, "ufs-lu,bus=ufs0,drive=data,lun=255",
                      "lun must be between 0 and 31");
    unlink(nv);
}

static void test_bad_metadata(void)
{
    g_autofree char *nv = make_image(4096, 0x51);
    QTestState *q = qtest_initf("-machine virt -nodefaults "
        "-device pcie-root-port,id=rp1 "
        "-drive if=none,format=raw,file=%s,id=cfg", nv);
    QDict *reply = qtest_qmp_assert_failure_ref(
        q, "{'execute':'device_add', 'arguments':{'driver':'ufs', 'id':'h', "
        "'bus':'rp1', 'serial':'t', 'lu-config':'cfg'}}");
    const char *desc = qdict_get_str(reply, "desc");

    g_assert_nonnull(strstr(desc, "invalid UFS lu-config record"));
    qobject_unref(reply);
    qtest_quit(q);
    unlink(nv);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena-ufs/boot/configure-read-reset-restart", test_boot);
    qtest_add_func("/zena-ufs/boot/corrupt-metadata", test_bad_metadata);
    qtest_add_func("/zena-ufs/boot/lun-range", test_lun_range);
    return g_test_run();
}
