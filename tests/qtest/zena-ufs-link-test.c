/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "zena-ufs-test-utils.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "scsi/constants.h"

static QTestState *start(const char *backend)
{
    return qtest_initf("-M zena-css-full,ap-ufs=on -smp 10 -nodefaults %s "
                       "-device ufs-lu,bus=ufs0,drive=test-lu,lun=0",
                       backend);
}

static unsigned pa_get(QTestState *q, unsigned cmd, unsigned attr)
{
    g_assert_cmpuint(zena_ufs_uic(q, cmd, attr, 0), ==, 0);
    return qtest_readl(q, TEST_UFS_HC + A_UCMDARG3);
}

static void test_dme(void)
{
    QTestState *q = start("-blockdev driver=null-co,node-name=test-lu");
    uint32_t power_irqs = R_IS_UHES_MASK | R_IS_UHXS_MASK | R_IS_UPMS_MASK;

    qtest_irq_intercept_out_named(q, TEST_UFS_HOST, "sysbus-irq");
    qtest_writel(q, TEST_UFS_HC + A_UTRLRSR, 1);
    qtest_writel(q, TEST_UFS_HC + A_UTRLDBR, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_LINK_STARTUP, 0, 0), ==,
                     UFS_UIC_CMD_RESULT_BUSY);
    g_assert_false(qtest_readl(q, TEST_UFS_HC + A_HCS) & R_HCS_DP_MASK);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    /* Linux masks UCCS while waiting for a power command. */
    qtest_writel(q, TEST_UFS_HC + A_IE, power_irqs);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_TXGEAR, 4), ==, 0);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_PEER_GET, UFS_ATTR_PA_TXGEAR, 0), ==,
        0);
    g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, 1);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_PEER_SET, UFS_ATTR_PA_TXGEAR, 2), ==,
        0);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_TXGEAR, 0), ==, 0);
    g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, 1);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_ACTIVERXDATALANES, 2),
        ==, UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_MAXRXHSGEAR, 1), ==,
        UFS_UIC_CMD_RESULT_READ_ONLY_ATTR);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_GET, 0xfffe, 0), ==,
                     UFS_UIC_CMD_RESULT_INVALID_ATTR);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE, 0x11), ==,
        UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE);
    g_assert_cmpuint(
        FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_HCS), HCS, UPMCRS), ==,
        UFS_PWR_ERROR_CAP);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmphex(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                    0x55);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_RXTERMINATION, 1), ==,
        0);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_TXTERMINATION, 1), ==,
        0);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE, 0x11), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, R_IS_UCCS_MASK);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x55), ==, UFS_UIC_CMD_RESULT_BUSY);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_PEER_GET, UFS_ATTR_PA_RXGEAR),
                     ==, 1);
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    qtest_clock_step(q, 999);
    g_assert_false(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UPMS_MASK);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    qtest_clock_step(q, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & power_irqs, ==,
                    R_IS_UPMS_MASK);
    g_assert_cmpuint(
        FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_HCS), HCS, UPMCRS), ==,
        UFS_PWR_LOCAL);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_PEER_GET, UFS_ATTR_PA_RXGEAR, 0), ==,
        0);
    g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, 4);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & power_irqs, ==,
                    R_IS_UHES_MASK);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmpuint(
        zena_ufs_uic(q, UFS_UIC_CMD_DME_PEER_GET, UFS_ATTR_PA_TXGEAR, 0), ==,
        UFS_UIC_CMD_RESULT_PEER_COMM_FAILURE);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & power_irqs, ==,
                    R_IS_UHXS_MASK);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, TEST_UFS_HC + A_IS, R_IS_UHXS_MASK);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x11), ==, 0);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    qtest_clock_step(q, 1000);
    g_assert_false(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UPMS_MASK);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_TXGEAR), ==, 1);
    g_assert_cmphex(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                    0x55);
    qtest_quit(q);
}

