/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/crc32c.h"
#include "qobject/qdict.h"
#include "scsi/constants.h"
#include "zena-ufs-boot-utils.h"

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

static QTestState *start(const char *a, const char *b, const char *nv,
                         const char *options)
{
    QTestState *q = qtest_initf(
        "-M zena-css-full,ap-ufs=on -smp 10 -nodefaults %s "
        "-drive if=none,format=raw,file=%s,id=lu0 "
        "-drive if=none,format=raw,file=%s,id=lu1 "
        "-blockdev driver=null-co,node-name=lu8,read-zeroes=on,size=4194304 "
        "-drive if=none,format=raw,file=%s,id=cfg "
        "-global sysbus-ufs.lu-config=cfg "
        "-device ufs-lu,bus=ufs0,drive=lu0,lun=0 "
        "-device ufs-lu,bus=ufs0,drive=lu1,lun=1 "
        "-device ufs-lu,bus=ufs0,drive=lu8,lun=8", options, a, b, nv);

    zena_ufs_enable(q, TEST_UFS_TABLE);
    return q;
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
    QTestState *q = start(a, b, nv, "");
    UfsConfigDescriptor first = zena_ufs_read_config(q, 0),
                        next = zena_ufs_read_config(q, 1), bad;
    UtpUpiuRsp rsp;

    g_assert_cmpint(first.boot_enable, ==, 0);
    g_assert_cmpint(first.units[0].lu_enable, ==, 1);
    g_assert_cmpint(be32_to_cpu(first.units[0].num_alloc_units), ==, 1);
    g_assert_cmpint(first.units[0].logical_block_size, ==, 12);
    g_assert_cmpint(next.units[0].lu_enable, ==, 1);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY), ==,
                    CHECK_CONDITION);
    zena_ufs_attr(q, true, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 1,
                  UFS_QUERY_RESULT_INVALID_VALUE);
    first.boot_enable = 1;
    first.units[0].boot_lun_id = 1;
    first.units[1].boot_lun_id = 2;

    /* Duplicate ID, unbacked LU, geometry change and malformed envelopes. */
    bad = first;
    bad.units[1].boot_lun_id = 1;
    g_assert_cmpint(zena_ufs_write_config(q, 0, &bad), ==,
                    UFS_QUERY_RESULT_INVALID_VALUE);
    bad = first;
    bad.units[2].lu_enable = 1;
    g_assert_cmpint(zena_ufs_write_config(q, 0, &bad), ==,
                    UFS_QUERY_RESULT_INVALID_VALUE);
    bad = first;
    bad.units[0].num_alloc_units = cpu_to_be32(8);
    g_assert_cmpint(zena_ufs_write_config(q, 0, &bad), ==,
                    UFS_QUERY_RESULT_INVALID_VALUE);
    rsp = zena_ufs_query_desc(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, 0, 0,
                              sizeof(first) - 1, &first);
    g_assert_cmpint(rsp.header.response, ==, UFS_QUERY_RESULT_INVALID_LENGTH);
    rsp = zena_ufs_query_desc(q, true, UFS_QUERY_DESC_IDN_CONFIGURATION, 0, 1,
                              sizeof(first), &first);
    g_assert_cmpint(rsp.header.response, ==, UFS_QUERY_RESULT_INVALID_SELECTOR);
    g_assert_cmpint(zena_ufs_write_config(q, 4, &first), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(zena_ufs_read_config(q, 0).boot_enable, ==, 0);

    /* A complete page provisions two boot LUs immediately. */
    g_assert_cmpint(zena_ufs_write_config(q, 0, &first), ==,
                    UFS_QUERY_RESULT_SUCCESS);
    rsp = zena_ufs_query_desc(q, false, UFS_QUERY_DESC_IDN_UNIT, 1, 0,
                              sizeof(UnitDescriptor), NULL);
    g_assert_cmpint(rsp.qr.data[offsetof(UnitDescriptor, boot_lun_id)], ==, 2);
    zena_ufs_select_boot(q, 1);
    expect_boot(q, READ_6, 0xa1);
    zena_ufs_select_boot(q, 2);
    expect_boot(q, READ_16, 0xb2);
    qtest_memset(q, TEST_UFS_DST, 0x5a, TEST_UFS_BLOCK);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, WRITE_10), ==,
                    CHECK_CONDITION);
    expect_boot(q, READ_10, 0xb2);
    zena_ufs_select_boot(q, 0);
    g_assert_cmpint(command(q, UFS_UPIU_BOOT_WLUN, READ_10), ==,
                    CHECK_CONDITION);

    /* Do not expose an intermediate mapping. Reset abandons staged pages. */
    first.conf_desc_continue = 1;
    first.units[0].lu_enable = 0;
    first.units[0].boot_lun_id = 0;
    next.units[0].boot_lun_id = 1;
    g_assert_cmpint(zena_ufs_write_config(q, 0, &first), ==,
                    UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(zena_ufs_write_config(q, 2, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(zena_ufs_write_config(q, 1, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(zena_ufs_write_config(q, 0, &first), ==,
                    UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(zena_ufs_read_config(q, 0).units[0].lu_enable, ==, 1);
    zena_ufs_attr(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 1,
                  UFS_QUERY_RESULT_GENERAL_FAILURE);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmpint(zena_ufs_write_config(q, 1, &next), ==,
                    UFS_QUERY_RESULT_INVALID_INDEX);
    g_assert_cmpint(zena_ufs_write_config(q, 0, &first), ==,
                    UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(zena_ufs_write_config(q, 1, &next), ==,
                    UFS_QUERY_RESULT_SUCCESS);
    g_assert_cmpint(command(q, 0, TEST_UNIT_READY), ==, CHECK_CONDITION);
    rsp = zena_ufs_query_desc(q, false, UFS_QUERY_DESC_IDN_DEVICE, 0, 0,
                              sizeof(DeviceDescriptor), NULL);
    g_assert_cmpint(rsp.qr.data[offsetof(DeviceDescriptor, device_sub_class)],
                    ==, 0);
    g_assert_cmpint(rsp.qr.data[offsetof(DeviceDescriptor, number_lu)], ==, 2);
    zena_ufs_select_boot(q, 1);
    expect_boot(q, READ_10, 0);
    zena_ufs_select_boot(q, 2);
    zena_ufs_attr(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 1,
                  UFS_QUERY_RESULT_SUCCESS);
    zena_ufs_powerdown(q);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmphex(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                                  UFS_QUERY_RESULT_SUCCESS),
                    ==, 0x33);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmphex(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                                  UFS_QUERY_RESULT_SUCCESS),
                    ==, 0x11);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK,
                                   0, UFS_QUERY_RESULT_SUCCESS),
                     ==, 1);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                                   UFS_QUERY_RESULT_SUCCESS),
                     ==, 2);
    g_assert_cmpuint(zena_ufs_read_config(q, 0).units[1].boot_lun_id, ==, 2);
    expect_boot(q, READ_10, 0xb2);
    qtest_quit(q);

    /* Restart with the same data and independent metadata backends. */
    q = start(a, b, nv, "");
    g_assert_cmpint(zena_ufs_read_config(q, 1).units[0].boot_lun_id, ==, 1);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK,
                                   0, UFS_QUERY_RESULT_SUCCESS),
                     ==, 1);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                                   UFS_QUERY_RESULT_SUCCESS),
                     ==, 2);
    g_assert_cmpint(zena_ufs_write_config(q, 0, &first), ==,
                    UFS_QUERY_RESULT_NOT_WRITEABLE);
    zena_ufs_attr(q, true, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 0,
                  UFS_QUERY_RESULT_INVALID_VALUE);
    expect_boot(q, READ_10, 0xb2);
    zena_ufs_select_boot(q, 1);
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

