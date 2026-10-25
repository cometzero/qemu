/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define MASTER 0x30000000
#define CL0 0x30100000
#define CL1 0x30200000
#define TIMER 0x2a720000
#define SYSCTL 0x2a6b0000

static void topology(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    QDict *reply = qtest_qmp(q, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    unsigned seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, 5);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        g_assert_cmpuint(i, <, 5);
        seen |= 1U << i;
        g_assert_cmpint(qdict_get_int(props, "cluster-id"), ==, !!i);
        g_assert_cmpint(qdict_get_int(props, "core-id"), ==, i ? i - 1 : 0);
        uint64_t rd = (i ? MASTER : CL0) + 0x40000 + i * 0x20000;
        uint64_t typer = qtest_readq(q, rd + 8);
        g_assert_cmphex(typer >> 32, ==, i ? 0x10000 + ((i - 1) << 8) : 0);
        g_assert_cmpuint(!!(typer & 0x10), ==, !i || i == 4);
        g_assert_cmphex(typer & 3, ==, 0); /* No LPI/vLPI. */
    }
    g_assert_cmphex(seen, ==, 0x1f);
    qobject_unref(reply);
    g_assert_cmphex(qtest_readq(q, CL0 + 0xf000), ==,
                    (1ULL << 53) | (3ULL << 48) | (30 << 15) | 1);
    g_assert_cmphex(qtest_readl(q, CL0 + 4) & 0x1f, ==, 30);
    g_assert_cmphex(qtest_readq(q, CL0 + 0x60008), ==, 0);
    g_assert_cmphex(qtest_readq(q, CL1 + 0x40008), ==, 0);
    qtest_writeq(q, 0x120000000ULL, 0x1122334455667788ULL);
    qtest_writeq(q, 0x140000000ULL, 0x8877665544332211ULL);
    g_assert_cmphex(qtest_readq(q, 0x120000000ULL), ==, 0x1122334455667788ULL);
    g_assert_cmphex(qtest_readq(q, 0x140000000ULL), ==, 0x8877665544332211ULL);
    qtest_quit(q);
}

static void views(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_writel(q, CL0, 3);
    /* Byte priority accesses must preserve ownership of adjacent interrupts. */
    qtest_writeb(q, CL0 + 0x400 + 40, 0x40);
    qtest_writeb(q, MASTER + 0x400 + 39, 0x80);
    qtest_writeb(q, CL0 + 0x400 + 39, 0xff);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 40), ==, 0x40);
    g_assert_cmphex(qtest_readb(q, MASTER + 0x400 + 39), ==, 0x80);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 39), ==, 0);
    qtest_writel(q, CL0 + 0x104, (1U << 2) | (1U << 7));
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    /* qtest transactions use CL0's AS: CL1 view is intentionally blocked. */
    g_assert_cmphex(qtest_readl(q, CL1 + 0x104), ==, 0);
    qtest_writeq(q, MASTER + 0x6000 + 39 * 8, 0x10000);
    qtest_writeq(q, CL0 + 0x6000 + 39 * 8, 0); /* Unowned: ignored. */
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 39 * 8), ==, 0x10000);
    qtest_writel(q, CL0, 0);
    /* Group gating must not discard programmed interrupt enable bits. */
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    qtest_writel(q, CL0, 3);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    qtest_writel(q, MASTER, 0);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    /* The final SPI bank extends IROUTER beyond offset 0x7000. */
    qtest_writeq(q, MASTER + 0x6000 + 990 * 8, 0x10000);
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 990 * 8), ==, 0x10000);
    g_assert_cmphex(qtest_readq(q, CL0 + 0x6000 + 990 * 8), ==, 0x10000);
    qtest_writeq(q, CL0 + 0x6000 + 990 * 8, 0);
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 990 * 8), ==, 0);
    qtest_quit(q);
}

static void timer(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint64_t before = qtest_readq(q, TIMER);

    g_assert_cmpuint(qtest_readl(q, TIMER + 0x10), ==, 100000000);
    qtest_writel(q, TIMER + 0x28, 1000);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_clock_step(q, 9990);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 1);
    qtest_clock_step(q, 10);
    g_assert_cmpuint(qtest_readq(q, TIMER) - before, ==, 1000);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 5);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x204) & 4, ==, 4);
    qtest_writel(q, TIMER + 0x2c, 3);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 7);
    qtest_writel(q, TIMER + 0x28, 500);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 3);
    g_assert_cmphex(qtest_readq(q, TIMER), ==, qtest_readq(q, 0x170720000ULL));
    qtest_quit(q);
}