static void check_link_profile(unsigned gear, bool hs_start)
{
    const char *opts = hs_start ? "-global sysbus-ufs.hs-lss=on" :
        gear == 4 ? "-global sysbus-ufs.unipro-version=0x180" : "";
    g_autofree char *args =
        g_strdup_printf("%s -blockdev driver=null-co,node-name=test-lu", opts);
    QTestState *q = start(args);
    InterconnectDescriptor desc;
    const unsigned get[] = { UFS_UIC_CMD_DME_GET, UFS_UIC_CMD_DME_PEER_GET };

    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmphex(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                    hs_start ? 0x11 : 0x55);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_TXGEAR), ==, 1);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_HSSERIES), ==, 1);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_PEER_GET,
                            UFS_ATTR_PA_RXTERMINATION), ==, hs_start);
    zena_ufs_descriptor(q, TEST_UFS_TABLE, UFS_QUERY_DESC_IDN_INTERCONNECT,
                        &desc, sizeof(desc));
    g_assert_cmphex(be16_to_cpu(desc.bcd_unipro_version), ==,
                    gear == 5 ? 0x200 : 0x180);
    g_assert_cmphex(be16_to_cpu(desc.bcd_mphy_version), ==,
                    gear == 5 ? 0x500 : 0x410);
    for (size_t i = 0; i < ARRAY_SIZE(get); i++) {
        g_assert_cmpuint(zena_ufs_uic(q, get[i], UFS_ATTR_PA_MAXRXHSGEAR, 0),
                         ==, 0);
        g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, gear);
        g_assert_cmpuint(zena_ufs_uic(q, get[i], UFS_ATTR_PA_MAXRXPWMGEAR, 0),
                         ==, 0);
        g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==,
                         gear == 5 ? 1 : 4);
    }
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_TXGEAR,
                                  gear + 1), ==,
                     UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_TXGEAR,
                                  gear), ==, 0);
    if (gear == 5) {
        g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                      UFS_ATTR_PA_PWRMODE, 0x22), ==,
                         UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE);
        g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                      UFS_ATTR_PA_TXHSADAPTTYPE, 2), ==,
                         UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE);
        g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                      UFS_ATTR_PA_TXHSADAPTTYPE, 1), ==, 0);
    }
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_RXGEAR,
                                  gear), ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                  UFS_ATTR_PA_TXTERMINATION, 1), ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET,
                                  UFS_ATTR_PA_RXTERMINATION, 1), ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_HSSERIES,
                                  2), ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x11), ==, 0);
    qtest_clock_step(q, 1000);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_PEER_GET, UFS_ATTR_PA_HSSERIES),
                     ==, 2);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_PEER_GET,
                                  UFS_ATTR_PA_RXGEAR, 0), ==, 0);
    g_assert_cmpuint(qtest_readl(q, TEST_UFS_HC + A_UCMDARG3), ==, gear);
    qtest_quit(q);
}

static void test_link_profile(gconstpointer data)
{
    check_link_profile(GPOINTER_TO_UINT(data), false);
}

static void test_hs_start(void)
{
    check_link_profile(5, true);
}

static void check_media(QTestState *q, uint32_t table, unsigned version)
{
    DeviceDescriptor dev;
    UnitDescriptor lu;
    GeometryDescriptor geo;
    unsigned geo_len = version == 0x0400 ? 0x57 : sizeof(geo);

    zena_ufs_descriptor(q, table, UFS_QUERY_DESC_IDN_DEVICE, &dev, sizeof(dev));
    g_assert_cmpuint(dev.number_lu, ==, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_VER), ==, version);
    g_assert_cmphex(be16_to_cpu(dev.spec_version), ==, version);
    zena_ufs_descriptor(q, table, UFS_QUERY_DESC_IDN_UNIT, &lu, sizeof(lu));
    g_assert_cmpuint(lu.logical_block_size, ==, 12);
    g_assert_cmpuint(be64_to_cpu(lu.logical_block_count), ==,
                     (1 << 20) / TEST_UFS_BLOCK);
    zena_ufs_descriptor(q, table, UFS_QUERY_DESC_IDN_GEOMETRY, &geo, geo_len);
    g_assert_cmphex(geo.length, ==, geo_len);
    g_assert_cmpuint(be64_to_cpu(geo.total_raw_device_capacity), ==, 2048);
}

