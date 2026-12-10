/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Device-side operations for scripts/zena/provision_zena_ufs.py. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "scsi/constants.h"
#include "zena-ufs-boot-utils.h"

static void device_init(QTestState *q)
{
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    zena_ufs_enable(q, TEST_UFS_TABLE);
    req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.trans_type, ==, UFS_UPIU_TRANSACTION_NOP_IN);
    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST;
    req.qr.idn = UFS_QUERY_FLAG_IDN_FDEVICEINIT;
    req.qr.opcode = UFS_UPIU_QUERY_OPCODE_SET_FLAG;
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
    req.header.query_func = UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
    req.qr.opcode = UFS_UPIU_QUERY_OPCODE_READ_FLAG;
    for (unsigned i = 0; i < 1000; i++) {
        rsp =
            zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
        g_assert_cmpuint(rsp.header.response, ==, UFS_QUERY_RESULT_SUCCESS);
        if (!rsp.qr.value) {
            return;
        }
        qtest_clock_step(q, 1000000);
    }
    g_error("UFS fDeviceInit did not clear");
}

static void configuration(QTestState *q, const unsigned lun[2], bool create)
{
    unsigned last = MAX(lun[0], lun[1]) / UFS_CONFIG_LUS_PER_DESC;

    if (create) {
        for (unsigned i = 0; i <= last; i++) {
            UfsConfigDescriptor page = zena_ufs_read_config(q, i);
            if (!i) {
                page.boot_enable = 1;
            }
            for (unsigned s = 0; s < 2; s++) {
                if (lun[s] / UFS_CONFIG_LUS_PER_DESC == i) {
                    page.units[lun[s] % UFS_CONFIG_LUS_PER_DESC].boot_lun_id =
                        s + 1;
                }
            }
            page.conf_desc_continue = i < last;
            g_assert_cmpuint(zena_ufs_write_config(q, i, &page), ==,
                             UFS_QUERY_RESULT_SUCCESS);
        }
    }
    g_assert_cmpuint(zena_ufs_read_config(q, 0).boot_enable, ==, 1);
    for (unsigned s = 0; s < 2; s++) {
        UfsConfigDescriptor page =
            zena_ufs_read_config(q, lun[s] / UFS_CONFIG_LUS_PER_DESC);
        UfsUnitConfig *unit = &page.units[lun[s] % UFS_CONFIG_LUS_PER_DESC];

        g_assert_cmpuint(unit->lu_enable, ==, 1);
        g_assert_cmpuint(unit->boot_lun_id, ==, s + 1);
    }
}

static bool verify_media(QTestState *q, unsigned lun, unsigned slot,
                         const char *expected)
{
    const char *path = slot == 1 ? "slot-a.raw" : "slot-b.raw";
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    const unsigned chunk = 256 * 1024; /* One UFS PRDT entry. */
    g_autofree uint8_t *buf = g_malloc(chunk);
    struct stat st;
    UtpUpiuReq req = {};
    UtpUpiuRsp rsp;

    if (stat(path, &st) || st.st_size <= 0 || st.st_size % TEST_UFS_BLOCK ||
        (uint64_t)st.st_size / TEST_UFS_BLOCK > (1ULL << 32)) {
        g_printerr("Invalid READ(10) image size: %s\n", path);
        return false;
    }
    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.header.lun = lun;
    req.sc.cdb[0] = TEST_UNIT_READY;
    rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    if (rsp.header.scsi_status == CHECK_CONDITION) {
        rsp =
            zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_NO_DATA_TRANSFER, 0);
    }
    g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
    req.header.flags = UFS_UPIU_CMD_FLAGS_READ;
    req.sc.cdb[0] = READ_10;
    for (int64_t off = 0; off < st.st_size; off += chunk) {
        unsigned len = MIN(chunk, st.st_size - off);
        req.sc.exp_data_transfer_len = cpu_to_be32(len);
        stl_be_p(req.sc.cdb + 2, off / TEST_UFS_BLOCK);
        stw_be_p(req.sc.cdb + 7, len / TEST_UFS_BLOCK);
        rsp = zena_ufs_xfer(q, TEST_UFS_TABLE, &req, UFS_UTP_DEVICE_TO_HOST,
                            TEST_UFS_DST);
        g_assert_cmpuint(rsp.header.trans_type, ==,
                         UFS_UPIU_TRANSACTION_RESPONSE);
        g_assert_cmpuint(rsp.header.scsi_status, ==, GOOD);
        g_assert_cmpuint(rsp.sr.residual_transfer_count, ==, 0);
        qtest_bufread(q, TEST_UFS_DST, buf, len);
        g_checksum_update(sum, buf, len);
    }
    if (strcmp(expected, g_checksum_get_string(sum))) {
        g_printerr("SHA-256 mismatch for Boot %c via LUN 0x%02x\n",
                   'A' + slot - 1, lun);
        return false;
    }
    g_print("Boot %c via LUN 0x%02x SHA-256 %s\n", 'A' + slot - 1, lun,
            expected);
    return true;
}

