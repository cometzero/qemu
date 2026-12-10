/*
 * Zena CSS multi-domain topology and CLI contracts.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <libfdt.h>
#include "block/ufs.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "scsi/constants.h"
#include "zena-ufs-test-utils.h"

static uint64_t get_uint(QTestState *qts, const char *path,
                         const char *property)
{
    QDict *reply = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                            "'path':%s,'property':%s}}", path, property);
    uint64_t value = qdict_get_int(reply, "return");

    qobject_unref(reply);
    return value;
}

static void test_topology(gconstpointer opaque)
{
    unsigned ncpu = GPOINTER_TO_UINT(opaque);
    unsigned nap = ncpu - 6;
    QTestState *qts = qtest_initf("-M zena-css-full -smp %u -nodefaults", ncpu);
    QDict *reply = qtest_qmp(qts, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    uint32_t seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, ncpu);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        const char *path = qdict_get_str(cpu, "qom-path");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        unsigned cluster, core;
        QDict *mt = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                              "'path':%s,'property':'mp-is-mt'}}", path);

        g_assert_cmpint(qdict_get_bool(mt, "return"), ==, i < nap);
        qobject_unref(mt);

        g_assert_cmpuint(i, <, ncpu);
        g_assert_cmphex(seen & (1U << i), ==, 0);
        seen |= 1U << i;
        if (i < nap) {
            cluster = i / 4;
            core = i % 4;
            g_assert_true(g_str_has_prefix(path, "/machine/ap/cluster"));
            g_assert_cmphex(get_uint(qts, path, "mp-affinity"), ==,
                            (cluster << 16) | (core << 8));
        } else if (i < nap + 5) {
            unsigned si = i - nap;

            cluster = nap / 4 + (si != 0);
            core = si ? si - 1 : 0;
            g_assert_true(g_str_has_prefix(path, "/machine/si/cluster"));
            g_assert_cmphex(get_uint(qts, path, "mp-affinity"), ==,
                            si ? 0x10000 + (core << 8) : 0);
        } else {
            cluster = nap / 4 + 2;
            core = 0;
            g_assert_true(g_str_has_prefix(path, "/machine/rse/cluster/"));
            g_assert_cmphex(get_uint(qts, path, "init-svtor"), ==, 0x31000000);
        }
        g_assert_cmpuint(qdict_get_int(props, "cluster-id"), ==, cluster);
        g_assert_cmpuint(qdict_get_int(props, "core-id"), ==, core);
    }
    g_assert_cmphex(seen, ==, (1U << ncpu) - 1);
    qobject_unref(reply);

    g_assert_cmpuint(get_uint(qts, "/machine/ap/gic", "first-cpu-index"),
                     ==, 0);
    g_assert_cmpuint(get_uint(qts, "/machine/ap/gic", "num-cpu"), ==, nap);
    g_assert_cmpuint(get_uint(qts, "/machine/si/gic", "first-cpu-index"), ==,
                     nap);
    g_assert_cmpuint(get_uint(qts, "/machine/si/gic", "num-cpu"), ==, 5);

    /* Direct boot retains the firmware-equivalent GIC and RN344 setup. */
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x37);
    g_assert_cmphex(qtest_readl(qts, 0x2000f608), ==, 0x55555555);
    g_assert_cmphex(qtest_readq(qts, 0x10ae01100ULL) & 3, ==, 3);

    /* The AP sees its RoS devices, not the overlapping SI GIC or RSE TCM. */
    g_assert_cmphex(qtest_readl(qts, 0x30020000), ==, 0x74726976);
    g_assert_cmphex(qtest_readl(qts, 0x300d0fe0), ==, 0x31);
    qtest_writeq(qts, 0x80000000, UINT64_C(0x0123456789abcdef));
    g_assert_cmphex(qtest_readq(qts, 0x80000000), ==,
                    UINT64_C(0x0123456789abcdef));
    for (unsigned i = 0; i < nap; i++) {
        uint64_t typer = qtest_readq(qts, 0x20880008 + i * 0x40000);

        g_assert_cmphex(typer >> 32, ==, ((i / 4) << 16) | ((i % 4) << 8));
        g_assert_cmpuint(!!(typer & (1U << 4)), ==, 1);
        g_assert_cmpuint(!!(qtest_readq(qts, 0x20080008 + i * 0x40000) &
                            (1U << 4)), ==, i == nap - 1);
    }
    qtest_quit(qts);
}

/* Debug accesses use unspecified attributes, not CPU security transactions. */
static void test_ap_sbist(gconstpointer opaque)
{
    unsigned ncpu = GPOINTER_TO_UINT(opaque);
    unsigned nap = ncpu - 6;
    QTestState *q = qtest_initf("-M zena-css-full,boot-mode=rse-rom "
                               "-smp %u -nodefaults", ncpu);

    for (unsigned i = 0; i < nap; i++) {
        uint64_t base = UINT64_C(0x140100000) + (i / 4) * 0x4000000 +
                        (i % 4) * 0x10000;

        /* FVP cold-reset values; only the five observed 64-bit words exist. */
        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
        g_assert_cmphex(qtest_readq(q, base + 8), ==, 0);
        g_assert_cmphex(qtest_readq(q, base + 16), ==, 0);
        g_assert_cmphex(qtest_readq(q, base + 24), ==, 0x41000000);
        g_assert_cmphex(qtest_readq(q, base + 32), ==, 0);

        /* Narrow, unaligned and unsupported commands cannot arm a fault. */
        qtest_writel(q, base, 4);
        qtest_writeq(q, base + 1, 4);
        qtest_writeq(q, base, 1);
        qtest_writeq(q, base + 8, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
        g_assert_cmphex(qtest_readq(q, base + 8), ==, 0);

        qtest_writeq(q, base, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
        qtest_writeq(q, base, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
        qtest_writeq(q, base, 0); /* No invented clear operation. */
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
    }
    qtest_system_reset(q);
    for (unsigned i = 0; i < nap; i++) {
        uint64_t base = UINT64_C(0x140100000) + (i / 4) * 0x4000000 +
                        (i % 4) * 0x10000;

        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
    }
    qtest_quit(q);
}

/* HMP selects a CPU address space; these are debug, not security accesses. */
static uint32_t cpu_read(QTestState *q, unsigned cpu, uint64_t addr)
{
    g_autofree char *command = g_strdup_printf("xp /1wx 0x%" PRIx64, addr);
    QDict *reply = qtest_qmp(q,
        "{'execute':'human-monitor-command','arguments':{"
        "'command-line':%s,'cpu-index':%u}}", command, cpu);
    const char *text = qdict_get_str(reply, "return");
    const char *value = strchr(text, ':');
    uint32_t result;

    g_assert_nonnull(value);
    g_assert_null(strstr(value, "Cannot"));
    result = g_ascii_strtoull(value + 1, NULL, 0);
    qobject_unref(reply);
    return result;
}

static uint32_t si_read(QTestState *q, uint64_t addr)
{
    return cpu_read(q, 4, addr);
}

static void test_ap_ufs_topology(gconstpointer opaque)
{
    bool enabled = GPOINTER_TO_UINT(opaque);
    const char *options = enabled ? ",ap-ufs=on" : "";
    const char *lun = enabled ? "-device ufs-lu,id=lu0,bus=ufs0,drive=data,"
                                "lun=0" : "";
    QTestState *q = qtest_initf("-M zena-css-full%s -smp 10 -nodefaults "
                                "-blockdev driver=null-co,node-name=data,"
                                "size=16777216 %s", options, lun);
    g_autofree char *path = NULL;
    g_autofree char *dt = NULL;
    int fd = g_file_open_tmp("zena-ap-ufs-XXXXXX", &path, NULL);
    gsize size;
    int node;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qtest_qmp_assert_success(q, "{'execute':'dumpdtb','arguments':{"
                             "'filename':%s}}", path);
    g_assert_true(g_file_get_contents(path, &dt, &size, NULL));
    unlink(path);
    g_assert_cmpint(fdt_check_full(dt, size), ==, 0);
    node = fdt_node_offset_by_compatible(dt, -1, "qemu,ufs-hci");
    g_assert_cmpint(qtest_qom_get_bool(q, "/machine", "ap-ufs"), ==, enabled);
    if (enabled) {
        const fdt32_t *reg, *irq, *lanes;
        int len;

        g_assert_cmpint(node, >=, 0);
        g_assert_cmpint(node, ==, fdt_path_offset(dt, "/ufs@9000000"));
        g_assert_cmpint(fdt_node_offset_by_compatible(dt, node, "qemu,ufs-hci"),
                        ==, -FDT_ERR_NOTFOUND);
        reg = fdt_getprop(dt, node, "reg", &len);
        g_assert_cmpint(len, ==, 4 * sizeof(*reg));
        g_assert_cmphex(fdt32_to_cpu(reg[0]) | fdt32_to_cpu(reg[2]), ==, 0);
        g_assert_cmphex(fdt32_to_cpu(reg[1]), ==, TEST_UFS_HC);
        g_assert_cmphex(fdt32_to_cpu(reg[3]), ==, 0x2000);
        irq = fdt_getprop(dt, node, "interrupts", &len);
        g_assert_cmpint(len, ==, 3 * sizeof(*irq));
        g_assert_cmpuint(fdt32_to_cpu(irq[0]), ==, 0);
        g_assert_cmpuint(fdt32_to_cpu(irq[1]), ==, 284);
        g_assert_cmpuint(fdt32_to_cpu(irq[2]), ==, 4);
        lanes = fdt_getprop(dt, node, "lanes-per-direction", &len);
        g_assert_cmpint(len, ==, sizeof(*lanes));
        g_assert_cmpuint(fdt32_to_cpu(*lanes), ==, 1);
        g_assert_nonnull(fdt_getprop(dt, node, "dma-coherent", NULL));
        g_assert_null(fdt_getprop(dt, node, "iommus", NULL));
        g_assert_true(qtest_qom_get_bool(q, "/machine/ap/ufs0", "model-link"));
        g_assert_false(qtest_qom_get_bool(q, "/machine/ap/ufs0", "mcq"));
        g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_VER), ==, 0x0410);
    } else {
        QDict *err = qtest_qmp_assert_failure_ref(q,
            "{'execute':'device_add','arguments':{'driver':'ufs-lu',"
            "'bus':'ufs0','drive':'data','lun':0}}");

        g_assert_nonnull(strstr(qdict_get_str(err, "desc"), "ufs0"));
        qobject_unref(err);
        g_assert_cmpint(node, ==, -FDT_ERR_NOTFOUND);
        err = qtest_qmp_assert_failure_ref(q,
            "{'execute':'qom-set','arguments':{'path':'/machine',"
            "'property':'ap-ufs','value':true}}");
        g_assert_nonnull(strstr(qdict_get_str(err, "desc"), "initialization"));
        qobject_unref(err);
        g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_VER), ==, 0);
    }
    qtest_quit(q);
}