static UtpUpiuRsp init_query(QTestState *q, const TestUfsQueue *queue,
                             unsigned opcode, unsigned id, bool write,
                             unsigned expected)
{
    UtpUpiuReq req = {
        .header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ,
        .header.query_func = write ? UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST :
                                     UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST,
        .qr.opcode = opcode,
        .qr.idn = id,
    };
    UtpUpiuRsp rsp;
    unsigned ocs;

    if (opcode == UFS_UPIU_QUERY_OPCODE_READ_DESC) {
        req.qr.length = cpu_to_be16(sizeof(req.qr.data));
    }
    rsp = zena_ufs_xfer_ocs(q, queue, &req, UFS_UTP_NO_DATA_TRANSFER, 0, &ocs);
    g_assert_cmpuint(ocs, ==, UFS_OCS_SUCCESS);
    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_QUERY_RSP);
    g_assert_cmphex(rsp.header.response, ==, expected);
    if (expected) {
        g_assert_cmpuint(rsp.header.data_segment_length, ==, 0);
    }
    return rsp;
}

/* The doorbell and SQ transports share the same device Query payload. */
static void init_config_write(QTestState *q, const TestUfsQueue *queue,
                              const UfsConfigDescriptor *cfg,
                              unsigned result, unsigned expected_ocs)
{
    UtpUpiuReq req = {
        .header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ,
        .header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST,
        .header.data_segment_length = cpu_to_be16(sizeof(*cfg)),
        .qr.opcode = UFS_UPIU_QUERY_OPCODE_WRITE_DESC,
        .qr.idn = UFS_QUERY_DESC_IDN_CONFIGURATION,
        .qr.length = cpu_to_be16(sizeof(*cfg)),
    };
    unsigned ocs;
    UtpUpiuRsp rsp;

    memcpy(req.qr.data, cfg, sizeof(*cfg));
    rsp = zena_ufs_xfer_ocs(q, queue, &req, UFS_UTP_NO_DATA_TRANSFER, 0, &ocs);
    g_assert_cmphex(ocs, ==, expected_ocs);
    g_assert_cmphex(rsp.header.response, ==, result);
    g_assert_cmpuint(rsp.header.data_segment_length, ==, 0);
}

