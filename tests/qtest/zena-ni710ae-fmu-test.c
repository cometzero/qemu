/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define BASE UINT64_C(0x20000d2000000)
#define KEY 0xe200
#define SMEN 0xe204
#define INJECT 0xe208
#define SMINFO 0xe210
#define STATUS (11 * 64 + 0x10)

static QTestState *start(void)
{
    return qtest_init("-M zena-css-full,boot-mode=rse-rom -smp 22 -nodefaults");
}

static void write_fmu(QTestState *q, unsigned offset, uint32_t value)
{
    qtest_writel(q, BASE + KEY, 0xbe);
    qtest_writel(q, BASE + offset, value);
}

static void discovery(void)
{
    static const unsigned indices[] = { 0, 1, 2, 3, 4, 6 };
    static const unsigned counts[] = { 12, 12, 12, 12, 21, 24 };
    QTestState *q = start();

    for (unsigned i = 0; i < ARRAY_SIZE(indices); i++) {
        uint64_t base = BASE + indices[i] * 0x100000;

        g_assert_cmphex(qtest_readl(q, base), ==, 0x8008a2);
        g_assert_cmphex(qtest_readl(q, base + 8), ==, 1);
        g_assert_cmphex(qtest_readl(q, base + 0xe100), ==, 0x43d1043b);
        g_assert_cmphex(qtest_readl(q, base + 0xffbc), ==, 0x47710a00);
        g_assert_cmphex(qtest_readl(q, base + 0xffc8), ==, counts[i]);
        g_assert_cmphex(qtest_readl(q, base + 0xffd0), ==, 0x44);
        g_assert_cmphex(qtest_readl(q, base + 0xfffc), ==, 0xb1);
        g_assert_cmphex(qtest_readl(q, base + 0xffc), ==, 0);
        g_assert_cmphex(qtest_readl(q, base + (counts[i] - 1) * 64 + 0x20),
                       ==, 0x61);
        g_assert_cmphex(qtest_readl(q, base + counts[i] * 64), ==, 0);
    }
    qtest_quit(q);
}

static void key_and_selection(void)
{
    QTestState *q = start();

    qtest_writel(q, BASE + 8, 0x210d);
    g_assert_cmphex(qtest_readl(q, BASE + 8), ==, 1);
    qtest_writel(q, BASE + KEY, 0x123400be);
    g_assert_cmphex(qtest_readl(q, BASE + KEY), ==, 0xbe);
    qtest_writel(q, BASE + SMINFO, 0x61);
    g_assert_cmphex(qtest_readl(q, BASE + KEY), ==, 0);
    /* A read between the two halves does not consume the second write. */
    qtest_writel(q, BASE + SMINFO + 4, 0x40000000);
    g_assert_cmphex(qtest_readl(q, BASE + SMINFO), ==, 0x61);
    g_assert_cmphex(qtest_readl(q, BASE + SMINFO + 4), ==, 0);
    write_fmu(q, SMEN, 0xffffffff);
    g_assert_cmphex(qtest_readl(q, BASE + SMEN), ==, 0x3ffff);
    write_fmu(q, SMINFO, 4);
    g_assert_cmphex(qtest_readl(q, BASE + SMEN), ==, 0);
    write_fmu(q, SMINFO, 0x61);
    g_assert_cmphex(qtest_readl(q, BASE + SMEN), ==, 0x3ffff);
    /* Rewriting the same half consumes the single-use key and is ignored. */
    qtest_writel(q, BASE + KEY, 0xbe);
    qtest_writel(q, BASE + SMINFO, 4);
    qtest_writel(q, BASE + SMINFO, 0x61);
    g_assert_cmphex(qtest_readl(q, BASE + SMINFO), ==, 4);
    qtest_writel(q, BASE + KEY, 0xbe);
    qtest_writel(q, BASE + KEY, 0);
    qtest_writel(q, BASE + 8, 0x210d);
    g_assert_cmphex(qtest_readl(q, BASE + 8), ==, 1);
    qtest_quit(q);
}

static void injection_and_irq(void)
{
    QTestState *q = start();

    qtest_irq_intercept_out_named(q, "/machine/ni-fmu0", "sysbus-irq");
    write_fmu(q, SMINFO, 0x61);
    write_fmu(q, 8, 0xffffffff);
    g_assert_cmphex(qtest_readl(q, BASE + 8), ==, 0x210d);
    write_fmu(q, INJECT, 9); /* SMEN gates injection. */
    g_assert_cmphex(qtest_readl(q, BASE + STATUS), ==, 0);
    write_fmu(q, SMEN, 0x3ffff);
    write_fmu(q, INJECT, 9);
    g_assert_cmphex(qtest_readl(q, BASE + STATUS), ==, 0x60080901);
    g_assert_cmphex(qtest_readl(q, BASE + 0xe000), ==, 1 << 11);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 2));
    write_fmu(q, INJECT, 17);
    g_assert_cmphex(qtest_readl(q, BASE + STATUS), ==, 0x68080901);
    /* A partial W1C must not reclassify a critical fault as corrected ECC. */
    write_fmu(q, STATUS, (1U << 29) | (1U << 19) | (9 << 8));
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 2));
    write_fmu(q, STATUS, 0xffffffff);
    g_assert_cmphex(qtest_readl(q, BASE + 0xe000), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 2));
    write_fmu(q, INJECT, 14); /* Correctable legacy ECC is non-critical. */
    g_assert_cmphex(qtest_readl(q, BASE + STATUS), ==, 0x40000e01);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 2));
    write_fmu(q, STATUS, 0xffffffff);
    write_fmu(q, 8, 0x210c); /* Detection disabled. */
    write_fmu(q, INJECT, 9);
    g_assert_cmphex(qtest_readl(q, BASE + 0xe000), ==, 0);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readl(q, BASE + 8), ==, 1);
    g_assert_cmphex(qtest_readl(q, BASE + KEY), ==, 0);
    write_fmu(q, SMINFO, 0x61);
    g_assert_cmphex(qtest_readl(q, BASE + SMEN), ==, 0);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-ni-fmu/discovery", discovery);
    qtest_add_func("zena-ni-fmu/key-selection", key_and_selection);
    qtest_add_func("zena-ni-fmu/injection-irq", injection_and_irq);
    return g_test_run();
}