static void test_ap_ufs_irq(gconstpointer opaque)
{
    bool rom = GPOINTER_TO_UINT(opaque);
    const uint64_t pend = 0x20800224; /* View 1 ISPENDR9, INTID316. */
    const uint32_t bit = 1U << 28;
    const uint64_t owner = 0x2000f64c; /* Management IVIEWR19[25:24]. */
    QTestState *q = qtest_initf("-M zena-css-full,ap-ufs=on%s "
                                "-smp 10 -nodefaults",
                                rom ? ",boot-mode=rse-rom" : "");

    g_assert_cmphex((qtest_readl(q, owner) >> 24) & 3, ==, rom ? 0 : 1);
    /* Group 1 nonsecure makes the pending bit observable from the OS view. */
    qtest_writel(q, 0x200000a4, qtest_readl(q, 0x200000a4) | bit);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    qtest_clock_step(q, 1000);
    qtest_writel(q, TEST_UFS_HC + A_UICCMD, UFS_UIC_CMD_DME_LINK_STARTUP);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UCMDARG2), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UCCS_MASK,
                    ==, R_IS_UCCS_MASK);
    g_assert_cmphex(qtest_readl(q, pend) & bit, ==, 0);
    qtest_writel(q, TEST_UFS_HC + A_IE, R_IE_UCCE_MASK);
    if (rom) {
        g_assert_cmphex(qtest_readl(q, 0x20000224) & bit, ==, bit);
        g_assert_cmphex(qtest_readl(q, pend) & bit, ==, 0);
        qtest_writel(q, owner, qtest_readl(q, owner) | (1U << 24));
    }
    g_assert_cmphex(qtest_readl(q, pend) & bit, ==, bit);
    qtest_writel(q, TEST_UFS_HC + A_IS, R_IS_UCCS_MASK);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS) & R_IS_UCCS_MASK, ==, 0);
    g_assert_cmphex(qtest_readl(q, pend) & bit, ==, 0);
    qtest_writel(q, TEST_UFS_HC + A_UICCMD, UFS_UIC_CMD_DME_LINK_STARTUP);
    g_assert_cmphex(qtest_readl(q, pend) & bit, ==, bit);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_HCE), ==, 0);
    g_assert_cmphex(qtest_readl(q, pend) & bit, ==, 0);
    qtest_quit(q);
}

