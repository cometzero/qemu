/*
 * Guest-visible contracts of the Zena CSS AP-only machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

/* Zena CSS developer guide AP map and FVP RoS addresses. */
#define GICD_BASE       0x20800000
#define GITS_BASE       0x20840000
#define GICR_BASE       0x20880000
#define GICR_STRIDE     0x40000
#define UART_BASE       0x1a400000
#define RTC_BASE        0x300d0000
#define SMMU_BASE       UINT64_C(0x1c0000000)

static const uint64_t virtio_base[] = {
    0x30020000, 0x30060000, 0x30080000,
    0x30030000, 0x30040000, 0x30050000,
};

static void check_primecell(QTestState *qts, uint64_t base, unsigned part)
{
    static const uint8_t component_id[] = { 0x0d, 0xf0, 0x05, 0xb1 };
    unsigned pid0 = qtest_readl(qts, base + 0xfe0);
    unsigned pid1 = qtest_readl(qts, base + 0xfe4);
    unsigned pid2 = qtest_readl(qts, base + 0xfe8);

    g_assert_cmphex(pid0 | ((pid1 & 0xf) << 8), ==, part);
    /* JEP106 Arm designer code, independently of peripheral revision. */
    g_assert_cmphex((pid1 >> 4) | ((pid2 & 0x7) << 4), ==, 0x41);
    for (unsigned i = 0; i < ARRAY_SIZE(component_id); i++) {
        g_assert_cmphex(qtest_readl(qts, base + 0xff0 + 4 * i),
                        ==, component_id[i]);
    }
}

static void check_virtio(QTestState *qts, unsigned slot, unsigned device_id)
{
    uint64_t base = virtio_base[slot];

    g_assert_cmphex(qtest_readl(qts, base), ==, 0x74726976); /* "virt" */
    g_assert_cmpuint(qtest_readl(qts, base + 4), ==, 2); /* modern MMIO */
    g_assert_cmpuint(qtest_readl(qts, base + 8), ==, device_id);
}

typedef struct Topology {
    const char *name;
    const char *args;
    unsigned ncpu;
} Topology;

static const Topology topologies[] = {
    { "default", "", 4 },
    { "quad", "-smp 4", 4 },
    { "quad-explicit", "-smp 4,sockets=1,clusters=1,cores=4,threads=1", 4 },
    { "sixteen", "-smp 16", 16 },
    { "sixteen-clusters-only", "-smp clusters=4", 16 },
    { "sixteen-cores-only", "-smp 16,cores=4", 16 },
    { "sixteen-explicit",
      "-smp 16,sockets=1,clusters=4,cores=4,threads=1", 16 },
};

static void check_cpu_topology(QTestState *qts, unsigned ncpu)
{
    QDict *response = qtest_qmp(qts, "{'execute': 'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(response, "return");
    QListEntry *entry;
    uint32_t seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, ncpu);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        g_autofree char *dsu = g_strdup_printf("/machine/dsu%u", i / 4);
        QDict *link;

        g_assert_cmpuint(i, <, ncpu);
        g_assert_cmphex(seen & (1U << i), ==, 0);
        seen |= 1U << i;
        g_assert_cmpint(qdict_get_int(props, "socket-id"), ==, 0);
        g_assert_cmpint(qdict_get_int(props, "cluster-id"), ==, i / 4);
        g_assert_cmpint(qdict_get_int(props, "core-id"), ==, i % 4);
        g_assert_cmpint(qdict_get_int(props, "thread-id"), ==, 0);

        /* Exactly four sibling CPUs must share each distinct DSU object. */
        link = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': {"
                        "'path': %s, 'property': 'ras-dsu'}}",
                        qdict_get_str(cpu, "qom-path"));
        g_assert_cmpstr(qdict_get_str(link, "return"), ==, dsu);
        qobject_unref(link);
    }
    g_assert_cmphex(seen, ==, (1U << ncpu) - 1);
    qobject_unref(response);

    for (unsigned cluster = 0; cluster < ncpu / 4; cluster++) {
        g_autofree char *dsu = g_strdup_printf("/machine/dsu%u", cluster);

        response = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': {"
                            "'path': %s, 'property': 'num-cores'}}", dsu);
        g_assert_cmpint(qdict_get_int(response, "return"), ==, 4);
        qobject_unref(response);
        response = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': {"
                            "'path': %s, 'property': 'affinity'}}", dsu);
        g_assert_cmphex(qdict_get_int(response, "return"), ==, cluster << 16);
        qobject_unref(response);
    }
}