static void init_set_attr(QTestState *q, const TestUfsQueue *queue,
                          unsigned idn, unsigned value)
{
    UtpUpiuReq req = {
        .header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ,
        .header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST,
        .qr.opcode = UFS_UPIU_QUERY_OPCODE_WRITE_ATTR,
        .qr.idn = idn,
        .qr.value = cpu_to_be32(value),
    };
    unsigned ocs;
    UtpUpiuRsp rsp = zena_ufs_xfer_ocs(q, queue, &req, UFS_UTP_NO_DATA_TRANSFER,
                                       0, &ocs);

    g_assert_cmpuint(ocs, ==, UFS_OCS_SUCCESS);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
}

static unsigned init_flag(QTestState *q, const TestUfsQueue *queue, bool set)
{
    UtpUpiuRsp rsp = init_query(q, queue,
                                set ? UFS_UPIU_QUERY_OPCODE_SET_FLAG :
                                      UFS_UPIU_QUERY_OPCODE_READ_FLAG,
                                UFS_QUERY_FLAG_IDN_FDEVICEINIT, set, 0);
    return be32_to_cpu(rsp.qr.value);
}

static UtpUpiuRsp init_io(QTestState *q, const TestUfsQueue *queue,
                          unsigned lun, unsigned op)
{
    UtpUpiuReq req = {
        .header.trans_type = UFS_UPIU_TRANSACTION_COMMAND,
        .header.lun = lun,
    };
    UtpUpiuRsp rsp;
    unsigned ocs;
    uint32_t direction = UFS_UTP_NO_DATA_TRANSFER;

    req.sc.cdb[0] = op;
    if (op != TEST_UNIT_READY) {
        req.sc.exp_data_transfer_len = cpu_to_be32(TEST_UFS_BLOCK);
        req.sc.cdb[8] = 1;
        req.header.flags = op == WRITE_10 ? UFS_UPIU_CMD_FLAGS_WRITE :
                                            UFS_UPIU_CMD_FLAGS_READ;
        direction = op == WRITE_10 ? UFS_UTP_HOST_TO_DEVICE :
                                     UFS_UTP_DEVICE_TO_HOST;
    }
    rsp = zena_ufs_xfer_ocs(q, queue, &req, direction, TEST_UFS_DST, &ocs);
    g_assert_cmpuint(ocs, ==, UFS_OCS_SUCCESS);
    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_RESPONSE);
    g_assert_cmpuint(rsp.header.lun, ==, lun);
    return rsp;
}