/* Bootstrap one secure 8 KiB ATU mapping with stores from SI CL0. */
static void add_atu_page(GString *args, unsigned index, uint64_t regs,
                         uint32_t local, uint64_t physical)
{
    uint64_t delta = (physical - local) >> 13;
    const struct {
        unsigned offset;
        uint32_t value;
    } setup[] = {
        { 0x20, local >> 13 }, { 0xa0, local >> 13 },
        { 0x120, delta }, { 0x1a0, delta >> 32 },
        { 0x220, 0x8000 }, { 4, 1 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(setup); i++) {
        g_string_append_printf(args,
            " -device loader,id=atu%u-%u,cpu-num=4,addr=0x%" PRIx64
            ",data=%u,data-len=4", index, i, regs + setup[i].offset,
            setup[i].value);
    }
}

static void rse_watchdog_local_reset(QTestState *q, unsigned watchdog)
{
    int64_t deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    unsigned syndrome = 1U << (watchdog + 1);

    qtest_set_irq_in(q, "/machine/rse/bootctrl", "watchdog-reset", watchdog, 1);
    while (cpu_read(q, 9, 0x58021100) != syndrome &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmphex(cpu_read(q, 9, 0x58021100), ==, syndrome);
    qtest_set_irq_in(q, "/machine/rse/bootctrl", "watchdog-reset", watchdog, 0);
}

static void test_ap_ufs_reset(void)
{
    g_autoptr(GString) args = g_string_new(
        "-M zena-css-full,ap-ufs=on,boot-mode=rse-rom -smp 10 -nodefaults");
    g_autofree char *media = NULL;
    g_autofree char *quoted = NULL;
    const uint32_t reset = 0x40001f00;
    const uint32_t new_table = TEST_UFS_TABLE + 0x10000;
    const uint32_t old_dst = TEST_UFS_DST + 0x10000;
    uint8_t seed[TEST_UFS_BLOCK], sentinel[TEST_UFS_BLOCK];
    uint8_t received[TEST_UFS_BLOCK];
    UtpTransferReqDesc pending, retired;
    UtpUpiuRsp old_rsp, new_rsp;
    int fd = g_file_open_tmp("zena-ap-ufs-reset-XXXXXX", &media, NULL);
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 1 << 20), ==, 0);
    close(fd);
    quoted = g_shell_quote(media);
    g_string_append_printf(args,
        " -drive if=none,id=data,format=raw,file=%s"
        " -device ufs-lu,bus=ufs0,drive=data,lun=0", quoted);
    /*
     * QTest writes in the AP address space. SI configures its own ATU to
     * access the AP ATU control page and maps a test view of the secure SMD
     * register through that AP ATU. Restore the SI window to the SCP's
     * normal address, where its last loader writes the reset register.
     */
    add_atu_page(args, 0, 0x31000000, 0xd0000000, 0x20000d0080000ULL);
    add_atu_page(args, 1, 0xd0000000, 0x40000000, 0x20000d801e000ULL);
    add_atu_page(args, 2, 0x31000000, 0xd001e000, 0x20000d801e000ULL);
    g_string_append(args, " -device loader,id=scp-assert,cpu-num=4,"
                    "addr=0xd001ff00,data=1,data-len=4");
    q = qtest_init(args->str);
    /* Generic loader transactions must follow both ATUs' reset callbacks. */
    for (unsigned atu = 0; atu < 3; atu++) {
        for (unsigned reg = 0; reg < 6; reg++) {
            g_autofree char *path = g_strdup_printf(
                "/machine/peripheral/atu%u-%u", atu, reg);

            qtest_qom_set_bool(q, path, "realized", false);
            qtest_qom_set_bool(q, path, "realized", true);
        }
    }
    qtest_qom_set_bool(q, "/machine/peripheral/scp-assert", "realized", false);
    qtest_qom_set_bool(q, "/machine/peripheral/scp-assert", "realized", true);
    qtest_system_reset(q);
    g_assert_cmphex(si_read(q, 0xd001ff00), ==, 1);
    g_assert_cmphex(qtest_readl(q, reset), ==, 1);
    qtest_qom_set_bool(q, "/machine/peripheral/scp-assert", "realized", false);
    qtest_writel(q, reset, 0);
    g_assert_cmphex(si_read(q, 0xd001ff00), ==, 0);
    zena_ufs_park_read(q);

    /* Power up AP1 through the real CUB (its CPU reset is local). */
    qtest_writel(q, 0x141050060, 0xba);
    qtest_writel(q, 0x141030000, 0x70008);
    qtest_writel(q, 0x141050060, 0xba);
    qtest_writel(q, 0x141180000, 8);
    g_assert_cmphex(qtest_readl(q, 0x141180008) & 0xf, ==, 8);
    rse_watchdog_local_reset(q, 1);
    zena_ufs_finish_read(q);

    /* The same live tag is discarded when the AP domain itself is reset. */
    qtest_memread(q, TEST_UFS_DST, seed, sizeof(seed));
    memset(sentinel, 0x5a, sizeof(sentinel));
    qtest_memwrite(q, old_dst, sentinel, sizeof(sentinel));
    g_assert_cmpuint(zena_ufs_uic(q, UFS_UIC_CMD_DME_HIBER_ENTER, 0, 0), ==, 0);
    zena_ufs_submit(q, TEST_UFS_TABLE, READ_10, old_dst);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 1);
    qtest_memread(q, TEST_UFS_TABLE, &pending, sizeof(pending));
    qtest_memread(q, TEST_UFS_RSP(TEST_UFS_TABLE), &old_rsp, sizeof(old_rsp));
    qtest_writel(q, reset, 1);
    g_assert_cmphex(si_read(q, 0xd001ff00), ==, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_HCE), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_UTRLDBR), ==, 0);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_IS), ==, 0);
    rse_watchdog_local_reset(q, 2);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    g_assert_cmphex(qtest_readl(q, reset), ==, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_HCE), ==, 0);
    qtest_writel(q, reset, 0);
    g_assert_cmphex(qtest_readl(q, reset), ==, 0);
    zena_ufs_enable(q, new_table);
    zena_ufs_ready(q, new_table);
    qtest_memset(q, TEST_UFS_DST, 0xac, sizeof(received));
    zena_ufs_submit(q, new_table, READ_10, TEST_UFS_DST);
    g_assert_cmpuint(zena_ufs_complete(q, new_table), ==, GOOD);
    qtest_memread(q, TEST_UFS_DST, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), seed, sizeof(seed));
    qtest_memread(q, old_dst, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), sentinel, sizeof(sentinel));
    qtest_memread(q, TEST_UFS_TABLE, &retired, sizeof(retired));
    g_assert_cmpmem(&retired, sizeof(retired), &pending, sizeof(pending));
    qtest_memread(q, TEST_UFS_RSP(TEST_UFS_TABLE), &new_rsp, sizeof(new_rsp));
    g_assert_cmpmem(&new_rsp, sizeof(new_rsp), &old_rsp, sizeof(old_rsp));

    qtest_writel(q, reset, 1);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, reset), ==, 0);
    qtest_writel(q, TEST_UFS_HC + A_HCE, 1);
    g_assert_cmphex(qtest_readl(q, TEST_UFS_HC + A_HCE), ==, 1);
    qtest_quit(q);
    unlink(media);
}

static void ap_fmu_write(QTestState *q, unsigned offset, uint32_t value)
{
    const uint64_t base = UINT64_C(0x20000d2500000);

    qtest_writel(q, base + 0xf20, 0xbe);
    qtest_writel(q, base + offset, value);
}

/* FMU1 ERR<n>IMPDEF[23:16] counts rising edges on this record input. */
static unsigned fmu1_event_count(QTestState *q, unsigned record)
{
    return (si_read(q, 0x2a528000 + 8 * record) >> 16) & 0xff;
}

static void test_ap_gic_fmu(void)
{
    const uint64_t base = UINT64_C(0x20000d2500000);
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                              "-smp 10 -nodefaults");

    g_assert_cmphex(qtest_readl(q, base + 0xe10), ==, 0x49a0043b);
    g_assert_cmphex(qtest_readl(q, base + 0xfc8), ==, 12);
    for (unsigned n = 0; n < 12; n++) {
        g_assert_cmphex(qtest_readl(q, base + n * 64), ==,
                        n & 1 ? 0x22 : 0x800002);
        g_assert_cmphex(qtest_readl(q, base + n * 64 + 4), ==, 0);
    }
    for (unsigned irq = 0; irq < 2; irq++) {
        unsigned status = irq * 64 + 0x10;
        unsigned parent = 78 - irq;

        /* Explicit SMCR avoids relying on FVP's different SM24 default. */
        ap_fmu_write(q, 0xf08, 0x100 | !irq);
        ap_fmu_write(q, 0xf04, 0x100);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0);
        ap_fmu_write(q, irq * 64 + 8, irq ? 7 : 0x2003);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 1);
        g_assert_cmpuint(fmu1_event_count(q, 155 - parent), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0x60001001);
        g_assert_cmphex(si_read(q, 0x2a520010 + (155 - parent) * 64), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a510050), ==, 0x60001001);
        /* Both inputs are NC at FMU1; GICT's independent RAS SPIs stay low. */
        g_assert_cmphex(si_read(q, 0x30000210) & 3, ==, 2);
        g_assert_cmphex(si_read(q, 0x30000228) & (3U << 28), ==, 0);
        ap_fmu_write(q, irq * 64 + 8, 3);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 1);
        ap_fmu_write(q, status, 0x60000000);
        g_assert_cmphex(qtest_readl(q, base + status), ==, 1);
        ap_fmu_write(q, irq * 64 + 8, irq ? 7 : 0x2003);
        ap_fmu_write(q, 0xf04, 0x100);
        /* The second rising edge requires the previous level to clear. */
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 2);
        qtest_system_reset(q);
        g_assert_cmpuint(fmu1_event_count(q, 78), ==, 0);
        g_assert_cmpuint(fmu1_event_count(q, 77), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a510050), ==, 0);
    }
    qtest_quit(q);
}

