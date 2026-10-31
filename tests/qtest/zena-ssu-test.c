/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define SSU 0x2a500000
#define VALID (1U << 30)
#define OVERFLOW (1U << 27)

static void write_ssu(QTestState *q, unsigned off, uint32_t value)
{
    qtest_writel(q, SSU + 0x804, 0xbe);
    qtest_writel(q, SSU + off, value);
}

static void key_and_status(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    g_assert_cmphex(qtest_readl(q, SSU), ==, 2);
    g_assert_cmphex(qtest_readl(q, SSU + 8), ==, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0x800), ==, 0x71);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0xfe0), ==, 0xd1);
    qtest_writel(q, SSU + 0x814, 0x1234); /* Locked write is rejected. */
    g_assert_cmphex(qtest_readl(q, SSU + 0x814), ==, 0);
    g_assert_cmphex(qtest_readl(q, SSU + 0x10), ==, VALID | 0x201);
    qtest_writel(q, SSU + 0x804, 0xbb); /* Second syndrome overflows. */
    g_assert_cmphex(qtest_readl(q, SSU + 0x804), ==, 0);
    g_assert_cmphex(qtest_readl(q, SSU + 0x10), ==,
                    VALID | OVERFLOW | 0x201);
    write_ssu(q, 0x10, VALID | OVERFLOW);
    g_assert_cmphex(qtest_readl(q, SSU + 0x10) & (VALID | OVERFLOW), ==, 0);
    qtest_writel(q, SSU + 0x804, 0xbe);
    g_assert_cmphex(qtest_readl(q, SSU + 0x804), ==, 0xbe);
    qtest_writel(q, SSU + 0x804, 0xbe); /* Unlock-unlock is an error. */
    g_assert_cmphex(qtest_readl(q, SSU + 0x804), ==, 0);
    g_assert_cmphex(qtest_readl(q, SSU + 0x10), ==, VALID | 0x201);
    write_ssu(q, 0x814, 0x12345678);
    g_assert_cmphex(qtest_readl(q, SSU + 0x814), ==, 0x5678);
    g_assert_cmphex(qtest_readl(q, SSU + 0x804), ==, 0);
    write_ssu(q, 0x800, 0xffffffff);
    g_assert_cmphex(qtest_readl(q, SSU + 0x800), ==, 0x73);
    qtest_quit(q);
}

static void state_machine(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_irq_intercept_out_named(q, "/machine/si/ssu", "state");
    write_ssu(q, 0x810, 0);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 2);
    g_assert_true(qtest_get_irq(q, 1));
    write_ssu(q, 0x810, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 4);
    g_assert_true(qtest_get_irq(q, 2));
    g_assert_false(qtest_get_irq(q, 1));
    write_ssu(q, 0x810, 0);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 2);
    write_ssu(q, 8, 0);
    write_ssu(q, 0x810, 2); /* ED gates software error transitions. */
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 2);
    write_ssu(q, 8, 1);
    write_ssu(q, 0x810, 2);
    write_ssu(q, 0x810, 0); /* Critical state needs reset. */
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 8);
    g_assert_true(qtest_get_irq(q, 3));
    g_assert_cmphex(qtest_readl(q, SSU + 0x810), ==, 0);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 1);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 3));
    qtest_quit(q);
}

static void fault_inputs(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    write_ssu(q, 0x810, 0);
    qtest_set_irq_in(q, "/machine/si/ssu", NULL, 1, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 2); /* NCR masked. */
    write_ssu(q, 0x800, 0x73);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 4);
    qtest_set_irq_in(q, "/machine/si/ssu", NULL, 1, 0);
    write_ssu(q, 0x810, 0);
    write_ssu(q, 8, 0);
    /* A real root FMU output is wired to both GIC and SSU. */
    qtest_set_irq_in(q, "/machine/si/fmu0", NULL, 0, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 2);
    g_assert_cmphex(qtest_readl(q, 0x30000210) & 1, ==, 1);
    write_ssu(q, 8, 1);
    g_assert_cmphex(qtest_readl(q, SSU + 0x808), ==, 8);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-ssu/key-status", key_and_status);
    qtest_add_func("zena-ssu/state-machine", state_machine);
    qtest_add_func("zena-ssu/fault-inputs", fault_inputs);
    return g_test_run();
}
