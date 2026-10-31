/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define COUNTER UINT64_C(0x20000d0100000)
#define CONTROL 0x1a810000
#define SECURE 0x1a820000
#define NONSECURE 0x1a830000

static void shared_counter(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");

    qtest_irq_intercept_out_named(q, "/machine/ap-timer", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, CONTROL + 8), ==, 0x11);
    g_assert_cmpuint(qtest_readl(q, CONTROL), ==, 125000000);
    qtest_writel(q, CONTROL, 100000000);
    g_assert_cmpuint(qtest_readl(q, NONSECURE + 0x10), ==, 100000000);
    g_assert_cmpuint(qtest_readl(q, SECURE + 0x10), ==, 100000000);
    qtest_writel(q, CONTROL + 4, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, CONTROL + 4), ==, 3);
    qtest_writel(q, CONTROL + 0x40, UINT32_MAX);
    qtest_writel(q, CONTROL + 0x44, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, CONTROL + 0x40), ==, 0x25);
    g_assert_cmphex(qtest_readl(q, CONTROL + 0x44), ==, 0x25);
    qtest_writel(q, COUNTER + 0xd0, 8);
    qtest_writel(q, COUNTER, 0x101);
    qtest_writel(q, NONSECURE + 0x28, 80);
    qtest_writel(q, NONSECURE + 0x2c, 1);
    qtest_writel(q, SECURE + 0x28, 160);
    qtest_writel(q, SECURE + 0x2c, 1);
    qtest_clock_step(q, 79);
    g_assert_cmpuint(qtest_readq(q, NONSECURE), ==, 72);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 72);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 1);
    g_assert_cmphex(qtest_readl(q, NONSECURE + 0x2c), ==, 5);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, NONSECURE + 0x2c, 3);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, COUNTER, 0x100);
    qtest_clock_step(q, 800);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 80);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, COUNTER, 0x101);
    qtest_clock_step(q, 80);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_writel(q, SECURE + 0x28, 80);
    qtest_writel(q, COUNTER + 0xd0, 1);
    qtest_clock_step(q, 632);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 8);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 240);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, SECURE + 0x2c), ==, 0);
    g_assert_cmphex(qtest_readl(q, NONSECURE + 0x2c), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 800);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 0);
    g_assert_cmpuint(qtest_readl(q, CONTROL), ==, 125000000);
    g_assert_cmphex(qtest_readl(q, CONTROL + 4), ==, 0);
    qtest_quit(q);
}

static void counter_wrap(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");

    qtest_irq_intercept_out_named(q, "/machine/ap-timer", "sysbus-irq");
    qtest_writeq(q, COUNTER + 8, UINT64_C(0xfffffffffffffff0));
    qtest_writel(q, COUNTER + 0xd0, 8);
    qtest_writel(q, COUNTER, 0x101);
    qtest_clock_step(q, 24);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 8);
    /* This unreachable deadline must not schedule callbacks in the past. */
    qtest_writeq(q, SECURE + 0x20, UINT64_C(0xfffffffffffffff8));
    qtest_writel(q, SECURE + 0x2c, 1);
    qtest_clock_step(q, 8);
    g_assert_cmpuint(qtest_readq(q, SECURE), ==, 16);
    g_assert_cmphex(qtest_readl(q, SECURE + 0x2c), ==, 1);
    qtest_writeq(q, SECURE + 0x20, 32);
    qtest_clock_step(q, 16);
    g_assert_cmphex(qtest_readl(q, SECURE + 0x2c), ==, 5);

    qtest_system_reset(q);
    qtest_writeq(q, COUNTER + 8, UINT64_MAX - 1);
    qtest_writeq(q, SECURE + 0x20, UINT64_MAX);
    qtest_writel(q, SECURE + 0x2c, 1);
    qtest_writel(q, COUNTER, 1);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 8);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_clock_step(q, 8);
    /* Observe IRQ before any timer-register read can hide a missed edge. */
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, SECURE + 0x2c), ==, 1);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-smd-timer/shared-counter", shared_counter);
    qtest_add_func("zena-smd-timer/counter-wrap", counter_wrap);
    return g_test_run();
}