static void test_rom_mhu(void)
{
    static const struct {
        uint32_t tx, rx, doorbells;
    } links[] = {
        { 0x3b000000, 0x38040000, 32 },
        { 0x38000000, 0x3b040000, 32 },
        { 0x3b080000, 0x380c0000, 32 },
        { 0x38080000, 0x3b0c0000, 32 },
        { 0x3b380000, 0x383c0000, 32 },
        { 0x38380000, 0x3b3c0000, 32 },
        { 0x3b100000, 0x39040000, 32 },
        { 0x39000000, 0x3b140000, 32 },
        { 0x38200000, 0x39240000, 8 },
        { 0x39200000, 0x38240000, 8 },
    };
    static const char *loaders[] = { "mhu-ctrl", "mhu-push", "mhu-full" };

    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        uint32_t tx = links[i].tx, rx = links[i].rx;
        QTestState *q = qtest_initf(
            "-M zena-css-full,boot-mode=rse-rom -smp 10 -nodefaults "
            "-device loader,id=mhu-ctrl,addr=0x%x,data=5,data-len=4,cpu-num=4 "
            "-device loader,id=mhu-push,addr=0x%x,data=0x12345678,"
            "data-len=4,cpu-num=4 "
            "-device loader,id=mhu-full,addr=0x%x,data=0xaabbccdd,"
            "data-len=4,cpu-num=4", rx + 0x2020, tx + 0x2000, tx + 0x2000);

        for (unsigned side = 0; side < 2; side++) {
            uint32_t base = side ? rx : tx;

            g_assert_cmphex(si_read(q, base + 0x10), ==, 0x111);
            g_assert_cmphex(si_read(q, base + 0x20), ==, links[i].doorbells - 1);
            /* TRM encoding of observed FIFO1/depth4, not FVP's 0x40401. */
            g_assert_cmphex(si_read(q, base + 0x30), ==, 0x30400);
            g_assert_cmphex(si_read(q, base + 0x40), ==, 0x04000000);
            g_assert_cmphex(si_read(q, base + 0x144), ==, 0);
            g_assert_cmphex(si_read(q, base + 0x2064), ==, 0);
        }
        /* Run the SI-AS loader transactions after the device reset callback. */
        for (unsigned j = 0; j < ARRAY_SIZE(loaders); j++) {
            g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                    loaders[j]);

            qtest_qom_set_bool(q, path, "realized", false);
            qtest_qom_set_bool(q, path, "realized", true);
        }
        qtest_system_reset(q);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 0x10000);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 4);
        g_assert_cmphex(si_read(q, rx + 0x2000), ==, 0x12345678);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 0);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 0x10004);
        for (unsigned j = 0; j < ARRAY_SIZE(loaders); j++) {
            g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                    loaders[j]);

            qtest_qom_set_bool(q, path, "realized", false);
        }
        qtest_system_reset(q);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 4);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 0);
        g_assert_cmpuint(get_uint(q, "/machine/rse-to-ap-secure",
                                  "num-fifo-channels"), ==, 1);
        g_assert_cmpuint(get_uint(q, "/machine/ap-to-rse-secure",
                                  "num-fast-channels"), ==, 1);
        qtest_quit(q);
    }
}

static void test_rom_systop_ppu(void)
{
    const uint32_t window = 0x70000000, regs = 0x50150000;
    const uint64_t delta = (0x400002a600000ULL - window) >> 13;
    /* Stock RSE BL2 programs region 10 before touching the SI SYSTOP PPU. */
    const struct {
        uint32_t address;
        uint32_t value;
    } stores[] = {
        { regs + 0x048, window >> 13 },
        { regs + 0x0c8, (window + 0xffff) >> 13 },
        { regs + 0x148, (uint32_t)delta },
        { regs + 0x1c8, delta >> 32 },
        { regs + 0x248, 0xaaaa }, /* Secure unprivileged output */
        { regs + 4, 1U << 10 },
        { window, 5 },            /* FULL_RET for SI LBIST */
        { regs + 0x248, 0xaaae }, /* Non-secure unprivileged output */
        { window, 8 },            /* Must not change the power policy */
        { regs + 0x248, 0xaaaa },
    };
    g_autoptr(GString) args = g_string_new(
        "-M zena-css-full,boot-mode=rse-rom,cfg2-v2-3=on -smp 10 -nodefaults");
    QTestState *q;

    for (unsigned i = 0; i < ARRAY_SIZE(stores); i++) {
        g_string_append_printf(args, " -device loader,id=ppu%u,cpu-num=9,"
                               "addr=0x%x,data=0x%x,data-len=4", i,
                               stores[i].address, stores[i].value);
    }
    q = qtest_init(args->str);
    for (unsigned i = 0; i < ARRAY_SIZE(stores); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/ppu%u", i);

        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 9, regs + 0x248), ==, 0xaaaa);
    g_assert_cmphex(cpu_read(q, 9, window), ==, 5);
    g_assert_cmphex(cpu_read(q, 9, window + 8), ==, 5);
    g_assert_cmphex(si_read(q, 0x2a600000), ==, 5);
    qtest_quit(q);
}

static void test_rom_mhu_tze(void)
{
    const uint32_t regs = 0x40000000, tx = 0x40020000;
    const uint64_t physical = 0x400003b000000ULL;
    uint64_t delta = (physical - tx) >> 13;
    g_autoptr(GString) args = g_string_new(
        "-M zena-css-full,boot-mode=rse-rom,cfg2-v2-3=on -smp 10 -nodefaults");
    QTestState *q;

    /* Give qtest a secure window onto the AP ATU's own control page. */
    add_atu_page(args, 0, 0x31000000, 0xd0000000, 0x20000d0080000ULL);
    add_atu_page(args, 1, 0xd0000000, regs, 0x20000d0080000ULL);
    q = qtest_init(args->str);
    for (unsigned atu = 0; atu < 2; atu++) {
        for (unsigned reg = 0; reg < 6; reg++) {
            g_autofree char *path = g_strdup_printf(
                "/machine/peripheral/atu%u-%u", atu, reg);

            qtest_qom_set_bool(q, path, "realized", false);
            qtest_qom_set_bool(q, path, "realized", true);
        }
    }
    qtest_system_reset(q);

    /* Map SSC + PBX through AP ATU region 1 for the AP-to-SI0 link. */
    qtest_writel(q, regs + 0x024, tx >> 13);
    qtest_writel(q, regs + 0x0a4, (tx + 0x1ffff) >> 13);
    qtest_writel(q, regs + 0x124, delta);
    qtest_writel(q, regs + 0x1a4, delta >> 32);
    qtest_writel(q, regs + 0x224, 0x8000);
    qtest_writel(q, regs + 4, 3);
    g_assert_cmphex(qtest_readl(q, tx), ==, 2);
    g_assert_cmphex(qtest_readl(q, tx + 0x10), ==, 0x1111);
    g_assert_cmphex(qtest_readl(q, tx + 0x110), ==, 2);
    g_assert_cmphex(qtest_readl(q, tx + 0x10000), ==, 0);
    g_assert_cmphex(si_read(q, 0x38040000), ==, 3);
    g_assert_cmphex(si_read(q, 0x38050000), ==, 1);
    g_assert_cmphex(si_read(q, 0x39040000), ==, 3);
    g_assert_cmphex(si_read(q, 0x39050000), ==, 1);
    g_assert_cmphex(si_read(q, 0x39000000), ==, 2);
    g_assert_cmphex(si_read(q, 0x39010000), ==, 0);

    /* A non-secure sender can ring at reset, but cannot reassign its box. */
    qtest_writel(q, regs + 0x224, 0x800c);
    qtest_writel(q, tx + 0x110, 0);
    qtest_writel(q, tx + 0x1100c, 1);
    g_assert_cmphex(si_read(q, 0x38051000), ==, 1);
    qtest_writel(q, regs + 0x224, 0x8000);
    g_assert_cmphex(qtest_readl(q, tx + 0x110), ==, 2);
    qtest_writel(q, tx + 0x110, 0);
    qtest_writel(q, regs + 0x224, 0x800c);
    qtest_writel(q, tx + 0x1100c, 2);
    g_assert_cmphex(si_read(q, 0x38051000), ==, 1);
    qtest_writel(q, regs + 0x224, 0x8000);
    qtest_writel(q, tx + 0x110, 1);
    qtest_writel(q, regs + 0x224, 0x800c);
    qtest_writel(q, tx + 0x1100c, 4);
    g_assert_cmphex(si_read(q, 0x38051000), ==, 5);
    qtest_quit(q);
}

