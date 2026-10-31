/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define PRIMARY 0x2a000000ULL
#define SECONDARY 0x2a200000ULL
#define MHU 0x2a300000ULL

/* Walk every domain, including CD1 which reference SCP currently skips. */
static void walk(QTestState *q, uint64_t base, unsigned offset,
                 uint64_t *visited, unsigned *nodes, unsigned *apus)
{
    unsigned page = offset / 4096;
    uint32_t type, count;

    g_assert_cmpuint(offset & 4095, ==, 0);
    g_assert_cmpuint(page, <, 64);
    g_assert_false(*visited & (1ULL << page));
    *visited |= 1ULL << page;
    (*nodes)++;
    type = qtest_readl(q, base + offset) & 0xffff;
    if (type <= 3) {
        count = qtest_readl(q, base + offset + 4);
        g_assert_cmpuint(count, >, 0);
        g_assert_cmpuint(count, <=, 26);
        for (unsigned i = 0; i < count; i++) {
            walk(q, base, qtest_readl(q, base + offset + 8 + i * 4),
                 visited, nodes, apus);
        }
    } else if (type != 6) {
        g_assert_true(type == 4 || type == 5 || type == 9);
        count = qtest_readl(q, base + offset + 0x24);
        g_assert_cmpuint(count, <=, 1);
        if (count) {
            uint32_t apu = qtest_readl(q, base + offset + 0x2c);

            g_assert_cmphex(qtest_readl(q, base + offset + 0x28), ==, 0);
            g_assert_cmphex(qtest_readl(q, base + apu + 0xff8), ==, 8);
            g_assert_cmphex(qtest_readl(q, base + apu + 0xffc), ==, 1);
            (*apus)++;
        }
    }
}

static void discovery(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    static const struct {
        uint64_t base;
        unsigned nodes, apus;
    } expected[] = {
        { PRIMARY, 52, 8 }, { SECONDARY, 9, 1 }, { MHU, 23, 1 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(expected); i++) {
        unsigned nodes = 0, apus = 0;
        uint64_t visited = 0;

        walk(q, expected[i].base, 0, &visited, &nodes, &apus);
        g_assert_cmpuint(nodes, ==, expected[i].nodes);
        g_assert_cmpuint(apus, ==, expected[i].apus);
        qtest_writel(q, expected[i].base + 8, UINT32_MAX);
        g_assert_cmphex(qtest_readl(q, expected[i].base + 8), ==, 0x1000);
    }
    /* Actual node IDs are not synthetic array indices. */
    g_assert_cmphex(qtest_readl(q, PRIMARY + 0xc000), ==, 0x160009);
    g_assert_cmphex(qtest_readl(q, MHU + 0x6000), ==, 0x110006);
    qtest_quit(q);
}

static void apu_config(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint64_t a = SECONDARY + 0x6000;
    static const uint32_t mask[] = {
        0xfffff003, UINT32_MAX, 0xfffff00f, UINT32_MAX,
        0x0fff0fff, 0x0fff0fff,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(mask); i++) {
        qtest_writel(q, a + i * 4, i ? UINT32_MAX : 0xfffffffb);
        g_assert_cmphex(qtest_readl(q, a + i * 4), ==, mask[i]);
    }
    qtest_writel(q, a + 0xff8, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, a + 0xff8), ==, 15);
    qtest_writel(q, a + 0xff8, 0);
    g_assert_cmphex(qtest_readl(q, a + 0xff8), ==, 9);
    qtest_writel(q, a, mask[0] | 4);
    for (unsigned i = 0; i < ARRAY_SIZE(mask); i++) {
        qtest_writel(q, a + i * 4, 0);
        g_assert_cmphex(qtest_readl(q, a + i * 4), ==,
                        i ? mask[i] : (mask[i] | 4));
    }
    /* A different region remains independently writable. */
    qtest_writel(q, a + 32, 0x12345001);
    g_assert_cmphex(qtest_readl(q, a + 32), ==, 0x12345001);
    qtest_writel(q, a + 0xffc, 0);
    g_assert_cmphex(qtest_readl(q, a + 0xffc), ==, 1);

    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, a + 0xff8), ==, 8);
    g_assert_cmphex(qtest_readl(q, a), ==, 0);
    g_assert_cmphex(qtest_readl(q, a + 32), ==, 0);
    qtest_writel(q, a, 0x87654001);
    g_assert_cmphex(qtest_readl(q, a), ==, 0x87654001);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-ni710ae/discovery", discovery);
    qtest_add_func("zena-ni710ae/apu-config-lock-reset", apu_config);
    return g_test_run();
}
