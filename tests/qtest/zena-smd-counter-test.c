/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define CONTROL UINT64_C(0x20000d0100000)
#define READ (CONTROL + 0x10000)

static void counter(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                             "-smp 10 -nodefaults");
    uint64_t stopped;

    g_assert_cmphex(qtest_readl(q, CONTROL), ==, 0);
    g_assert_cmphex(qtest_readl(q, CONTROL + 0x20), ==, 0);
    g_assert_cmphex(qtest_readl(q, CONTROL + 0xfe0), ==, 0x9c);
    g_assert_cmphex(qtest_readl(q, READ + 0xfe0), ==, 0x9d);
    qtest_clock_step(q, 80);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 0);

    /* FVP ignores reference SCP's 64-bit stores to the 32-bit extensions. */
    qtest_writel(q, CONTROL + 0xc0, 1);
    qtest_writeq(q, CONTROL + 0xc0, 0);
    g_assert_cmpuint(qtest_readl(q, CONTROL + 0xc0), ==, 1);
    qtest_writel(q, CONTROL + 0xc0, 0);
    qtest_writeq(q, CONTROL + 0xd0, 8);
    g_assert_cmpuint(qtest_readl(q, CONTROL + 0xd0), ==, 0);
    qtest_writel(q, CONTROL + 0x20, 125000000);
    qtest_writeq(q, CONTROL + 8, 0x100000002ULL);
    qtest_writel(q, CONTROL, 0x101);
    g_assert_cmphex(qtest_readl(q, CONTROL + 4), ==, 0x100);
    qtest_clock_step(q, 7);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 0x100000002ULL);
    /* Rewriting an enabled CNTCR must preserve the fractional REFCLK cycle. */
    qtest_writel(q, CONTROL, 0x101);
    qtest_clock_step(q, 1);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 0x100000003ULL);
    g_assert_cmphex(qtest_readl(q, READ + 4), ==, 1);
    qtest_writeq(q, CONTROL + 8, 0); /* Enabled counter value is read-only. */
    g_assert_cmpuint(qtest_readq(q, CONTROL + 8), ==, 0x100000003ULL);

    qtest_writel(q, CONTROL, 0x100);
    stopped = qtest_readq(q, READ);
    qtest_clock_step(q, 800);
    g_assert_cmpuint(qtest_readq(q, READ), ==, stopped);
    qtest_writeq(q, CONTROL + 8, 0);
    qtest_writel(q, CONTROL + 0xd0, 8);
    qtest_writeq(q, CONTROL + 0xd0, 1);
    g_assert_cmpuint(qtest_readl(q, CONTROL + 0xd0), ==, 8);
    qtest_writel(q, CONTROL, 0x101);
    qtest_clock_step(q, 80);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 80);
    /* FID is frequency metadata: 125MHz REFCLK x increment8 remains1GHz. */
    qtest_writel(q, CONTROL + 0x20, 100000000);
    qtest_clock_step(q, 80);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 160);
    qtest_writel(q, CONTROL + 0xd0, 3); /* Unsupported non-power-of-two. */
    g_assert_cmpuint(qtest_readl(q, CONTROL + 0xd0), ==, 8);
    qtest_writeq(q, READ, 0); /* Read frame cannot modify the counter. */
    g_assert_cmpuint(qtest_readq(q, READ), ==, 160);
    qtest_writel(q, CONTROL, 0);
    qtest_writel(q, CONTROL + 0xd0, 0);
    qtest_writeq(q, CONTROL + 8, UINT64_MAX);
    qtest_clock_step(q, 80);
    g_assert_cmpuint(qtest_readq(q, READ), ==, UINT64_MAX);
    qtest_writel(q, CONTROL, 1);
    qtest_clock_step(q, 8);
    g_assert_cmpuint(qtest_readq(q, READ), ==, 0);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-smd-counter/control-read-frames", counter);
    return g_test_run();
}