static void test_topology(gconstpointer data)
{
    const Topology *topology = data;
    unsigned ncpu = topology->ncpu;
    QTestState *qts = qtest_initf("-M zena-css %s -nodefaults", topology->args);
    uint32_t typer;

    check_cpu_topology(qts, ncpu);

    /* GIC-720AE r2p1 identity, 960 SPIs and physical LPI support. */
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 8), ==, 0x0702143b);
    g_assert_cmphex(qtest_readl(qts, GITS_BASE + 4), ==, 0x0702143b);
    typer = qtest_readl(qts, GICD_BASE + 4);
    g_assert_cmpuint(((typer & 0x1f) + 1) * 32, ==, 992);
    g_assert_cmphex(typer & (1U << 17), !=, 0);

    for (unsigned i = 0; i < ncpu; i++) {
        uint64_t redist = GICR_BASE + i * GICR_STRIDE;
        uint64_t rtyper = qtest_readq(qts, redist + 8);

        g_assert_cmphex(qtest_readl(qts, redist + 4), ==, 0x0702143b);
        /* RD-Aspen cluster/core indices occupy Aff2/Aff1, not Aff1/Aff0. */
        g_assert_cmphex(rtyper >> 32, ==, ((i / 4) << 16) | ((i % 4) << 8));
        /* Each OS RD is its own region; management view is contiguous. */
        g_assert_cmpuint(!!(rtyper & (1U << 4)), ==, 1);
        g_assert_cmpuint(!!(qtest_readq(qts, redist - 0x800000 + 8) &
                            (1U << 4)), ==, i == ncpu - 1);
        g_assert_cmphex(rtyper & 3, ==, 3); /* PLPIS and VLPIS */
    }

    /* Detect a misplaced, truncated, or aliased low DRAM bank. */
    qtest_writeq(qts, 0x80000000, UINT64_C(0x0123456789abcdef));
    qtest_writeq(qts, 0xfffffff8, UINT64_C(0xfedcba9876543210));
    g_assert_cmphex(qtest_readq(qts, 0x80000000),
                    ==, UINT64_C(0x0123456789abcdef));
    g_assert_cmphex(qtest_readq(qts, 0xfffffff8),
                    ==, UINT64_C(0xfedcba9876543210));

    check_primecell(qts, UART_BASE, 0x011);
    check_primecell(qts, RTC_BASE, 0x031);
    for (unsigned i = 0; i < ARRAY_SIZE(virtio_base); i++) {
        check_virtio(qts, i, 0);
    }
    qtest_quit(qts);
}

static void test_primecell_aliases(void)
{
    QTestState *qts = qtest_init("-M zena-css -nodefaults -rtc clock=vm");

    /* Reference DT describes 64 KiB: Linux reads IDs at the window end. */
    for (unsigned page = 0; page < 16; page++) {
        check_primecell(qts, UART_BASE + page * 0x1000, 0x11);
        check_primecell(qts, RTC_BASE + page * 0x1000, 0x31);
    }
    /* Every alias must reach the same native register state. */
    qtest_writel(qts, UART_BASE + 0xf024, 0x1234); /* UARTIBRD */
    qtest_writel(qts, RTC_BASE + 0xf004, 123); /* RTCMR */
    for (unsigned page = 0; page < 16; page++) {
        g_assert_cmphex(qtest_readl(qts, UART_BASE + page * 0x1000 + 0x24),
                        ==, 0x1234);
        g_assert_cmpuint(qtest_readl(qts, RTC_BASE + page * 0x1000 + 4),
                         ==, 123);
    }
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, UART_BASE + 0xf024), ==, 0);
    qtest_quit(qts);
}