static void check_abandoned(QTestState *q, uint32_t table)
{
    UtpTransferReqDesc tr;
    UtpUpiuRsp rsp;
    uint8_t poison[sizeof(rsp)];

    qtest_memread(q, table, &tr, sizeof(tr));
    g_assert_cmpuint(le32_to_cpu(tr.header.dword_2), ==,
                     UFS_OCS_INVALID_COMMAND_STATUS);
    qtest_memread(q, TEST_UFS_RSP(table), &rsp, sizeof(rsp));
    memset(poison, 0xcc, sizeof(poison));
    g_assert_cmpmem(&rsp, sizeof(rsp), poison, sizeof(poison));
}

static void test_utrlclr(void)
{
    QTestState *q = start("-blockdev driver=null-co,node-name=test-lu");
    UtpTransferReqDesc tr;
    uint32_t last, mask;

    qtest_irq_intercept_out_named(q, TEST_UFS_HOST, "sysbus-irq");
    zena_ufs_park_read(q);
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IS_UTRCS_MASK);
    last = FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_CAP), CAP, NUTRS);
    g_assert_cmpuint(last, >, 0);
    mask = 1u << last;
    qtest_memread(q, TEST_UFS_TABLE, &tr, sizeof(tr));
    qtest_memwrite(q, TEST_UFS_TABLE + last * sizeof(tr), &tr, sizeof(tr));
    qtest_writel(q, TEST_UFS_HC + A_UTRLDBR, mask);
    qtest_writel(q, TEST_UFS_HC + A_UTRLCLR, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, mask | 1);
    qtest_writel(q, TEST_UFS_HC + A_UTRLCLR, ~mask);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    qtest_writel(q, TEST_UFS_HC + A_UTRLCLR, ~1u);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    qtest_clock_step(q, 1000);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    check_abandoned(q, TEST_UFS_TABLE);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST), ==, 0xcd);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    qtest_quit(q);
}

static void test_system_bus_error(void)
{
    QTestState *q = start("-blockdev driver=null-co,node-name=test-lu");

    qtest_irq_intercept_out_named(q, TEST_UFS_HOST, "sysbus-irq");
    zena_ufs_enable(q, TEST_UFS_TABLE);
    /* The request list is temporarily outside the AP's populated memory. */
    qtest_writel(q, TEST_UFS_HC + A_UTRLBAU, 0x1000);
    qtest_writel(q, TEST_UFS_HC + A_UTRLDBR, 1);
    qtest_clock_step(q, 1000);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, R_IS_SBFES_MASK);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IE_SBFEE_MASK);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, TEST_UFS_HC + A_IS, R_IS_SBFES_MASK);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, TEST_UFS_HC + A_UTRLCLR, ~1u);
    qtest_writel(q, TEST_UFS_HC + A_UTRLBAU, 0);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    qtest_quit(q);
}

static uint64_t writes(QTestState *q)
{
    QDict *reply = qtest_qmp(q, "{'execute':'query-blockstats'}");
    QList *backends = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    uint64_t count = UINT64_MAX;

    QLIST_FOREACH_ENTRY(backends, entry) {
        QDict *backend = qobject_to(QDict, entry->value);

        if (!g_strcmp0(qdict_get_try_str(backend, "node-name"), "test-lu")) {
            count = qdict_get_int(qdict_get_qdict(backend, "stats"),
                                  "wr_operations");
            break;
        }
    }
    qobject_unref(reply);
    g_assert_cmpuint(count, !=, UINT64_MAX);
    return count;
}