int main(int argc, char **argv)
{
    unsigned lun[2], want, active;
    bool create, select, inspect, changed = false, ok = true;
    QTestState *q;

    if (argc != 7 || (strcmp(argv[1], "create") && strcmp(argv[1], "select") &&
                      strcmp(argv[1], "verify"))) {
        return EXIT_FAILURE;
    }
    create = !strcmp(argv[1], "create");
    select = !strcmp(argv[1], "select");
    for (unsigned s = 0; s < 2; s++) {
        guint64 v;
        if (!g_ascii_string_to_unsigned(argv[s + 2], 10, 1, 31, &v, NULL)) {
            return EXIT_FAILURE;
        }
        lun[s] = v;
    }
    want = !strcmp(argv[4], "A") ? 1 : !strcmp(argv[4], "B") ? 2 : 0;
    inspect = !create && !select && !strcmp(argv[4], "-");
    if (lun[0] == lun[1] ||
        (!want && !inspect && (create || strcmp(argv[4], "none")))) {
        return EXIT_FAILURE;
    }
    q = qtest_initf(
        "-M zena-css-full,ap-ufs=on -smp 10 -nodefaults "
        "-blockdev driver=null-co,node-name=os,read-zeroes=on,size=4194304 "
        "-device ufs-lu,bus=ufs0,drive=os,lun=0 "
        "-drive if=none,format=raw,file=slot-a.raw,id=a "
        "-device ufs-lu,bus=ufs0,drive=a,lun=%u "
        "-drive if=none,format=raw,file=slot-b.raw,id=b "
        "-device ufs-lu,bus=ufs0,drive=b,lun=%u "
        "-drive if=none,format=raw,file=config.raw,id=cfg "
        "-global sysbus-ufs.lu-config=cfg",
        lun[0], lun[1]);
    device_init(q);
    configuration(q, lun, create);
    active = zena_ufs_attr(q, false, UFS_QUERY_ATTR_IDN_BOOT_LU_EN, 0,
                           UFS_QUERY_RESULT_SUCCESS);
    if (create) {
        unsigned other = 3 - want;
        zena_ufs_select_boot(q, other);
        ok = verify_media(q, UFS_UPIU_BOOT_WLUN, other, argv[4 + other]);
    } else if (select && want) {
        ok = verify_media(q, lun[want - 1], want, argv[4 + want]);
    }
    if (ok && (create || (select && active != want))) {
        changed = true;
        zena_ufs_select_boot(q, want);
    }
    if (!create && !select && !inspect && active != want) {
        g_printerr("Expected %s, found bBootLunEn=%u\n", argv[4],
                   active);
        ok = false;
    }
    if (inspect) {
        want = active;
    }
    if (ok && want >= 1 && want <= 2) {
        ok = verify_media(q, UFS_UPIU_BOOT_WLUN, want, argv[4 + want]);
    } else if (ok && !want) {
        g_print("No Boot LU selected\n");
    }
    if (!ok && select && changed) {
        zena_ufs_select_boot(q, active);
    }
    if (ok) {
        g_print("LU%u=A LU%u=B bBootLunEn=%u\n", lun[0], lun[1], want);
    }
    qtest_quit(q);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