static void test_rtc_alarm(void)
{
    QTestState *qts = qtest_init("-M zena-css -smp 4 -nodefaults "
                                 "-rtc clock=vm");

    qtest_writel(qts, RTC_BASE + 8, 100); /* Load counter */
    qtest_writel(qts, RTC_BASE + 4, 102); /* Match */
    qtest_writel(qts, RTC_BASE + 0x10, 1); /* Interrupt mask */
    g_assert_cmpuint(qtest_readl(qts, RTC_BASE + 0x18), ==, 0);
    qtest_clock_step(qts, 2 * INT64_C(1000000000));
    g_assert_cmpuint(qtest_readl(qts, RTC_BASE), ==, 102);
    g_assert_cmpuint(qtest_readl(qts, RTC_BASE + 0x18), ==, 1);
    qtest_writel(qts, RTC_BASE + 0x1c, 1); /* Clear */
    g_assert_cmpuint(qtest_readl(qts, RTC_BASE + 0x18), ==, 0);
    qtest_quit(qts);
}

static void test_virtio_buses(void)
{
    QTestState *qts;

    if (!qtest_has_device("virtio-blk-device") ||
        !qtest_has_device("virtio-net-device") ||
        !qtest_has_device("virtio-rng-device")) {
        g_test_skip("virtio block, net and rng devices required");
        return;
    }
    qts = qtest_init("-M zena-css -smp 4 -nodefaults "
        "-blockdev driver=null-co,node-name=disk,size=1048576 "
        "-device virtio-blk-device,drive=disk,bus=zena-virtio-blk0.0 "
        "-blockdev driver=null-co,node-name=disk1,size=1048576 "
        "-device virtio-blk-device,drive=disk1,bus=zena-virtio-blk1.0 "
        "-blockdev driver=null-co,node-name=disk2,size=1048576 "
        "-device virtio-blk-device,drive=disk2,bus=zena-virtio-blk2.0 "
        "-blockdev driver=null-co,node-name=disk3,size=1048576 "
        "-device virtio-blk-device,drive=disk3,bus=zena-virtio-blk3.0 "
        "-netdev hubport,id=net0,hubid=0 "
        "-device virtio-net-device,netdev=net0,bus=zena-virtio-net0.0 "
        "-object rng-builtin,id=rng0 "
        "-device virtio-rng-device,rng=rng0,bus=zena-virtio-rng0.0");
    check_virtio(qts, 0, 2); /* Block */
    check_virtio(qts, 1, 1); /* Network */
    check_virtio(qts, 2, 4); /* Entropy */
    for (unsigned i = 3; i < ARRAY_SIZE(virtio_base); i++) {
        check_virtio(qts, i, 2); /* Additional media slots. */
    }
    qtest_quit(qts);
}

typedef struct InvalidArgs {
    const char *name;
    const char *option;
    const char *value;
    const char *message;
} InvalidArgs;

static const InvalidArgs invalid_args[] = {
    { "cpu-count-one", "-smp", "1", "Invalid SMP CPUs" },
    { "cpu-count-eight", "-smp", "8", "zena-css requires 4 or 16 CPUs" },
    { "cpu-count-twelve", "-smp", "12", "zena-css requires 4 or 16 CPUs" },
    { "four-single-core-clusters", "-smp",
      "4,sockets=1,clusters=4,cores=1,threads=1",
      "zena-css requires 4 or 16 CPUs" },
    { "sixteen-core-cluster", "-smp",
      "16,sockets=1,clusters=1,cores=16,threads=1",
      "zena-css requires 4 or 16 CPUs" },
    { "explicit-sixteen-cores", "-smp", "16,cores=16",
      "Invalid CPU topology" },
    { "smt", "-smp", "16,sockets=1,clusters=2,cores=4,threads=2",
      "zena-css requires 4 or 16 CPUs" },
    { "multiple-sockets", "-smp", "16,sockets=2,clusters=2,cores=4,threads=1",
      "zena-css requires 4 or 16 CPUs" },
    { "cpu-hotplug", "-smp", "4,maxcpus=16,clusters=4,cores=4,threads=1",
      "zena-css requires 4 or 16 CPUs" },
    { "ram-size", "-m", "1G", "requires 2 GiB of RAM" },
    { "cpu-model", "-cpu", "cortex-a57", "Invalid CPU model" },
    { "external-dtb", "-dtb", "unused.dtb", "-bios and -dtb" },
    { "firmware", "-bios", "unused.bin", "-bios and -dtb" },
};

