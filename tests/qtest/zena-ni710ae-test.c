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

static void check_discovery(QTestState *q, uint64_t base, unsigned node_count,
                            unsigned apu_count)
{
    unsigned nodes = 0, apus = 0;
    uint64_t visited = 0;

    g_assert_cmphex(qtest_readl(q, base + 0xfe0), ==, 0x3d);
    walk(q, base, 0, &visited, &nodes, &apus);
    g_assert_cmpuint(nodes, ==, node_count);
    g_assert_cmpuint(apus, ==, apu_count);
    qtest_writel(q, base + 8, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, base + 8), ==, 0x1000);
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
        check_discovery(q, expected[i].base, expected[i].nodes,
                        expected[i].apus);
    }
    /* Actual node IDs are not synthetic array indices. */
    g_assert_cmphex(qtest_readl(q, PRIMARY + 0xc000), ==, 0x160009);
    g_assert_cmphex(qtest_readl(q, MHU + 0x6000), ==, 0x110006);
    qtest_quit(q);
}

static void cfg2_v23_discovery(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults");

    check_discovery(q, 0x11000000, 27, 3);
    check_discovery(q, 0x12000000, 16, 1);
    for (unsigned i = 0; i < 4; i++) {
        check_discovery(q, 0x140e20000ULL + i * 0x4000000, 18, 3);
    }
    check_discovery(q, 0x20000d3020000ULL, 35, 7);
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

static void shared_sram(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t base[] = { 0x40000000, 0x48000000 };
    const uint64_t apu[] = { PRIMARY + 0x2e000, PRIMARY + 0x30000 };

    for (unsigned i = 0; i < ARRAY_SIZE(base); i++) {
        qtest_writel(q, base[i], 0x12340000 + i);
        qtest_writel(q, base[i] + 0x7ffffc, 0x56780000 + i);
        /* Keep physical addresses at the completer-side filter. */
        qtest_writel(q, apu[i] + 8, base[i] + 0x7ff000);
        qtest_writel(q, apu[i] + 16, 8 << 8); /* Secure read-only */
        qtest_writel(q, apu[i], base[i] | 1);
        qtest_writel(q, apu[i] + 0xff8, 1);
        qtest_writel(q, base[i], 0);
        qtest_writel(q, base[i] + 0x7ffffc, 0);
        g_assert_cmphex(qtest_readl(q, base[i]), ==, 0x12340000 + i);
        g_assert_cmphex(qtest_readl(q, base[i] + 0x7ffffc), ==,
                        0x56780000 + i);
        qtest_writel(q, apu[i] + 16, 0);
        g_assert_cmphex(qtest_readl(q, base[i]), ==, 0);
        qtest_writel(q, apu[i] + 16, 10 << 8);
        qtest_writel(q, base[i], 0x9abc0000 + i);
        g_assert_cmphex(qtest_readl(q, base[i]), ==, 0x9abc0000 + i);
        /* Lock must not let a later writer broaden permissions. */
        qtest_writel(q, apu[i] + 16, 8 << 8);
        qtest_writel(q, apu[i], base[i] | 5);
        qtest_writel(q, apu[i] + 16, 10 << 8);
        qtest_writel(q, base[i], 0);
        g_assert_cmphex(qtest_readl(q, base[i]), ==, 0x9abc0000 + i);
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    for (unsigned i = 0; i < ARRAY_SIZE(base); i++) {
        g_assert_cmphex(qtest_readl(q, apu[i] + 0xff8), ==, 8);
        qtest_writel(q, base[i], 0xdef00000 + i);
        g_assert_cmphex(qtest_readl(q, base[i]), ==, 0xdef00000 + i);
    }
    qtest_quit(q);
}

static void apuid_entities(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t base[] = { 0x40000000, 0x48000000 };
    const uint64_t apu[] = { PRIMARY + 0x2e000, PRIMARY + 0x30000 };
    static const struct {
        uint32_t valid, low, high;
        bool read, write;
    } cases[] = {
        { 1, 10U << 8, 0, true, true },     /* Explicit ID0, slot0. */
        { 1, 0, 0, false, false },         /* Matching deny. */
        { 1, (10U << 8) | 7, 0, false, false }, /* No default. */
        { 2, (10U << 24) | (7U << 16) | (8U << 8), 0, true, false },
        { 2, 10U << 8, 0, false, false },  /* Explicit deny beats default. */
        { 2, 10U << 24, 0, true, true },    /* Slot1. */
        { 4, 0, 8U << 8, true, false },    /* Slot2. */
        { 8, 0, 2U << 24, false, true },   /* Slot3. */
        /* TRM warns duplicate IDs can combine permissions. */
        { 9, 8U << 8, 2U << 24, true, true },
    };

    for (unsigned n = 0; n < ARRAY_SIZE(base); n++) {
        qtest_writel(q, apu[n] + 8, base[n]);
        qtest_writel(q, apu[n] + 16, 10 << 8);
        qtest_writel(q, apu[n], base[n] | 1);
        qtest_writel(q, apu[n] + 0xff8, 1);
        for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
            /* Establish and restore data through the same protected path. */
            qtest_writel(q, apu[n] + 8, base[n]);
            qtest_writel(q, apu[n] + 16, 10 << 8);
            qtest_writel(q, base[n], 0x12345678);
            qtest_writel(q, apu[n] + 16, cases[i].low);
            qtest_writel(q, apu[n] + 20, cases[i].high);
            qtest_writel(q, apu[n] + 8, base[n] | cases[i].valid);
            g_assert_cmphex(qtest_readl(q, base[n]), ==,
                            cases[i].read ? 0x12345678 : 0);
            qtest_writel(q, base[n], 0xabcdef01);
            qtest_writel(q, apu[n] + 8, base[n]);
            qtest_writel(q, apu[n] + 16, 10 << 8);
            g_assert_cmphex(qtest_readl(q, base[n]), ==,
                            cases[i].write ? 0xabcdef01 : 0x12345678);
        }
        /* Lock explicit deny, then attempt to grant the default permission. */
        qtest_writel(q, apu[n] + 16, 0);
        qtest_writel(q, apu[n] + 8, base[n] | 1);
        qtest_writel(q, apu[n], base[n] | 5);
        qtest_writel(q, apu[n] + 8, base[n]);
        qtest_writel(q, apu[n] + 16, 10 << 8);
        g_assert_cmphex(qtest_readl(q, base[n]), ==, 0);
        g_assert_cmphex(qtest_readl(q, apu[n] + 8), ==, base[n] | 1);
    }
    qtest_system_reset(q);
    for (unsigned n = 0; n < ARRAY_SIZE(base); n++) {
        g_assert_cmphex(qtest_readl(q, apu[n] + 0xff8), ==, 8);
        g_assert_cmphex(qtest_readl(q, apu[n] + 8), ==, 0);
        qtest_writel(q, base[n], 0x12345678);
        g_assert_cmphex(qtest_readl(q, base[n]), ==, 0x12345678);
    }
    qtest_quit(q);
}

static void primary_fmu(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t fmu = 0x32000000;
    const uint64_t apu = PRIMARY + 0x2e000;
    const uint64_t status = fmu + 23 * 64 + 0x10;

    qtest_irq_intercept_out_named(q, "/machine/si/ni-primary-fmu",
                                  "sysbus-irq");
    g_assert_cmpuint(qtest_readl(q, fmu + 0xffc8), ==, 45);
    g_assert_cmphex(qtest_readl(q, fmu + 23 * 64 + 0x20), ==, 0xe0005);
    g_assert_cmphex(qtest_readl(q, fmu + 44 * 64 + 0x20), ==, 0x61);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 8, 0x210d);
    qtest_writel(q, apu + 0xff8, 3); /* No regions: all requests denied. */
    qtest_writel(q, 0x40000000, 1);
    g_assert_cmphex(qtest_readl(q, status), ==, 0); /* SMEN still disabled. */
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe210, 0xe0005);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe204, 1 << 10);
    /* Actual faults must not depend on the software injection selector. */
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe210, 0x61);
    qtest_writel(q, 0x40000000, 1);
    g_assert_cmphex(qtest_readl(q, status), ==, 0x60000a01);
    g_assert_cmphex(qtest_readl(q, fmu + 0xe210), ==, 0x61);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 2));
    g_assert_cmphex(qtest_readl(q, fmu + 0xe000), ==, 1 << 23);
    qtest_readl(q, 0x40000000);
    g_assert_cmphex(qtest_readl(q, status), ==, 0x68000a01);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, status, 0);
    g_assert_cmphex(qtest_readl(q, status), ==, 0x68000a01);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, status, 0x900);
    g_assert_cmphex(qtest_readl(q, status), ==, 0x68000201);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, status, 0x40000900);
    g_assert_cmphex(qtest_readl(q, status), ==, 0xa00);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, status, 0x6f380000);
    g_assert_cmphex(qtest_readl(q, status), ==, 0xa00);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 2));
    /* Record 44 exercises the upper half of the summary bitmap. */
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe204, 1 << 10);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe208, 10);
    g_assert_cmphex(qtest_readl(q, fmu + 0xe000), ==, 0);
    g_assert_cmphex(qtest_readl(q, fmu + 0xe004), ==, 1 << 12);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, fmu + 0xe000), ==, 0);
    g_assert_cmphex(qtest_readl(q, fmu + 0xe004), ==, 0);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_quit(q);
}