static void init_check_not_ready(QTestState *q, const TestUfsQueue *queue,
                                 unsigned op, unsigned ascq)
{
    UtpUpiuRsp rsp = init_io(q, queue, 1, op);

    g_assert_cmpuint(rsp.header.scsi_status, ==, CHECK_CONDITION);
    g_assert_cmpuint(rsp.sr.sense_data[2] & 0xf, ==, NOT_READY);
    g_assert_cmpuint(rsp.sr.sense_data[12], ==, 4);
    g_assert_cmpuint(rsp.sr.sense_data[13], ==, ascq);
}

static void check_pa(QTestState *q, unsigned get, unsigned attr,
                     unsigned expected)
{
    g_assert_cmpuint(zena_ufs_uic(q, get, attr, 0), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, expected);
}

static void early_boot_gear_up(QTestState *q)
{
    static const struct {
        unsigned attr, value;
    } settings[] = {
        { UFS_ATTR_PA_TXGEAR, 5 }, { UFS_ATTR_PA_RXGEAR, 5 },
        { UFS_ATTR_PA_TXTERMINATION, 1 }, { UFS_ATTR_PA_RXTERMINATION, 1 },
        { UFS_ATTR_PA_HSSERIES, 2 }, { UFS_ATTR_PA_TXHSADAPTTYPE, 1 },
    };
    const unsigned get[] = { UFS_UIC_CMD_DME_GET, UFS_UIC_CMD_DME_PEER_GET };

    check_pa(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE, 0x55);
    check_pa(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_TXGEAR, 1);
    check_pa(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_RXGEAR, 1);
    for (size_t i = 0; i < ARRAY_SIZE(settings); i++) {
        g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, settings[i].attr,
                                      settings[i].value), ==, 0);
    }
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                  UFS_ATTR_PA_PWRMODE, 0x11), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, R_IS_UCCS_MASK);
    qtest_clock_step(q, 1000);
    g_assert_true(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UPMS_MASK);
    g_assert_cmpuint(FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_HCS), HCS,
                               UPMCRS), ==, UFS_PWR_LOCAL);
    for (size_t i = 0; i < ARRAY_SIZE(get); i++) {
        check_pa(q, get[i], UFS_ATTR_PA_PWRMODE, 0x11);
        check_pa(q, get[i], UFS_ATTR_PA_TXGEAR, 5);
        check_pa(q, get[i], UFS_ATTR_PA_RXGEAR, 5);
        check_pa(q, get[i], UFS_ATTR_PA_HSSERIES, 2);
    }
}