/* RSE M55 is CPU9 in this four-AP/five-SI topology. */
static void test_rom_rse_mhu(void)
{
    QTestState *q = qtest_init(
        "-M zena-css-full,boot-mode=rse-rom -smp 10 -nodefaults "
        "-device loader,id=rse-push,addr=0x501a2000,data=0x12345678,"
        "data-len=4,cpu-num=9 "
        "-device loader,id=rse-full,addr=0x501a2000,data=0xaabbccdd,"
        "data-len=4,cpu-num=9");
    static const char *loaders[] = { "rse-push", "rse-full" };

    for (unsigned i = 0; i < 2; i++) {
        uint32_t base = 0x501a0000 + i * 0x10000;

        g_assert_cmphex(cpu_read(q, 9, base), ==, i);
        g_assert_cmphex(cpu_read(q, 9, base + 0x10), ==, 0x111);
        g_assert_cmphex(cpu_read(q, 9, base + 0x20), ==, 3);
        g_assert_cmphex(cpu_read(q, 9, base + 0x30), ==, 0x30400);
        g_assert_cmphex(cpu_read(q, 9, base + 0x40), ==, 0x04000000);
        g_assert_cmphex(cpu_read(q, 9, base + 0x144), ==, 0);
        g_assert_cmphex(cpu_read(q, 9, base + 0x2064), ==, 0);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(loaders); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                loaders[i]);

        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 9, 0x501a2024), ==, 0x10000);
    for (unsigned i = 0; i < ARRAY_SIZE(loaders); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                loaders[i]);

        qtest_qom_set_bool(q, path, "realized", false);
    }
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 9, 0x501a2024), ==, 4);
    g_assert_cmphex(cpu_read(q, 9, 0x501b2024), ==, 0);
    qtest_quit(q);
}

static void test_rom_watchdog(void)
{
    QTestState *qts = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");
    const uint64_t control = 0x1a420000, refresh = 0x1a430000;
    const uint64_t counter = UINT64_C(0x20000d0100000);
    const uint64_t secure = 0x1a460000;

    g_assert_cmpuint(get_uint(qts, "/machine/ap-watchdog", "clock-frequency"),
                     ==, 125000000);
    g_assert_cmphex(qtest_readl(qts, refresh + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, control + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, refresh), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);

    /* 125 ticks at 125 MHz is a 1 us first-stage timeout. */
    qtest_writel(qts, control + 8, 125);
    qtest_writel(qts, control, 1);
    /* FVP uses the shared SMD counter: stopped CNTCR stops the watchdog. */
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    g_assert_cmpuint(qtest_readq(qts, counter + 0x10000), ==, 0);
    qtest_writel(qts, counter, 1);
    qtest_clock_step(qts, 600);
    qtest_writel(qts, refresh, 0);
    qtest_clock_step(qts, 999);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, control), ==, 3);
    /* SPI50 is architectural INTID82, bit18 of GICD_ISPENDR2. */
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 18), ==, 1U << 18);
    qtest_clock_step(qts, 1000);
    g_assert_cmphex(qtest_readl(qts, control), ==, 7);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 19), ==, 1U << 19);
    g_assert_cmpuint(qtest_readq(qts, counter + 0x10000), >, 0);
    qtest_writel(qts, control, 0);
    qtest_writel(qts, 0x20000288, 1U << 18);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 18), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);

    /* Intercept only after checking the real GIC route above. */
    qtest_irq_intercept_out_named(qts, "/machine/ap-watchdog", "sysbus-irq");
    qtest_writel(qts, control, 1);
    qtest_clock_step(qts, 1000);
    g_assert_true(qtest_get_irq(qts, 0));
    qtest_writel(qts, refresh, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_clock_step(qts, 999);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_clock_step(qts, 1);
    g_assert_true(qtest_get_irq(qts, 0));
    qtest_system_reset(qts);
    g_assert_false(qtest_get_irq(qts, 0));
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control + 8), ==, 0);
    qtest_clock_step(qts, 2000);
    g_assert_false(qtest_get_irq(qts, 0));

    /* Secure WS0 has AP SPI47; both stages also have dedicated SI inputs. */
    g_assert_cmphex(qtest_readl(qts, secure + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, secure + 0x10000 + 0xfcc), ==, 0x1043b);
    qtest_writel(qts, secure + 8, 125);
    qtest_writel(qts, secure, 1);
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_writel(qts, counter + 0xd0, 8);
    qtest_writel(qts, counter, 1);
    /* Increment8 reaches 125 ticks on the sixteenth 8ns reference edge. */
    qtest_clock_step(qts, 127);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 3);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 15), ==, 1U << 15);
    qtest_writel(qts, counter, 0);
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 3);
    qtest_writel(qts, counter, 1);
    qtest_clock_step(qts, 128);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 7);
    qtest_writel(qts, secure + 0x10000, 0);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_writel(qts, secure, 0);
    qtest_writel(qts, 0x20000288, 1U << 15);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 15), ==, 0);
    qtest_quit(qts);
}

static void test_rom_topology(void)
{
    QTestState *qts = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");
    QDict *reply = qtest_qmp(qts, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;

    g_assert_cmpuint(qlist_size(cpus), ==, 10);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        unsigned i = qdict_get_int(cpu, "cpu-index");
        const char *path = qdict_get_str(cpu, "qom-path");
        QDict *prop = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                               "'path':%s,'property':'start-powered-off'}}",
                               path);

        g_assert_cmpint(qdict_get_bool(prop, "return"), ==, i != 9);
        qobject_unref(prop);
        if (i == 9) {
            g_assert_cmphex(get_uint(qts, path, "init-svtor"), ==, 0x11000000);
        }
    }
    qobject_unref(reply);
    /* Unchanged reference HW_CONFIG probes all six FVP transports. */
    for (unsigned slot = 2; slot <= 8; slot++) {
        uint64_t base = 0x30000000 + slot * 0x10000;

        if (slot == 7) {
            continue;
        }
        g_assert_cmphex(qtest_readl(qts, base), ==, 0x74726976);
        g_assert_cmpuint(qtest_readl(qts, base + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(qts, base + 8), ==, 0);
    }
    /* Cold ROM profile leaves ownership and group enables to firmware. */
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x30);
    g_assert_cmphex(qtest_readl(qts, 0x2000f608), ==, 0);
    g_assert_cmphex(qtest_readq(qts, 0x10ae01100ULL) & 3, ==, 1);
    /* Reference DT maps each OS-view RD as a separate 256 KiB region. */
    for (unsigned i = 0; i < 4; i++) {
        uint64_t typer;

        g_assert_cmphex(qtest_readl(qts, 0x2008002c + i * 0x40000), ==, 0);
        g_assert_cmphex(qtest_readq(qts, 0x20880008 + i * 0x40000), ==, 0);
        qtest_writel(qts, 0x2008002c + i * 0x40000, 1);
        typer = qtest_readq(qts, 0x20880008 + i * 0x40000);

        g_assert_cmphex(typer >> 32, ==, i << 8);
        g_assert_cmphex(typer & 0x10, ==, 0x10);
    }
    /* ROM backing covers reference SRAM, both DRAM banks and full NOR. */
    qtest_writel(qts, 0x82000, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0x82000), ==, 0x12345678);
    qtest_writeq(qts, 0x20000000000ULL, 0xabcdef);
    g_assert_cmphex(qtest_readq(qts, 0x20000000000ULL), ==, 0xabcdef);
    g_assert_cmphex(qtest_readl(qts, 0x3ffc0000), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(qts, 0x32030000), ==, 31);
    g_assert_cmphex(qtest_readl(qts, 0x32030004), ==, 223);
    qtest_writel(qts, 0x32030000, 0);
    g_assert_cmphex(qtest_readl(qts, 0x32030000), ==, 31);
    g_assert_cmphex(qtest_readl(qts, 0x1a4a0040), ==, 0x47773c);
    for (unsigned page = 0; page < 16; page++) {
        g_assert_cmphex(qtest_readl(qts, 0x1a400fe0 + page * 0x1000), ==, 0x11);
        g_assert_cmphex(qtest_readl(qts, 0x1a410fe0 + page * 0x1000), ==, 0x11);
        g_assert_cmphex(qtest_readl(qts, 0x300d0fe0 + page * 0x1000), ==, 0x31);
    }
    qtest_writel(qts, 0x1a41f024, 0x1234);
    g_assert_cmphex(qtest_readl(qts, 0x1a410024), ==, 0x1234);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, 0x1a41f024), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x2008002c), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x30);
    g_assert_cmphex(get_uint(qts, "/machine/rse/bootctrl", "lifecycle-state"),
                    ==, 0xcccc3c3c);
    qtest_quit(qts);
}