static void shared_sram_boundary(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t apu = PRIMARY + 0x2e000;
    const uint64_t boundary = 0x40001000;

    qtest_writel(q, apu + 16, 10 << 8);
    qtest_writel(q, apu, 0x40000001);
    qtest_writel(q, apu + 0xff8, 1);
    for (unsigned first = 1; first < 8; first++) {
        uint64_t addr = boundary - first;
        uint64_t allowed = (1ULL << (first * 8)) - 1;

        qtest_writel(q, apu + 8, boundary);
        qtest_writeq(q, addr, UINT64_MAX);
        qtest_writel(q, apu + 8, boundary - 4096);
        g_assert_cmphex(qtest_readq(q, addr), ==, allowed);
        qtest_writeq(q, addr, 0);
        qtest_writel(q, apu + 8, boundary);
        g_assert_cmphex(qtest_readq(q, addr), ==, ~allowed);
    }
    qtest_quit(q);
}

static void dma_requester(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t apu = PRIMARY + 0x20000;
    const uint64_t src = 0x120001000ULL, dst = 0x40002000;
    const uint64_t fmu = 0x32000000, ch = 0x08001000;

    qtest_writel(q, src, 0x12345678);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe210, 0x70004);
    qtest_writel(q, fmu + 0xe200, 0xbe);
    qtest_writel(q, fmu + 0xe204, 1 << 10);
    qtest_writel(q, apu + 8, 0xfffff000);
    qtest_writel(q, apu + 12, 0xff);
    qtest_writel(q, apu, 1);
    qtest_writel(q, apu + 0xff8, 7);
    qtest_writel(q, 0x0800010c, 1);
    for (unsigned i = 0; i < 2; i++) {
        qtest_writel(q, dst, 0xaabbccdd);
        qtest_writel(q, apu + 16, (i ? 8 : 10) << 8);
        qtest_writel(q, ch, 2);
        qtest_writel(q, ch + 8, 3);
        qtest_writel(q, ch + 12, 0x00200202);
        qtest_writel(q, ch + 16, (uint32_t)src);
        qtest_writel(q, ch + 20, src >> 32);
        qtest_writel(q, ch + 24, dst);
        qtest_writel(q, ch + 32, 0x00010001);
        qtest_writel(q, ch + 40, 0);
        qtest_writel(q, ch + 44, 0);
        qtest_writel(q, ch + 48, 0x00010001);
        qtest_writel(q, ch, 1);
        qtest_clock_step(q, 10);
        g_assert_cmphex(qtest_readl(q, dst), ==,
                        i ? 0xaabbccdd : 0x12345678);
        g_assert_cmphex(qtest_readl(q, ch + 0x90), ==, i ? 0x20001 : 0);
        g_assert_cmphex(qtest_readl(q, fmu + 7 * 64 + 16), ==,
                        i ? 0x60000a01 : 0);
    }
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-ni710ae/discovery", discovery);
    qtest_add_func("zena-ni710ae/cfg2-v23-discovery", cfg2_v23_discovery);
    qtest_add_func("zena-ni710ae/apu-config-lock-reset", apu_config);
    qtest_add_func("zena-ni710ae/shared-sram-enforcement", shared_sram);
    qtest_add_func("zena-ni710ae/apuid-entities", apuid_entities);
    qtest_add_func("zena-ni710ae/primary-fmu-actual-fault", primary_fmu);
    qtest_add_func("zena-ni710ae/shared-sram-page-boundary",
                   shared_sram_boundary);
    qtest_add_func("zena-ni710ae/dma-requester", dma_requester);
    return g_test_run();
}