/* Reopen the same media across two processes, then exercise the device reset. */
static void test_device_init(gconstpointer opaque)
{
    unsigned version = GPOINTER_TO_UINT(opaque) >> 1;
    bool mcq = GPOINTER_TO_UINT(opaque) & 1;
    g_autofree char *args = g_strdup_printf(
        "-global sysbus-ufs.device-init-delay-ms=100 "
        "-global sysbus-ufs.spec-version=0x%x -global sysbus-ufs.mcq=%s",
        version, mcq ? "on" : "off");
    g_autofree char *a = make_image(4 << 20, 0xa1);
    g_autofree char *b = make_image(4 << 20, 0xb2);
    g_autofree char *nv = make_image(4096, 0);
    QTestState *q = start(a, b, nv, args);
    const unsigned scale = 1000000; /* ns per ms */
    TestUfsQueue storage;
    TestUfsQueue *queue = mcq ? &storage : NULL;
    UfsConfigDescriptor cfg;
    UtpUpiuRsp rsp;
    uint8_t block[TEST_UFS_BLOCK], expected[TEST_UFS_BLOCK];

    if (mcq) {
        storage = zena_ufs_mcq_init(q, 0);
    }
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_VER), ==, version);
    {
        UtpUpiuReq nop = { .header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT };
        unsigned ocs;

        rsp = zena_ufs_xfer_ocs(q, queue, &nop, UFS_UTP_NO_DATA_TRANSFER, 0,
                                &ocs);
        g_assert_cmpuint(ocs, ==, UFS_OCS_SUCCESS);
        g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_NOP_IN);
    }
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);
    init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
               UFS_QUERY_DESC_IDN_DEVICE, false, UFS_QUERY_RESULT_NOT_READABLE);
    init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
               UFS_QUERY_DESC_IDN_CONFIGURATION, false,
               UFS_QUERY_RESULT_NOT_READABLE);
    init_query(q, queue, UFS_UPIU_QUERY_OPCODE_WRITE_DESC,
               UFS_QUERY_DESC_IDN_CONFIGURATION, true,
               UFS_QUERY_RESULT_NOT_WRITEABLE);
    /* Even an explicit test fault cannot defer a rejected write until ready. */
    qtest_qmp_assert_success(q, "{'execute':'qom-set','arguments':{"
                             "'path':%s,'property':'x-fault-inject-tag',"
                             "'value':0}}", TEST_UFS_HOST);
    init_check_not_ready(q, queue, WRITE_10, 2);
    qtest_qmp_assert_success(q, "{'execute':'qom-set','arguments':{"
                             "'path':%s,'property':'x-fault-inject-tag',"
                             "'value':4294967295}}", TEST_UFS_HOST);
    g_assert_cmpuint(init_io(q, queue, UFS_UPIU_BOOT_WLUN,
                             READ_10).header.scsi_status, ==, CHECK_CONDITION);
    g_assert_cmpuint(init_flag(q, queue, true), ==, 1);
    {
        UtpTaskReqDesc tm = {0};
        const uint32_t addr = TEST_UFS_TABLE + 0x8000;

        tm.upiu_req.req_header.trans_type = UFS_UPIU_TRANSACTION_TASK_REQ;
        tm.upiu_req.req_header.query_func = UFS_LOGICAL_RESET;
        tm.upiu_req.req_header.lun = 1;
        tm.upiu_req.input_param1 = cpu_to_be32(1);
        qtest_writel(q, TEST_UFS_HC + A_UTMRLBA, addr);
        qtest_writel(q, TEST_UFS_HC + A_UTMRLRSR, 1);
        qtest_memwrite(q, addr, &tm, sizeof(tm));
        qtest_writel(q, TEST_UFS_HC + A_UTMRLDBR, 1);
        g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTMRLDBR), ==, 0);
        qtest_memread(q, addr, &tm, sizeof(tm));
        g_assert_cmphex(tm.upiu_rsp.rsp_header.trans_type, ==,
                        UFS_UPIU_TRANSACTION_TASK_RSP);
        g_assert_cmphex(be32_to_cpu(tm.upiu_rsp.output_param1), ==,
                        UFS_UPIU_TASK_MANAGEMENT_FUNC_COMPL);
    }
    qtest_clock_step(q, 60 * scale);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 1);
    init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
               UFS_QUERY_DESC_IDN_DEVICE, false, UFS_QUERY_RESULT_NOT_READABLE);
    init_check_not_ready(q, queue, READ_10, 1);
    /* Another SET and an HCE cycle must not postpone the original deadline. */
    g_assert_cmpuint(init_flag(q, queue, true), ==, 1);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    if (mcq) {
        storage = zena_ufs_mcq_init(q, 0);
    }
    g_assert_cmpuint(init_flag(q, queue, false), ==, 1);
    qtest_clock_step(q, 41 * scale);
    init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
               UFS_QUERY_DESC_IDN_DEVICE, false, 0);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);
    /* A second host probe after initialization is idempotent. */
    init_flag(q, queue, true);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);

    rsp = init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
                     UFS_QUERY_DESC_IDN_CONFIGURATION, false, 0);
    memcpy(&cfg, rsp.qr.data, sizeof(cfg));
    cfg.boot_enable = 1;
    cfg.units[0].boot_lun_id = 1;
    cfg.units[1].boot_lun_id = 2;
    cfg.descr_access_en = 2;
    init_config_write(q, queue, &cfg, UFS_QUERY_RESULT_INVALID_VALUE,
                      UFS_OCS_INVALID_CMD_TABLE_ATTR);
    cfg.descr_access_en = 1;
    cfg.units[1].boot_lun_id = 1;
    init_config_write(q, queue, &cfg, UFS_QUERY_RESULT_INVALID_VALUE,
                      UFS_OCS_INVALID_CMD_TABLE_ATTR);
    cfg.units[1].boot_lun_id = 2;
    init_config_write(q, queue, &cfg, 0, UFS_OCS_SUCCESS);
    init_set_attr(q, queue, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK, 1);
    init_config_write(q, queue, &cfg, UFS_QUERY_RESULT_NOT_WRITEABLE,
                      UFS_OCS_INVALID_CMD_TABLE_ATTR);
    init_set_attr(q, queue, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 1);
    /* Consume LU0's power-on Unit Attention before its data transfer. */
    init_io(q, queue, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY);
    rsp = init_io(q, queue, UFS_UPIU_BOOT_WLUN, READ_10);
    g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, block, sizeof(block));
    memset(expected, 0xa1, sizeof(expected));
    g_assert_cmpmem(block, sizeof(block), expected, sizeof(expected));
    init_set_attr(q, queue, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 2);
    qtest_quit(q);

    q = start(a, b, nv, args);
    if (mcq) {
        storage = zena_ufs_mcq_init(q, 0);
    }
    rsp = init_query(q, queue, UFS_UPIU_QUERY_OPCODE_READ_DESC,
                     UFS_QUERY_DESC_IDN_DEVICE, false, 0);
    g_assert_cmpuint(rsp.qr.data[offsetof(DeviceDescriptor, descr_access_en)],
                     ==, 1);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);
    early_boot_gear_up(q);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);
    init_check_not_ready(q, queue, READ_10, 2);
    /* Discard power-on Unit Attention on the selected backing LU. */
    init_io(q, queue, UFS_UPIU_BOOT_WLUN, TEST_UNIT_READY);
    rsp = init_io(q, queue, UFS_UPIU_BOOT_WLUN, WRITE_10);
    g_assert_cmpuint(rsp.header.scsi_status, ==, CHECK_CONDITION);
    rsp = init_io(q, queue, UFS_UPIU_BOOT_WLUN, READ_10);
    g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, block, sizeof(block));
    memset(expected, 0xb2, sizeof(expected));
    g_assert_cmpmem(block, sizeof(block), expected, sizeof(expected));
    g_test_message("Pre-SET PWM-G1 -> HS-G5 Series B, Boot B READ(10) matched");
    init_flag(q, queue, true);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    qtest_clock_step(q, 98 * scale);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    g_assert_cmpuint(init_flag(q, queue, false), ==, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_clock_step(q, 101 * scale);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    if (mcq) {
        storage = zena_ufs_mcq_init(q, 0);
    }
    g_assert_cmpuint(init_flag(q, queue, false), ==, 0);
    init_check_not_ready(q, queue, READ_10, 2);
    init_flag(q, queue, true);
    qtest_clock_step(q, 101 * scale);
    rsp = init_io(q, queue, 1, READ_10);
    if (rsp.header.scsi_status == CHECK_CONDITION) {
        /* Device reset leaves a power-on Unit Attention. */
        g_assert_cmpuint(rsp.sr.sense_data[2] & 0x0f, ==, UNIT_ATTENTION);
        rsp = init_io(q, queue, 1, READ_10);
    }
    g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, block, sizeof(block));
    g_assert_cmpmem(block, sizeof(block), expected, sizeof(expected));
    qtest_quit(q);
    unlink(a);
    unlink(b);
    unlink(nv);
}

