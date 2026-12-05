/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MGI 0x140200000ULL
#define RAM 0x80000000ULL

static QTestState *start(void)
{
    return qtest_init("-M zena-css-full,boot-mode=rse-rom -smp 22 -nodefaults");
}

static void set_input(QTestState *q, const char *property, uint32_t value)
{
    QDict *reply = qtest_qmp(q, "{'execute':'qom-set','arguments':{"
                           "'path':'/machine/smcf-mgi1',"
                           "'property':%s,'value':%u}}", property, value);

    g_assert_true(qdict_haskey(reply, "return"));
    qobject_unref(reply);
}

static void sample_dma(void)
{
    QTestState *q = start();

    qtest_irq_intercept_out_named(q, "/machine/smcf-mgi1", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, MGI + 8), ==, 0x01d0000b);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x80);
    qtest_writel(q, MGI + 0x110, 0x117); /* Unmask configuration request. */
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, MGI + 0x100, UINT32_MAX);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, MGI + 0x110, 0x96); /* Sample and DMA completion only. */
    qtest_writel(q, MGI + 0x60, 1);
    g_assert_cmphex(qtest_readl(q, MGI + 0x70), ==, 1);
    qtest_writel(q, MGI + 0x90, 0x11223344);
    g_assert_cmphex(qtest_readl(q, MGI + 0xc0), ==, 0x11223344);
    qtest_writel(q, MGI + 0x100, UINT32_MAX);
    set_input(q, "monitor-data0", 0x04030201);
    set_input(q, "monitor-data1", 0x08070605);
    set_input(q, "monitor-data2", 0x0c0b0a09);
    set_input(q, "monitor-valid", 1);
    qtest_writel(q, MGI + 0x170, RAM);
    qtest_writel(q, MGI + 0x168, 0x720); /* Group, valid, start/end count. */
    qtest_writel(q, MGI + 0x160, 1);
    qtest_writel(q, MGI + 0x30, 1);
    g_assert_cmphex(qtest_readl(q, MGI + 0x30), ==, 3);
    qtest_clock_step(q, 8);
    g_assert_cmphex(qtest_readl(q, MGI + 0x30), ==, 0);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x101);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmphex(qtest_readl(q, RAM), ==, 0);
    g_assert_cmphex(qtest_readl(q, RAM + 4), ==, 1);
    g_assert_cmphex(qtest_readl(q, RAM + 8), ==, 0x80000001);
    g_assert_cmphex(qtest_readl(q, RAM + 12), ==, 0x80000001);
    g_assert_cmphex(qtest_readl(q, RAM + 16), ==, 0x04030201);
    g_assert_cmphex(qtest_readl(q, RAM + 20), ==, 0x08070605);
    g_assert_cmphex(qtest_readl(q, RAM + 24), ==, 0x0c0b0a09);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf00), ==, 1);
    qtest_writel(q, MGI + 0x100, 1);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x100);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, MGI + 0x100, 0x100);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_quit(q);
}

static void periodic_and_error(void)
{
    QTestState *q = start();
    uint32_t count;

    qtest_writel(q, MGI + 0x60, 1);
    qtest_writel(q, MGI + 0x38, 1);
    qtest_writel(q, MGI + 0x40, 10);
    qtest_writel(q, MGI + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf40), ==, 0x80000001);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf00), ==, 0); /* No sensor source. */
    g_assert_cmphex(qtest_readl(q, MGI + 0x30), ==, 3);
    qtest_clock_step(q, 80);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf40), ==, 0x80000002);
    qtest_writel(q, MGI + 0x30, 0);
    count = qtest_readl(q, MGI + 0xf40);
    qtest_clock_step(q, 800);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf40), ==, count);

    qtest_writel(q, MGI + 0x38, 0);
    /* The AP ATU covers 0x40000000..0x4fffffff; 0x60000000 is PCIe MMIO. */
    qtest_writel(q, MGI + 0x170, 0x40000000); /* Disabled AP ATU region. */
    qtest_writel(q, MGI + 0x160, 1);
    qtest_writel(q, MGI + 0x100, UINT32_MAX);
    qtest_writel(q, MGI + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x11);
    g_assert_cmphex(qtest_readl(q, MGI + 0x150), ==, 0x40000020);
    qtest_writel(q, MGI + 0x100, 0x10);
    g_assert_cmphex(qtest_readl(q, MGI + 0x150), ==, 0);
    qtest_writel(q, MGI + 0x160, 0);
    qtest_writel(q, MGI + 0x60, 0);
    qtest_writel(q, MGI + 0x100, UINT32_MAX);
    qtest_writel(q, MGI + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x10);
    g_assert_cmphex(qtest_readl(q, MGI + 0x150), ==, 0x40000001);

    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, MGI + 0x100), ==, 0x80);
    g_assert_cmphex(qtest_readl(q, MGI + 0x160), ==, 0);
    g_assert_cmphex(qtest_readl(q, MGI + 0x170), ==, 0);
    g_assert_cmphex(qtest_readl(q, MGI + 0xf40), ==, 0);
    qtest_quit(q);
}

static void cfg2_test_source(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults -seed 1");
    const uint64_t bases[] = { 0x20000d8100000ULL, MGI };

    for (unsigned i = 0; i < G_N_ELEMENTS(bases); i++) {
        uint64_t base = bases[i];

        g_assert_cmphex(qtest_readl(q, base + 0xf00), ==, 0);
        qtest_writel(q, base + 0x60, 1);
        qtest_writel(q, base + 0x30, 1);
        qtest_clock_step(q, 8);
        g_assert_cmphex(qtest_readl(q, base + 0xf00), ==, 1);
        g_assert_cmphex(qtest_readl(q, base + 0xf40), ==, 0x80000001);
    }
    set_input(q, "monitor-data0", 0x04030201);
    set_input(q, "monitor-valid", 1);
    qtest_writel(q, MGI + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_cmphex(qtest_readl(q, MGI + 0x700), ==, 0x04030201);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-smcf/cfg2-test-source", cfg2_test_source);
    qtest_add_func("zena-smcf/sample-dma", sample_dma);
    qtest_add_func("zena-smcf/periodic-error-reset", periodic_and_error);
    return g_test_run();
}