static void test_data(gconstpointer data)
{
    unsigned version = GPOINTER_TO_UINT(data);
    /* Group 1 NS, View 1 GICD_ISPENDR9 for SPI 284 / INTID 316. */
    const uint32_t gic_pend = 0x20800224, gic_group = 0x200000a4;
    const uint32_t irq_bit = 1U << 28;
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("qtest-ufs-link.XXXXXX", &path, NULL);
    g_autofree char *backend =
        g_strdup_printf("%s -blockdev driver=file,node-name=src,filename=%s "
                        "-blockdev driver=raw,node-name=test-lu,file=src",
                        version == 0x0400 ?
                        "-global sysbus-ufs.spec-version=0x0400" : "", path);
    uint8_t pattern[TEST_UFS_BLOCK], actual[TEST_UFS_BLOCK];
    uint64_t count;
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 1 << 20), ==, 0);
    q = start(backend);
    qtest_writel(q, gic_group, qtest_readl(q, gic_group) | irq_bit);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IS_UTRCS_MASK);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    check_media(q, TEST_UFS_TABLE, version);
    for (int i = 0; i < TEST_UFS_BLOCK; i++) {
        pattern[i] = (i >> 8) ^ i;
    }
    qtest_memwrite(q, TEST_UFS_SRC, pattern, TEST_UFS_BLOCK);
    qtest_memset(q, TEST_UFS_DST - 1, 0xc7, TEST_UFS_BLOCK + 2);
    count = writes(q);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    zena_ufs_submit(q, TEST_UFS_TABLE, WRITE_10, TEST_UFS_SRC);
    qtest_clock_step(q, 10000);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UTRCS_MASK, ==,
                    0);
    g_assert_cmpuint(writes(q), ==, count);
    g_assert_cmphex(qtest_readl(q, gic_pend) & irq_bit, ==, 0);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    g_assert_cmpuint(writes(q), ==, count + 1);
    g_assert_cmphex(qtest_readl(q, gic_pend) & irq_bit, ==, irq_bit);
    qtest_writel(q, TEST_UFS_HC + A_IS, R_IS_UTRCS_MASK);
    g_assert_cmphex(qtest_readl(q, gic_pend) & irq_bit, ==, 0);
    zena_ufs_submit(q, TEST_UFS_TABLE, SYNCHRONIZE_CACHE, 0);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, actual, TEST_UFS_BLOCK);
    g_assert_cmpmem(actual, TEST_UFS_BLOCK, pattern, TEST_UFS_BLOCK);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST - 1), ==, 0xc7);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST + TEST_UFS_BLOCK), ==, 0xc7);

    /* Reset with a live tag, then reuse that tag with a different DMA list. */
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    qtest_memset(q, TEST_UFS_DST, 0x67, TEST_UFS_BLOCK);
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_HCE), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, 0);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE + 0x10000);
    zena_ufs_ready(q, TEST_UFS_TABLE + 0x10000);
    check_media(q, TEST_UFS_TABLE + 0x10000, version);
    zena_ufs_submit(q, TEST_UFS_TABLE + 0x10000, READ_10,
                    TEST_UFS_DST + 0x10000);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE + 0x10000), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST + 0x10000, actual, TEST_UFS_BLOCK);
    g_assert_cmpmem(actual, TEST_UFS_BLOCK, pattern, TEST_UFS_BLOCK);
    check_abandoned(q, TEST_UFS_TABLE);
    qtest_memread(q, TEST_UFS_DST, actual, sizeof(actual));
    memset(pattern, 0x67, sizeof(pattern));
    g_assert_cmpmem(actual, sizeof(actual), pattern, sizeof(pattern));
    qtest_quit(q);
    close(fd);
    unlink(path);
}