static void management_view(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint32_t power = qtest_readl(q, MASTER + 0x40024);

    g_assert_cmphex(power & 0xf, ==, 0);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x4002c), ==, 1);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x4002c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x40024), ==, 0);
    qtest_writel(q, CL0 + 0x40024, power ^ 1);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x40024), ==, power);
    qtest_writel(q, MASTER, 0);
    qtest_writel(q, CL0 + 0x4002c, 2);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x4002c), ==, 1);
    /* IVIEWR0/1 cover SGIs/PPIs and are unimplemented. */
    qtest_writel(q, MASTER + 0xf600, UINT32_MAX);
    qtest_writel(q, MASTER + 0xf604, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, MASTER + 0xf600), ==, 0);
    g_assert_cmphex(qtest_readl(q, MASTER + 0xf604), ==, 0);
    /* Reassign SPI40 from CL0 to CL1 through management view. */
    uint32_t views = qtest_readl(q, MASTER + 0xf608);

    views = (views & ~(3U << 16)) | (2U << 16);
    qtest_writel(q, MASTER + 0xf608, views);
    qtest_writeb(q, MASTER + 0x400 + 40, 0x40);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 40), ==, 0);
    qtest_writeb(q, CL0 + 0x400 + 40, 0x80);
    g_assert_cmphex(qtest_readb(q, MASTER + 0x400 + 40), ==, 0x40);
    qtest_quit(q);
}

static void reset(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_writel(q, 0x28840000, 8);
    qtest_writel(q, 0x28810000, 8);
    g_assert_cmphex(qtest_readl(q, 0x28840008), ==, 8);
    qtest_writel(q, SYSCTL + 0x600, 0x10000);
    qtest_writel(q, SYSCTL + 0x600, 1); /* Locked until reset. */
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x600), ==, 0x10000);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x170400fe0ULL), ==, 0);
    qtest_writel(q, TIMER + 0x28, 100);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x600), ==, 1);
    g_assert_cmphex(qtest_readl(q, 0x28840008), ==, 0);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL0), ==, 0x50);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0x11);
    qtest_quit(q);
}

static void cl1_only(void)
{
    QTestState *q = qtest_init("-M zena-css-si-cl1 -nodefaults");
    QDict *reply = qtest_qmp(q, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    unsigned seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, 4);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        uint64_t typer = qtest_readq(q, CL1 + 0x60008 + i * 0x20000);

        g_assert_cmpuint(i, <, 4);
        seen |= 1U << i;
        g_assert_cmpint(qdict_get_int(props, "cluster-id"), ==, 1);
        g_assert_cmpint(qdict_get_int(props, "core-id"), ==, i);
        g_assert_cmphex(typer >> 32, ==, 0x10000 + (i << 8));
        g_assert_cmpuint(!!(typer & 0x10), ==, i == 3);
    }
    g_assert_cmphex(seen, ==, 0xf);
    qobject_unref(reply);

    /* CL0 objects are absent, rather than allocated and powered off. */
    reply = qtest_qmp(q, "{'execute':'qom-list',"
                     "'arguments':{'path':'/machine/si'}}");
    QLIST_FOREACH_ENTRY(qdict_get_qlist(reply, "return"), entry) {
        const char *name = qdict_get_str(qobject_to(QDict, entry->value),
                                        "name");
        g_assert_cmpstr(name, !=, "cluster0");
        g_assert_cmpstr(name, !=, "uart0");
    }
    qobject_unref(reply);
    g_assert_cmphex(qtest_readq(q, CL1 + 0x40008), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x2a410fe0), ==, 0x11);
    qtest_writeq(q, 0x120000000ULL, 0xdeadbeef);
    g_assert_cmphex(qtest_readq(q, 0x120000000ULL), ==, 0);
    qtest_writeq(q, 0x140000000ULL, 0x1122334455667788ULL);
    g_assert_cmphex(qtest_readq(q, 0x140000000ULL), ==, 0x1122334455667788ULL);
    qtest_writel(q, CL1, 3);
    qtest_writel(q, CL1 + 0x104, (1U << 2) | (1U << 7) | (1U << 8));
    g_assert_cmphex(qtest_readl(q, CL1 + 0x104), ==, (1U << 2) | (1U << 7));
    qtest_writel(q, TIMER + 0x28, 1000);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_clock_step(q, 10000);
    g_assert_cmphex(qtest_readl(q, CL1 + 0x204) & 4, ==, 4);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL1), ==, 0x50);
    g_assert_cmphex(qtest_readl(q, 0x2a410fe0), ==, 0x11);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-css-si/topology", topology);
    qtest_add_func("zena-css-si/views", views);
    qtest_add_func("zena-css-si/management-view", management_view);
    qtest_add_func("zena-css-si/timer", timer);
    qtest_add_func("zena-css-si/reset", reset);
    qtest_add_func("zena-css-si/cl1-only", cl1_only);
    return g_test_run();
}