static void test_invalid_args(gconstpointer data)
{
    const InvalidArgs *args = data;
    const char *argv[] = {
        qtest_qemu_binary(NULL), "-M", "zena-css", "-accel", "qtest",
        "-display", "none", "-nodefaults", "-serial", "none",
        "-monitor", "none", args->option, args->value, NULL,
    };
    g_autofree char *err = NULL;
    g_autoptr(GError) error = NULL;
    int status;

    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL,
                              G_SPAWN_STDOUT_TO_DEV_NULL,
                              NULL, NULL, NULL, &err, &status, &error));
    g_assert_no_error(error);
    g_assert_false(g_spawn_check_exit_status(status, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 1);
    g_assert_nonnull(strstr(err, args->message));
}

static void test_multiview(void)
{
    g_autofree char *kernel = NULL;
    uint8_t header[64] = { [16] = 64, [56] = 'A', [57] = 'R',
                           [58] = 'M', [59] = 0x64 };
    int fd = g_file_open_tmp("zena-view-kernel-XXXXXX", &kernel, NULL);
    QTestState *qts;
    uint64_t master = 0x20000000, view2 = 0x21000000, view3 = 0x21800000;
    uint64_t rd1 = 0x80000 + GICR_STRIDE;
    uint32_t owner = 0x55565555; /* INTID40 belongs to view 2. */

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, header, sizeof(header)), ==, sizeof(header));
    close(fd);
    qts = qtest_initf("-M zena-css -nodefaults -kernel %s", kernel);

    g_assert_cmphex(qtest_readq(qts, master + 0xf000) & (1ULL << 53), !=, 0);
    g_assert_cmphex(qtest_readl(qts, master + 0xc), ==, 0x8d);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 0xc), ==, 0x8d);
    g_assert_cmphex(qtest_readl(qts, view2 + 0xc), ==, 0);
    g_assert_cmphex(qtest_readl(qts, view3 + 0xc), ==, 0);
    g_assert_cmphex(qtest_readl(qts, view2 + 4) & (1U << 17), ==, 0);
    g_assert_cmphex(qtest_readl(qts, view3 + 8), ==, 0x0702143b);
    g_assert_cmphex(qtest_readl(qts, master + 0xf600), ==, 0);
    g_assert_cmphex(qtest_readl(qts, master + rd1 + 0x2c), ==, 1);

    for (unsigned i = 0; i < 4; i++) {
        uint64_t rd = 0x80000 + i * GICR_STRIDE;

        g_assert_cmphex(qtest_readq(qts, GICD_BASE + rd + 8) & 0x10, ==, 0x10);
        g_assert_cmpuint(!!(qtest_readq(qts, master + rd + 8) & 0x10),
                         ==, i == 3);
    }

    /* Management assigns RD1 while its global group mask is disabled. */
    qtest_writel(qts, master, 0);
    qtest_writel(qts, master + rd1 + 0x2c, 2);
    g_assert_cmphex(qtest_readq(qts, GICD_BASE + rd1 + 8), ==, 0);
    g_assert_cmphex(qtest_readq(qts, view2 + rd1 + 8) & 0x13, ==, 0x10);
    /* Two RDs in view 2 still each terminate their own native region. */
    qtest_writel(qts, master + 0x80000 + 0x2c, 2);
    g_assert_cmphex(qtest_readq(qts, view2 + 0x80000 + 8) & 0x13, ==, 0x10);
    g_assert_cmphex(qtest_readq(qts, view2 + rd1 + 8) & 0x13, ==, 0x10);
    qtest_writel(qts, master + 0x80000 + 0x2c, 1);
    qtest_writel(qts, view2 + rd1 + 0x2c, 3);
    g_assert_cmphex(qtest_readl(qts, master + rd1 + 0x2c), ==, 2);
    /* The same per-region Last contract applies to OS view 3. */
    for (unsigned i = 2; i < 4; i++) {
        uint64_t rd = 0x80000 + i * GICR_STRIDE;

        qtest_writel(qts, master + rd + 0x2c, 3);
        g_assert_cmphex(qtest_readq(qts, view3 + rd + 8) & 0x13, ==, 0x10);
        qtest_writel(qts, master + rd + 0x2c, 1);
    }
    qtest_writel(qts, view2 + rd1, 1); /* No LPI enable in view 2. */
    g_assert_cmphex(qtest_readl(qts, view2 + rd1) & 1, ==, 0);

    /* A view can only observe and modify its assigned SPI state. */
    qtest_writel(qts, master + 0xf608, owner);
    qtest_writel(qts, GICD_BASE + 0x104, 1U << 8);
    g_assert_cmphex(qtest_readl(qts, view2 + 0x104) & (1U << 8), ==, 0);
    qtest_writel(qts, view2 + 0x104, 1U << 8);
    g_assert_cmphex(qtest_readl(qts, view2 + 0x104), ==, 1U << 8);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 0x104) & (1U << 8), ==, 0);
    qtest_writel(qts, master + 0xf608, 0x55555555);
    g_assert_cmphex(qtest_readl(qts, master + 0xf608), ==, owner);
    qtest_writel(qts, view2 + 0x204, 1U << 8);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 0x204) & (1U << 8), ==, 0);
    g_assert_cmphex(qtest_readl(qts, view2 + 0x204), ==, 1U << 8);
    qtest_writel(qts, GICD_BASE + 0x284, 1U << 8);
    g_assert_cmphex(qtest_readl(qts, view2 + 0x204), ==, 1U << 8);
    qtest_writel(qts, view2 + 0x284, 1U << 8);
    qtest_writel(qts, view2 + 0x184, 1U << 8);
    qtest_writel(qts, master + 0xf608, 0x55555555);
    g_assert_cmphex(qtest_readl(qts, master + 0xf608), ==, 0x55555555);

    qtest_writel(qts, view2, 2);
    g_assert_cmphex(qtest_readl(qts, view2) & 7, ==, 2);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE) & 7, ==, 0);
    /* ITS control is absent in OS views 2/3, including write side effects. */
    qtest_writel(qts, view2 + 0x40000, 1);
    g_assert_cmphex(qtest_readl(qts, view2 + 0x40004), ==, 0);
    g_assert_cmphex(qtest_readl(qts, GITS_BASE) & 1, ==, 0);

    /* Actual ITS queue execution rejects a collection targeting view 2. */
    qtest_writeq(qts, GITS_BASE + 0x108, (1ULL << 63) | 0x80020200);
    qtest_writeq(qts, GITS_BASE + 0x80, (1ULL << 63) | 0x80010000);
    qtest_writel(qts, GITS_BASE, 1);
    qtest_writeq(qts, 0x80010000, 9); /* MAPC collection 0 -> RD1. */
    qtest_writeq(qts, 0x80010010, (1ULL << 63) | (1U << 16));
    qtest_writeq(qts, GITS_BASE + 0x88, 32);
    g_assert_cmphex(qtest_readq(qts, GITS_BASE + 0x90), ==, 32);
    g_assert_cmphex(qtest_readw(qts, 0x80020000), ==, 0);
    qtest_writeq(qts, 0x80010020, 9); /* MAPC collection 0 -> RD0/view 1. */
    qtest_writeq(qts, 0x80010030, 1ULL << 63);
    qtest_writeq(qts, GITS_BASE + 0x88, 64);
    g_assert_cmphex(qtest_readq(qts, GITS_BASE + 0x90), ==, 64);
    g_assert_cmphex(qtest_readw(qts, 0x80020000), ==, 0x8000);

    /* Exercise the final SPI bank in the FVP's 960-SPI configuration. */
    qtest_writel(qts, master + 0xf6f4, 0x75555555); /* INTID990 -> view 3. */
    qtest_writel(qts, view3 + 0x178, 1U << 30);
    g_assert_cmphex(qtest_readl(qts, view3 + 0x178), ==, 1U << 30);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 0x178), ==, 0);
    g_assert_cmphex(qtest_readl(qts, master + 0xf6f8), ==, 0);
    qtest_writeq(qts, view3 + 0x6000 + 990 * 8, 0x100);
    qtest_writeq(qts, GICD_BASE + 0x6000 + 990 * 8, 0);
    g_assert_cmphex(qtest_readq(qts, view3 + 0x6000 + 990 * 8), ==, 0x100);
    g_assert_cmphex(qtest_readq(qts, GICD_BASE + 0x6000 + 990 * 8), ==, 0);

    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, master + rd1 + 0x2c), ==, 1);
    g_assert_cmphex(qtest_readl(qts, view2) & 7, ==, 0);
    qtest_quit(qts);
    unlink(kernel);
}