static void test_cfg2_gic_ras(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults "
                               "-device loader,addr=0x30020008,data=0x10d,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x30020208,data=0x10d,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x3005f010,"
                               "data=0x8000000080020000,data-len=8,cpu-num=4");
    const uint64_t spi = 0x2000ea08, its = 0x2004c010, gict = 0x20020000;
    const uint64_t status = gict + 64 + 16;

    g_assert_cmphex(si_read(q, 0x3002e000), ==, 1U << 8);
    g_assert_cmphex(si_read(q, 0x30020210), ==, 0x64200107);
    g_assert_cmphex(si_read(q, 0x30020220), ==, 0x80);

    qtest_writeq(q, gict + 8, 0x10d);
    qtest_writeq(q, gict + 64 + 8, 0x10d);
    qtest_writeq(q, gict + 26 * 64 + 8, 0x10d);
    g_assert_cmphex(qtest_readq(q, spi), ==, UINT64_C(0x1000ffff000001ff));
    qtest_writel(q, spi, 0x8000);
    g_assert_cmphex(qtest_readq(q, gict + 0xe000), ==, 0);
    qtest_writel(q, spi + 4, 1U << 31);
    g_assert_cmphex(qtest_readq(q, gict + 0xe000), ==, 2);
    g_assert_cmphex(qtest_readq(q, status), ==, 0x46000107);
    g_assert_cmphex(si_read(q, 0x30000228) & (3U << 28), ==, 1U << 28);
    qtest_writeq(q, its, UINT64_C(0x8000000080020000));
    g_assert_cmphex(qtest_readq(q, gict + 26 * 64 + 16), ==, 0x64200106);
    g_assert_cmphex(qtest_readq(q, gict + 26 * 64 + 32), ==, 2);
    g_assert_cmphex(si_read(q, 0x30000228) & (3U << 28), ==, 3U << 28);

    qtest_writeq(q, spi, UINT64_C(0x8000000080020000));
    g_assert_cmphex(qtest_readl(q, 0x2000e108), ==, 1);
    qtest_writel(q, 0x2000e108, 1);
    g_assert_cmphex(qtest_readl(q, 0x2000e108), ==, 0);
    qtest_writeq(q, gict + 2 * 64 + 16, 0x64200107);
    qtest_writeq(q, status, 1U << 30);
    g_assert_cmphex(qtest_readq(q, status), ==, 0x46000107);
    qtest_writeq(q, status, 3U << 24);
    qtest_writeq(q, status, 0x44000107);
    g_assert_cmphex(qtest_readq(q, status), ==, 0x107);
    g_assert_cmphex(qtest_readq(q, gict + 0xe000), ==, 1U << 26);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readq(q, gict + 0xe000), ==, 0);
    qtest_quit(q);
}

static void test_cfg2_si_ras(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults "
                               "-device loader,addr=0x28020048,data=0xffffffff,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x28020088,data=0xffffffff,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x28920048,data=0x10d,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x28920850,data=1,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x28920848,data=0x80000020,"
                               "data-len=4,cpu-num=4 "
                               "-device loader,addr=0x28820108,data=1,"
                               "data-len=4,cpu-num=4");
    const unsigned fmu3_node = 0xa0;

    g_assert_cmphex(si_read(q, 0x28020040), ==, 0x9229a2);
    g_assert_cmphex(si_read(q, 0x28020048), ==, 0x250d);
    g_assert_cmphex(si_read(q, 0x28020088), ==, 0);
    g_assert_cmphex(si_read(q, 0x28820048), ==, 0);
    g_assert_cmphex(si_read(q, 0x28920108), ==, 1); /* Cluster-shared node. */
    g_assert_cmphex(si_read(q, 0x28920840), ==, 0x40000062);
    g_assert_cmphex(si_read(q, 0x28920880), ==, 0);
    qtest_clock_step(q, 1000);
    g_assert_cmphex(si_read(q, 0x28920050), ==, 0x40800012);
    g_assert_cmphex(si_read(q, 0x28920e00), ==, 2);
    g_assert_cmphex(si_read(q, 0x28820e00), ==, 0); /* Other core. */
    g_assert_cmphex(si_read(q, 0x2a540010 + 64 * fmu3_node) & (1U << 30),
                    ==, 1U << 30);
    qtest_quit(q);
}

static void test_cfg2_ap_ni(void)
{
    g_autoptr(GString) args = g_string_new("-M zena-css-full,boot-mode=rse-rom,"
                                           "cfg2-v2-3=on -smp 10 -nodefaults");
    const uint64_t ram = 0x180000, peripheral = 0x12008000;
    const uint64_t gic = 0x20800004, sysctrl = 0x11018000;
    const uint64_t smd = 0x20000d303b000ULL;
    const uint32_t pcma = 0xd0000000;
    QTestState *q;
    uint32_t typer;

    add_atu_page(args, 0, 0x31000000, pcma, ram);
    q = qtest_init(args->str);
    for (unsigned i = 0; i < 6; i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/atu0-%u",
                                                i);

        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_system_reset(q);
    typer = cpu_read(q, 0, gic);
    qtest_writel(q, ram, 0x12345678);
    g_assert_cmphex(cpu_read(q, 0, ram), ==, 0x12345678);
    g_assert_cmphex(typer, !=, 0);

    /* Permit only requester 62 (RSE), then change it to requester 0 (AP). */
    qtest_writel(q, peripheral, ram | 1);
    qtest_writel(q, peripheral + 8, ram | 1);
    qtest_writel(q, peripheral + 16, 0xf3e);
    qtest_writel(q, peripheral + 0xff8, 1);
    g_assert_cmphex(cpu_read(q, 0, ram), ==, 0);
    qtest_writel(q, peripheral + 16, 0xf00);
    g_assert_cmphex(cpu_read(q, 0, ram), ==, 0x12345678);

    /* SI PCMA enters the same peripheral through the SMD AP expansion. */
    g_assert_cmphex(si_read(q, pcma), ==, 0);
    qtest_writel(q, peripheral + 16, 0xf20);
    g_assert_cmphex(si_read(q, pcma), ==, 0x12345678);
    qtest_writel(q, smd + 0xff8, 1);
    g_assert_cmphex(si_read(q, pcma), ==, 0);
    qtest_writel(q, smd, ram | 1);
    qtest_writel(q, smd + 8, ram | 1);
    qtest_writel(q, smd + 16, 0xa20);
    g_assert_cmphex(si_read(q, pcma), ==, 0x12345678);

    qtest_writel(q, sysctrl + 0xff8, 1);
    g_assert_cmphex(cpu_read(q, 0, gic), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 0, gic), ==, typer);
    qtest_quit(q);
}

static void test_cfg2_mpam_smd(void)
{
    g_autoptr(GString) args = g_string_new("-M zena-css-full,boot-mode=rse-rom,"
                                           "cfg2-v2-3=on -smp 10 -nodefaults");
    QTestState *q;

    /* One SI PCMA page spans the HN discovery frame and its MSC. */
    add_atu_page(args, 0, 0x31000000, 0xd0000000, 0x102490000ULL);
    q = qtest_init(args->str);
    for (unsigned i = 0; i < 6; i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/atu0-%u",
                                                i);
        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_system_reset(q);
    g_assert_cmphex(si_read(q, 0xd0000000), ==, 0x4c0202);
    g_assert_cmphex(si_read(q, 0xd0001030), ==, 16);
    qtest_quit(q);
}