/* An original-format record with one boot LU, a selected slot and a lock. */
static void test_old_metadata(void)
{
    uint8_t image[4096] = {};
    g_autofree char *a = make_image(4 << 20, 0xa1);
    g_autofree char *b = make_image(4 << 20, 0xb2);
    g_autofree char *nv = make_image(sizeof(image), 0);
    QTestState *q;
    UfsConfigDescriptor cfg;

    memcpy(image, "UFSCFG01", 8);
    stq_be_p(image + 8, 1);
    image[16] = 1; /* bBootEnable */
    image[17] = 2; /* bBootLunEn */
    image[18] = 1; /* bConfigDescrLock */
    image[19 + 32 + 1] = 2; /* After 32 disable flags, Boot B maps to LU1. */
    stl_be_p(image + 2044, crc32c(0, image, 2044));
    g_assert_true(g_file_set_contents(nv, (char *)image, sizeof(image), NULL));
    q = start(a, b, nv, "");
    cfg = zena_ufs_read_config(q, 0);
    g_assert_cmpuint(cfg.descr_access_en, ==, 0);
    g_assert_cmpuint(cfg.init_power_mode, ==, 1);
    g_assert_cmpuint(cfg.units[1].boot_lun_id, ==, 2);
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK,
                                  0, 0), ==, 1);
    expect_boot(q, READ_10, 0xb2);
    zena_ufs_select_boot(q, 0);
    qtest_quit(q);
    q = start(a, b, nv, "");
    g_assert_cmpuint(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN,
                                  0, 0), ==, 0);
    g_assert_cmpuint(zena_ufs_write_config(q, 0, &cfg), ==,
                     UFS_QUERY_RESULT_NOT_WRITEABLE);
    qtest_quit(q);
    unlink(a);
    unlink(b);
    unlink(nv);
}