static void test_reset_inflight(gconstpointer data)
{
    bool ap_reset = GPOINTER_TO_INT(data);
    QTestState *q =
        start("-drive if=none,id=test-lu,format=raw,file.driver=blkdebug,"
              "file.image.driver=null-co,file.image.read-zeroes=on,"
              "file.image.latency-ns=500000000");
    uint8_t expected[TEST_UFS_BLOCK], actual[TEST_UFS_BLOCK];

    qtest_irq_intercept_out_named(q, TEST_UFS_HOST, "sysbus-irq");
    zena_ufs_enable(q, TEST_UFS_TABLE);
    zena_ufs_ready(q, TEST_UFS_TABLE);
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IS_UTRCS_MASK);
    qtest_memset(q, TEST_UFS_DST - 1, 0x6b, TEST_UFS_BLOCK + 2);
    qtest_qmp_assert_success(q, "{'execute':'x-qemu-io',"
                                "'arguments':{'device':'test-lu',"
                                "'command':'break read_aio inflight'}}");
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, TEST_UFS_DST);
    qtest_qmp_assert_success(q, "{'execute':'x-qemu-io',"
                                "'arguments':{'device':'test-lu',"
                                "'command':'wait_break inflight'}}");
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==,
                     UFS_UIC_CMD_RESULT_BUSY);
    g_assert_cmpuint(
        FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_HCS), HCS, UPMCRS), ==,
        UFS_PWR_BUSY);
    g_assert_true(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UHES_MASK);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST), ==, 0x6b);
    qtest_qmp_assert_success(
        q, "{'execute':'x-qemu-io','arguments':{"
           "'device':'test-lu','command':'resume inflight'}}");
    /* null-co writes the guest SG, then holds completion for its latency. */
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    if (ap_reset) {
        qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    } else {
        qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    }
    qtest_clock_step(q, 10000);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLCNR), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    check_abandoned(q, TEST_UFS_TABLE);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST - 1), ==, 0x6b);
    g_assert_cmphex(qtest_readb(q, TEST_UFS_DST + TEST_UFS_BLOCK), ==, 0x6b);
    /* The in-flight read may have written its data before reset completed. */
    qtest_memset(q, TEST_UFS_DST, 0x6b, TEST_UFS_BLOCK);
    if (ap_reset) {
        qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    }
    zena_ufs_enable(q, TEST_UFS_TABLE + 0x10000);
    zena_ufs_ready(q, TEST_UFS_TABLE + 0x10000);
    qtest_memset(q, TEST_UFS_DST + 0x10000, 0xd3, TEST_UFS_BLOCK);
    zena_ufs_submit(q, TEST_UFS_TABLE + 0x10000, READ_10,
                    TEST_UFS_DST + 0x10000);
    g_assert_cmpuint(zena_ufs_complete(q, TEST_UFS_TABLE + 0x10000), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST + 0x10000, actual, TEST_UFS_BLOCK);
    memset(expected, 0, sizeof(expected));
    g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
    qtest_memread(q, TEST_UFS_DST, actual, TEST_UFS_BLOCK);
    memset(expected, 0x6b, TEST_UFS_BLOCK);
    g_assert_cmpmem(actual, TEST_UFS_BLOCK, expected, TEST_UFS_BLOCK);
    check_abandoned(q, TEST_UFS_TABLE);
    qtest_quit(q);
}

typedef struct TestUfsQueue {
    uint32_t cfg, sq, cq, irq;
    uint32_t sq_addr, cq_addr, cmd_addr;
} TestUfsQueue;

#define MCQ_ENTRIES 4

static TestUfsQueue mcq_init(QTestState *q, unsigned id)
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
                 (MCQ_ENTRIES * sizeof(UfsCqEntry) / 4 - 1));
    qtest_writel(q, cfg + A_SQLBA, queue.sq_addr);
    qtest_writel(q, cfg + A_SQATTR, R_SQATTR_SQEN_MASK |
                 (id << R_SQATTR_CQID_SHIFT) |
                 (MCQ_ENTRIES * sizeof(UfsSqEntry) / 4 - 1));
    return queue;
}