static void test_cfg2_mpam(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 22 -nodefaults");
    const uint64_t slc = 0x102491000ULL;
    const uint64_t tcu = 0x1c0050000ULL;

    for (unsigned i = 0; i < 4; i++) {
        uint64_t dsu = 0x141010000ULL + i * 0x4000000;

        g_assert_cmphex(qtest_readl(q, dsu + 0x30), ==, 8);
        qtest_writel(q, dsu + 0x1000, 0xf0f);
        g_assert_cmphex(qtest_readl(q, dsu + 0x1000), ==, 0xf);
        g_assert_cmphex(qtest_readl(q, dsu + 0x80), ==, 0);
    }
    for (unsigned i = 0; i < 8; i++) {
        uint64_t base = slc + i / 2 * 0x2000000 + i % 2 * 0x400000;

        g_assert_cmphex(qtest_readl(q, base + 0x30), ==, 16);
        g_assert_cmphex(qtest_readl(q, base + 0x38), ==, 7);
        qtest_writel(q, base + 0x100, 63);
        qtest_writel(q, base + 0x108, 0x3fff);
        qtest_writel(q, base + 0x1000, 0x5aff);
        qtest_writel(q, base + 0x100, 0);
        g_assert_cmphex(qtest_readl(q, base + 0x108), ==, 0xfe00);
        g_assert_cmphex(qtest_readl(q, base + 0x1000), ==, 0xffff);
        qtest_writel(q, base + 0x100, 63);
        g_assert_cmphex(qtest_readl(q, base + 0x108), ==, 0x3e00);
        g_assert_cmphex(qtest_readl(q, base + 0x1000), ==, 0x5aff);
    }
    for (unsigned i = 0; i < 6; i++) {
        uint64_t base = i ? 0x1c0140000ULL + (i - 1) * 0x80000 : tcu;

        g_assert_cmphex(qtest_readl(q, base) & 0xffff, ==, 511);
        g_assert_cmphex(qtest_readl(q, base + 0x38), ==, 8);
        qtest_writel(q, base + 0x100, 511);
        qtest_writel(q, base + 0x108, 0x1fff);
        g_assert_cmphex(qtest_readl(q, base + 0x108), ==, 0x1f00);
        qtest_writel(q, base + 0x100, 512);
        qtest_writel(q, base + 0x108, 0);
        g_assert_cmphex(qtest_readl(q, base + 0x108), ==, 0);
        qtest_writel(q, base + 0x100, 511);
        g_assert_cmphex(qtest_readl(q, base + 0x108), ==, 0x1f00);
    }
    qtest_writel(q, slc + 0x800, 7);
    qtest_writel(q, slc + 0x810, 0x1003f);
    qtest_writel(q, slc + 0x818, 0x80030043);
    qtest_writel(q, slc + 0x800, 0);
    g_assert_cmphex(qtest_readl(q, slc + 0x818), ==, 0x43);
    qtest_writel(q, slc + 0x800, 7);
    g_assert_cmphex(qtest_readl(q, slc + 0x810), ==, 0x1003f);
    g_assert_cmphex(qtest_readl(q, slc + 0x818), ==, 0x80030043);
    g_assert_cmphex(qtest_readl(q, slc + 0x840), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, slc + 0x800), ==, 0);
    qtest_writel(q, slc + 0x100, 63);
    g_assert_cmphex(qtest_readl(q, slc + 0x1000), ==, 0xffff);
    qtest_quit(q);
}

static void test_cfg2_v2_3(gconstpointer opaque)
{
    unsigned ncpu = GPOINTER_TO_UINT(opaque);
    QTestState *q = qtest_initf("-M zena-css-full,boot-mode=rse-rom,"
                                "cfg2-v2-3=on -smp %u -nodefaults",
                                ncpu);
    const uint64_t high = 0x880000000ULL;
    const uint64_t end = 0xe00000000ULL;
    const uint64_t fmu = 0x20000d2500000ULL;

    qtest_writel(q, 0x80000000, 1);
    qtest_writel(q, high, 2);
    qtest_writel(q, end - 4, 3);
    qtest_writel(q, end, 4);
    qtest_writel(q, 0x20000000000ULL, 5);
    g_assert_cmphex(qtest_readl(q, 0x80000000), ==, 1);
    g_assert_cmphex(qtest_readl(q, high), ==, 2);
    g_assert_cmphex(qtest_readl(q, end - 4), ==, 3);
    g_assert_cmphex(qtest_readl(q, end), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x20000000000ULL), ==, 0);
    g_assert_cmpuint(get_uint(q, "/machine/rse/bootctrl",
                              "sam-event-counters"), ==, 4);
    g_assert_cmpuint(get_uint(q, "/machine/ap-gic-fmu/arm-gic720ae-fmu[0]",
                              "size"), ==, 0x10000);
    g_assert_cmphex(qtest_readl(q, fmu + 0xffc), ==, 0xb1);
    g_assert_cmphex(qtest_readl(q, fmu + 0xfffc), ==, 0);
    qtest_writel(q, fmu + 0xf20, 0xbe);
    qtest_writel(q, fmu + 0xfffc, 1);
    g_assert_cmphex(qtest_readl(q, fmu + 0xfffc), ==, 0);
    g_assert_cmphex(qtest_readl(q, fmu + 0xf20), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x2002ffc8), ==, 29);
    g_assert_cmphex(qtest_readl(q, 0x2002fffc), ==, 0xb1);
    qtest_writeq(q, 0x20020008, 0x10d);
    g_assert_cmphex(qtest_readq(q, 0x20020008), ==, 0x10d);
    g_assert_cmphex(cpu_read(q, ncpu - 6, 0x3002ffc8), ==, 9);
    qtest_quit(q);
}

static void test_atu_fault_routing(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                               "-smp 10 -nodefaults");
    uint64_t mgi = 0x20000d8100000ULL;

    /* Guide 9.2.3: SMD expansion/AP ATU errors reach RSE IRQ145/146. */
    qtest_irq_intercept_in(q, "/machine/rse/cluster/armv7m");
    g_assert_false(qtest_get_irq(q, 145));
    g_assert_false(qtest_get_irq(q, 146));
    qtest_readl(q, 0x40001234); /* AP access with no matching ATU region. */
    g_assert_true(qtest_get_irq(q, 146));
    g_assert_false(qtest_get_irq(q, 145));

    /* SMD MGI DMA uses its own expansion ATU, also reset disabled. */
    qtest_writel(q, mgi + 0x60, 1);
    qtest_writel(q, mgi + 0x170, 0x1234);
    qtest_writel(q, mgi + 0x160, 1);
    qtest_writel(q, mgi + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_true(qtest_get_irq(q, 145));
    g_assert_true(qtest_get_irq(q, 146));
    g_assert_cmphex(qtest_readl(q, mgi + 0x150), ==, 0x40000020);
    qtest_system_reset(q);
    g_assert_false(qtest_get_irq(q, 145));
    g_assert_false(qtest_get_irq(q, 146));
    qtest_quit(q);
}

static void test_persistent_flash(gconstpointer profile)
{
    g_autofree char *dir = g_dir_make_tmp("zena-full-flash-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "flash.bin", NULL);
    g_autofree char *args = g_strdup_printf(
        "-M zena-css-full,boot-mode=rse-rom,ap-flash-drive=flash%s "
        "-smp 10 -nodefaults -drive if=none,id=flash,format=raw,file=%s",
        (const char *)profile, path);
    uint8_t value = 0xff;
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 128 * 1024 * 1024), ==, 0);
    g_assert_cmpint(pwrite(fd, &value, 1, 0x1234), ==, 1);
    close(fd);
    q = qtest_init(args);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0xff);
    qtest_writeb(q, 0x38001234, 0x40);
    qtest_writeb(q, 0x38001234, 0x5a);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x80);
    qtest_writeb(q, 0x38001234, 0xff);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_qmp_assert_success(q, "{'execute':'quit'}");
    qtest_wait_qemu(q);
    qtest_quit(q);
    q = qtest_init(args);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_quit(q);
    unlink(path);
    rmdir(dir);
}