static void test_smmu(void)
{
    g_autofree char *kernel = NULL;
    uint8_t header[64] = { [16] = 64, [56] = 'A', [57] = 'R',
                           [58] = 'M', [59] = 0x64 };
    int fd = g_file_open_tmp("zena-smmu-kernel-XXXXXX", &kernel, NULL);
    QTestState *qts;
    uint64_t queue = 0x80010000;
    uint32_t cfg;

    /* Direct Linux boot initializes Non-secure GIC groups for qtest MMIO. */
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, header, sizeof(header)), ==, sizeof(header));
    close(fd);
    qts = qtest_initf("-M zena-css -nodefaults -kernel %s", kernel);
    /* The shared SMMUv3 engine exposes both translation stages. */
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE) & 3, ==, 3);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x24), ==, 0);

    /* SPI65 (INTID97) is the FVP combined edge interrupt. */
    cfg = qtest_readl(qts, GICD_BASE + 0xc18);
    qtest_writel(qts, GICD_BASE + 0xc18, cfg | 8);
    qtest_writeq(qts, SMMU_BASE + 0x90, queue | 2);
    qtest_writel(qts, SMMU_BASE + 0x50, 1); /* GERROR IRQ enable */
    qtest_writel(qts, SMMU_BASE + 0x20, 8); /* CMDQ enable */
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x24), ==, 8);

    /* Illegal opcode: a real queue fetch must produce a command error. */
    qtest_writeq(qts, queue, 0xff);
    qtest_writeq(qts, queue + 8, 0);
    qtest_writel(qts, SMMU_BASE + 0x98, 1);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x60) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(qts, GICD_BASE + 0x20c) & 2, ==, 2);

    qtest_writel(qts, SMMU_BASE + 0x20, 0);
    qtest_writel(qts, SMMU_BASE + 0x64, 1);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x60) ^
                    qtest_readl(qts, SMMU_BASE + 0x64), ==, 0);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x24), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x60), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SMMU_BASE + 0x98), ==, 0);
    qtest_quit(qts);
    unlink(kernel);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    for (unsigned i = 0; i < ARRAY_SIZE(topologies); i++) {
        g_autofree char *name = g_strdup_printf("zena-css/topology/%s",
                                                topologies[i].name);

        qtest_add_data_func(name, &topologies[i], test_topology);
    }
    qtest_add_func("zena-css/primecell-aliases", test_primecell_aliases);
    qtest_add_func("zena-css/rtc-alarm", test_rtc_alarm);
    qtest_add_func("zena-css/virtio-buses", test_virtio_buses);
    qtest_add_func("zena-css/smmu", test_smmu);
    qtest_add_func("zena-css/multiview", test_multiview);
    for (unsigned i = 0; i < ARRAY_SIZE(invalid_args); i++) {
        g_autofree char *name = g_strdup_printf("zena-css/reject/%s",
                                                invalid_args[i].name);

        qtest_add_data_func(name, &invalid_args[i], test_invalid_args);
    }
    return g_test_run();
}