static void mcq_submit(QTestState *q, TestUfsQueue *queue, uint8_t type,
                       uint8_t tag)
{
    UtpUpiuReq req = { .header.trans_type = type, .header.task_tag = tag };
    UfsSqEntry desc = {};
    uint32_t tail = qtest_readl(q, queue->sq + offsetof(UfsMcqSqReg, tp));

    /* A zero-filled CDB is TEST UNIT READY for the COMMAND transaction. */
    desc.header.dword_0 = cpu_to_le32(1U << 28 | UFS_UTP_REQ_DESC_INT_CMD);
    desc.header.dword_2 = cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
    desc.command_desc_base_addr_lo = cpu_to_le32(queue->cmd_addr);
    desc.response_upiu_offset = cpu_to_le16(0x400 / 4);
    desc.response_upiu_length = cpu_to_le16(0x400 / 4);
    qtest_memwrite(q, queue->cmd_addr, &req, sizeof(req));
    qtest_memset(q, queue->cmd_addr + 0x400, 0xcc, sizeof(UtpUpiuRsp));
    qtest_memwrite(q, queue->sq_addr + tail, &desc, sizeof(desc));
    tail = (tail + sizeof(desc)) % (MCQ_ENTRIES * sizeof(desc));
    qtest_writel(q, queue->sq + offsetof(UfsMcqSqReg, tp), tail);
    qtest_clock_step(q, 1000);
}

static void mcq_consume(QTestState *q, TestUfsQueue *queue, uint8_t tag,
                        uint8_t status)
{
    uint32_t head = qtest_readl(q, queue->cq);
    uint32_t tail = qtest_readl(q, queue->cq + offsetof(UfsMcqCqReg, tp));
    UfsCqEntry cqe;

    g_assert_cmpuint(tail, ==,
                     (head + sizeof(cqe)) % (MCQ_ENTRIES * sizeof(cqe)));
    qtest_memread(q, queue->cq_addr + head, &cqe, sizeof(cqe));
    g_assert_cmpuint(cqe.task_tag, ==, tag);
    g_assert_cmpuint(cqe.lun, ==, 0);
    g_assert_cmpuint(cqe.status, ==, status);
    qtest_writel(q, queue->cq, tail);
}