static void test_factory_flash_image(gconstpointer opaque)
{
    bool ap = GPOINTER_TO_INT(opaque);
    uint64_t base = ap ? 0x38000000 : 0xb0000000;
    g_autofree char *dir = g_dir_make_tmp("zena-factory-flash-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "factory.img", NULL);
    QTestState *q;

    g_assert_true(g_file_set_contents(path, "\xc3", 1, NULL));
    q = ap ? qtest_initf("-M zena-css-full,boot-mode=rse-rom,cfg2-v2-3=on,"
                         "ap-flash=%s -smp 10 -nodefaults", path) :
             qtest_initf("-M zena-css-rse,boot-mode=rom,flash-image=%s "
                         "-nodefaults", path);
    g_assert_cmphex(qtest_readb(q, base), ==, 0xc3);
    g_assert_cmphex(qtest_readb(q, base + 1), ==, 0xff);
    qtest_writeb(q, base, 0x40);
    qtest_writeb(q, base, 0x42);
    qtest_writeb(q, base, 0xff);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readb(q, base), ==, 0x42);
    qtest_quit(q);
    unlink(path);
    rmdir(dir);
}

typedef struct InvalidArgs {
    const char *name;
    const char *option;
    const char *value;
    const char *message;
    const char *machine;
} InvalidArgs;

static const InvalidArgs invalid_args[] = {
    { "cfg2-v2-3-runtime", "-M", "zena-css-full,cfg2-v2-3=on",
      "requires boot-mode=rse-rom" },
    { "standalone-ap-ufs", "-M", "zena-css,ap-ufs=on",
      "Property 'zena-css-machine.ap-ufs' not found" },
    { "ufs-spec-version", "-global", "sysbus-ufs.spec-version=0x401",
      "spec-version must be 0x400 or 0x410", "zena-css-full,ap-ufs=on" },
    { "ufs-unipro-version", "-global", "sysbus-ufs.unipro-version=0x300",
      "unipro-version must be 0x180 or 0x200",
      "zena-css-full,ap-ufs=on" },
    { "otp-same-file", "-M",
      "zena-css-full,boot-mode=rse-rom,rse-otp=/tmp/zena-same-otp,"
      "rse-otp-output=/tmp/zena-same-otp",
      "OTP output must differ" },
    { "persistent-runtime", "-M", "zena-css-full,ap-flash-drive=flash",
      "persistent storage requires rse-rom" },
    { "flash-image-drive", "-M",
      "zena-css-full,boot-mode=rse-rom,ap-flash=file,ap-flash-drive=flash",
      "mutually exclusive" },
    { "rse-image-drive", "-M",
      "zena-css-full,boot-mode=rse-rom,rse-flash=file,rse-flash-drive=flash",
      "mutually exclusive" },
    { "ap-only-count", "-smp", "4", "10 or 22 total CPUs" },
    { "other-count", "-smp", "16", "10 or 22 total CPUs" },
    { "count-overflow", "-smp", "4294967306", "10 or 22 total CPUs" },
    { "hotplug", "-smp", "10,maxcpus=22", "without CPU hotplug" },
    { "symmetric-topology", "-smp", "10,cores=10", "without symmetric" },
    { "ram", "-m", "1G", "2 GiB AP RAM" },
    { "boot-mode", "-M", "zena-css-full,boot-mode=invalid",
      "integrated-runtime or rse-rom" },
    { "firmware", "-bios", "unused.bin", "-bios/-dtb are unsupported" },
};

static void test_invalid(gconstpointer opaque)
{
    const InvalidArgs *args = opaque;
    const char *argv[] = {
        qtest_qemu_binary(NULL), "-M", args->machine ?: "zena-css-full",
        "-accel", "qtest",
        "-display", "none", "-nodefaults", "-monitor", "none",
        args->option, args->value, NULL,
    };
    g_autofree char *err = NULL;
    g_autoptr(GError) error = NULL;
    int status;

    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL,
                              G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                              NULL, &err, &status, &error));
    g_assert_no_error(error);
    g_assert_false(g_spawn_check_exit_status(status, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 1);
    g_assert_nonnull(strstr(err, args->message));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("zena-css-full/ufs/default-off", GUINT_TO_POINTER(0),
                        test_ap_ufs_topology);
    qtest_add_data_func("zena-css-full/ufs/enabled", GUINT_TO_POINTER(1),
                        test_ap_ufs_topology);
    qtest_add_data_func("zena-css-full/ufs/irq-direct", GUINT_TO_POINTER(0),
                        test_ap_ufs_irq);
    qtest_add_data_func("zena-css-full/ufs/irq-rom", GUINT_TO_POINTER(1),
                        test_ap_ufs_irq);
    qtest_add_func("zena-css-full/ufs/reset", test_ap_ufs_reset);
    qtest_add_data_func("zena-css-full/sbist-ap4", GUINT_TO_POINTER(10),
                        test_ap_sbist);
    qtest_add_data_func("zena-css-full/sbist-ap16", GUINT_TO_POINTER(22),
                        test_ap_sbist);
    qtest_add_func("zena-css-full/atu-fault-routing", test_atu_fault_routing);
    qtest_add_data_func("zena-css-full/cfg2-ap-factory-flash",
                        GINT_TO_POINTER(true), test_factory_flash_image);
    qtest_add_data_func("zena-css-full/rse-factory-flash",
                        GINT_TO_POINTER(false), test_factory_flash_image);
    qtest_add_data_func("zena-css-full/persistent-flash", "",
                        test_persistent_flash);
    qtest_add_data_func("zena-css-full/cfg2-persistent-flash", ",cfg2-v2-3=on",
                        test_persistent_flash);
    qtest_add_func("zena-css-full/rom-topology", test_rom_topology);
    qtest_add_data_func("zena-css-full/cfg2-v2-3/ap4", GUINT_TO_POINTER(10),
                        test_cfg2_v2_3);
    qtest_add_data_func("zena-css-full/cfg2-v2-3/ap16", GUINT_TO_POINTER(22),
                        test_cfg2_v2_3);
    qtest_add_func("zena-css-full/cfg2-v2-3/mpam-smd", test_cfg2_mpam_smd);
    qtest_add_func("zena-css-full/cfg2-v2-3/mpam", test_cfg2_mpam);
    qtest_add_func("zena-css-full/cfg2-v2-3/si-ras", test_cfg2_si_ras);
    qtest_add_func("zena-css-full/cfg2-v2-3/gic-ras", test_cfg2_gic_ras);
    qtest_add_func("zena-css-full/rom-watchdog", test_rom_watchdog);
    qtest_add_func("zena-css-full/ap-gic-fmu", test_ap_gic_fmu);
    qtest_add_func("zena-css-full/rom-mhu", test_rom_mhu);
    qtest_add_func("zena-css-full/cfg2-v2-3/ap-ni", test_cfg2_ap_ni);
    qtest_add_func("zena-css-full/cfg2-v2-3/mhu", test_rom_mhu_tze);
    qtest_add_func("zena-css-full/cfg2-v2-3/systop-ppu", test_rom_systop_ppu);
    qtest_add_func("zena-css-full/rom-rse-mhu", test_rom_rse_mhu);
    qtest_add_data_func("zena-css-full/ap4", GUINT_TO_POINTER(10),
                        test_topology);
    qtest_add_data_func("zena-css-full/ap16", GUINT_TO_POINTER(22),
                        test_topology);
    for (unsigned i = 0; i < ARRAY_SIZE(invalid_args); i++) {
        g_autofree char *name = g_strdup_printf("zena-css-full/reject/%s",
                                                invalid_args[i].name);

        qtest_add_data_func(name, &invalid_args[i], test_invalid);
    }
    return g_test_run();
}