static void test_init_sleep(void)
{
    g_autofree char *a = make_image(4 << 20, 0xa1);
    g_autofree char *b = make_image(4 << 20, 0xb2);
    g_autofree char *nv = make_image(4096, 0);
    QTestState *q = start(a, b, nv, "");
    UfsConfigDescriptor cfg = zena_ufs_read_config(q, 0);

    cfg.init_power_mode = 0;
    g_assert_cmpuint(zena_ufs_write_config(q, 0, &cfg), ==, 0);
    qtest_quit(q);
    q = start(a, b, nv, "-global sysbus-ufs.device-init-delay-ms=100");
    g_assert_cmphex(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                                 0), ==, UFS_CURRENT_ACTIVE);
    init_flag(q, NULL, true);
    qtest_clock_step(q, 100000000);
    g_assert_cmphex(zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_POWER_MODE, 0,
                                 0), ==, UFS_CURRENT_SLEEP);
    init_check_not_ready(q, NULL, READ_10, 2);
    qtest_quit(q);
    unlink(a);
    unlink(b);
    unlink(nv);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena-ufs/boot/configure-read-reset-restart", test_boot);
    qtest_add_func("/zena-ufs/boot/corrupt-metadata", test_bad_metadata);
    qtest_add_func("/zena-ufs/boot/old-metadata", test_old_metadata);
    qtest_add_func("/zena-ufs/init/sleep", test_init_sleep);
    qtest_add_func("/zena-ufs/boot/lun-range", test_lun_range);
    for (unsigned version = 0x400; version <= 0x410; version += 0x10) {
        for (unsigned mcq = 0; mcq <= 1; mcq++) {
            g_autofree char *name = g_strdup_printf("/zena-ufs/init/%x-%s",
                version, mcq ? "mcq" : "legacy");
            qtest_add_data_func(name, GUINT_TO_POINTER((version << 1) | mcq),
                                test_device_init);
        }
    }
    return g_test_run();
}