static void test_mcq_link_reset(void)
{
    QTestState *q = start("-global sysbus-ufs.mcq=on "
                          "-global sysbus-ufs.x-fault-inject-tag=7 "
                          "-blockdev driver=null-co,node-name=test-lu");
    TestUfsQueue a, b;
    uint32_t cap, cqie = offsetof(UfsMcqCqIntReg, ie);

    qtest_irq_intercept_out_named(q, TEST_UFS_HOST, "sysbus-irq");
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_true(qtest_readl(q, TEST_UFS_HC + A_CAP) & R_CAP_MCQS_MASK);
    cap = qtest_readl(q, TEST_UFS_HC + A_MCQCAP);
    g_assert_cmpuint(FIELD_EX32(cap, MCQCAP, MAXQ), ==, 1);
    a = mcq_init(q, 0);
    b = mcq_init(q, 1);
    qtest_writel(q, TEST_UFS_HC + A_CONFIG, R_CONFIG_QT_MASK);
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IS_CQES_MASK);
    qtest_writel(q, a.irq + cqie, R_CQIS_TEPS_MASK);

    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    mcq_submit(q, &a, UFS_UPIU_TRANSACTION_NOP_OUT, 0x12);
    mcq_submit(q, &b, UFS_UPIU_TRANSACTION_NOP_OUT, 0x34);
    g_assert_cmphex(qtest_readl(q, a.sq), ==, 0);
    g_assert_cmphex(qtest_readl(q, b.sq), ==, 0);
    g_assert_cmphex(qtest_readb(q, b.cmd_addr + 0x400), ==, 0xcc);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_EXIT, 0, 0), ==, 0);
    qtest_clock_step(q, 1000);
    mcq_consume(q, &a, 0x12, UFS_OCS_SUCCESS);
    mcq_consume(q, &b, 0x34, UFS_OCS_SUCCESS);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, a.irq, R_CQIS_TEPS_MASK);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmphex(qtest_readl(q, b.irq), ==, R_CQIS_TEPS_MASK);
    qtest_writel(q, b.irq + cqie, R_CQIS_TEPS_MASK);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, b.irq, R_CQIS_TEPS_MASK);

    mcq_submit(q, &a, UFS_UPIU_TRANSACTION_COMMAND, 7);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x22), ==, UFS_UIC_CMD_RESULT_BUSY);
    g_assert_cmpuint(FIELD_EX32(qtest_readl(q, TEST_UFS_HC + A_HCS),
                                HCS, UPMCRS), ==, UFS_PWR_BUSY);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                     0x55);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==,
                     UFS_UIC_CMD_RESULT_BUSY);
    qtest_writel(q, a.sq + A_SQRTC, R_SQRTC_STOP_MASK);
    qtest_writel(q, a.sq + A_SQCTI, 7);
    qtest_writel(q, a.sq + A_SQRTC, R_SQRTC_STOP_MASK | R_SQRTC_ICU_MASK);
    mcq_consume(q, &a, 7, UFS_OCS_ABORTED);
    qtest_writel(q, a.irq, R_CQIS_TEPS_MASK);
    qtest_writel(q, a.sq + A_SQRTC, 0);

    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    mcq_submit(q, &b, UFS_UPIU_TRANSACTION_NOP_OUT, 0x34);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_MCQCAP), ==, cap);
    g_assert_cmphex(qtest_readl(q, b.cfg + A_SQATTR), ==, 0);
    g_assert_cmphex(qtest_readl(q, b.cq + offsetof(UfsMcqCqReg, tp)), ==, 0);
    g_assert_cmphex(qtest_readb(q, b.cmd_addr + 0x400), ==, 0xcc);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    b = mcq_init(q, 1);
    qtest_writel(q, TEST_UFS_HC + A_CONFIG, R_CONFIG_QT_MASK);
    mcq_submit(q, &b, UFS_UPIU_TRANSACTION_NOP_OUT, 0x34);
    mcq_consume(q, &b, 0x34, UFS_OCS_SUCCESS);

    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x22), ==, 0);
    mcq_submit(q, &b, UFS_UPIU_TRANSACTION_NOP_OUT, 0x56);
    mcq_consume(q, &b, 0x56, UFS_OCS_SUCCESS);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                     0x22);
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_SET, UFS_ATTR_PA_PWRMODE,
                                  0x22), ==, 0);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 1);
    qtest_clock_step(q, 1000);
    g_assert_false(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UPMS_MASK);
    qtest_set_irq_in(q, TEST_UFS_HOST, "ap-reset", 0, 0);
    zena_ufs_enable(q, TEST_UFS_TABLE);
    g_assert_cmpuint(pa_get(q, UFS_UIC_CMD_DME_GET, UFS_ATTR_PA_PWRMODE), ==,
                     0x55);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena-ufs/dme-power-mode", test_dme);
    qtest_add_func("/zena-ufs/unipro20-hs-lss", test_hs_start);
    qtest_add_data_func("/zena-ufs/unipro20-g5", GUINT_TO_POINTER(5),
                        test_link_profile);
    qtest_add_data_func("/zena-ufs/unipro18-g4", GUINT_TO_POINTER(4),
                        test_link_profile);
    qtest_add_data_func("/zena-ufs/hibern8-data-reset",
                        GUINT_TO_POINTER(0x0410), test_data);
    qtest_add_data_func("/zena-ufs/hibern8-data-reset-4.0",
                        GUINT_TO_POINTER(0x0400), test_data);
    qtest_add_func("/zena-ufs/utrlclr", test_utrlclr);
    qtest_add_func("/zena-ufs/system-bus-error", test_system_bus_error);
    qtest_add_func("/zena-ufs/mcq-link-reset", test_mcq_link_reset);
    qtest_add_data_func("/zena-ufs/hce-reset-backend-inflight",
                        GINT_TO_POINTER(false), test_reset_inflight);
    qtest_add_data_func("/zena-ufs/ap-reset-backend-inflight",
                        GINT_TO_POINTER(true), test_reset_inflight);
    return g_test_run();
}
