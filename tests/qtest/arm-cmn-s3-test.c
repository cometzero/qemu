/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bitops.h"

#define CMN_BASE 0x100000000ULL

static void discovery(void)
{
    QTestState *q = qtest_init("-M zena-css -smp 4 -nodefaults");
    unsigned pending[256] = { 0 };
    unsigned next = 0, count = 1, xps = 0, sams = 0, hns = 0;

    while (next < count) {
        uint64_t base = CMN_BASE + pending[next++];
        uint64_t info = qtest_readq(q, base);
        uint64_t children = qtest_readq(q, base + 0x80);
        unsigned first = extract64(children, 16, 16);
        unsigned size = extract64(children, 0, 16);

        g_assert_cmphex(qtest_readl(q, base), ==, (uint32_t)info);
        g_assert_cmphex(qtest_readl(q, base + 4), ==, info >> 32);
        xps += (info & 0xffff) == 6;
        sams += (info & 0xffff) == 0xf;
        hns += (info & 0xffff) == 0x200;
        g_assert_cmpuint(count + size, <, ARRAY_SIZE(pending));
        for (unsigned n = 0; n < size; n++) {
            uint64_t ptr = qtest_readq(q, base + first + n * 8);

            g_assert_cmphex(ptr & 0x8000ffff, ==, 0);
            pending[count++] = ptr;
        }
    }
    g_assert_cmpuint(count, ==, 106);
    g_assert_cmpuint(xps, ==, 24);
    g_assert_cmpuint(sams, ==, 21);
    g_assert_cmpuint(hns, ==, 8);
    g_assert_cmphex(qtest_readq(q, CMN_BASE), ==, 0x40002);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x100), ==, 0xac20000);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x24a0000), ==, 0x48000f);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x24a0900), ==,
                    0x1000020ac001010ULL);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x24a0908), ==,
                    0x48082016d6ULL);
    qtest_writeq(q, CMN_BASE, UINT64_MAX);
    qtest_writeq(q, CMN_BASE + 0x100, UINT64_MAX);
    qtest_writeq(q, CMN_BASE + 0x24a0900, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, CMN_BASE), ==, 0x40002);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x100), ==, 0xac20000);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x24a0900), ==,
                    0x1000020ac001010ULL);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x10000), ==, 0);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x3fffff00), ==, 0);
    qtest_quit(q);
}

static void configuration(void)
{
    QTestState *q = qtest_init("-M zena-css -smp 4 -nodefaults");
    const uint64_t rnsam = CMN_BASE + 0x24a0000;
    static const unsigned indices[] = { 0, 23, 24, 31 };
    const uint64_t region_mask = 0x7f0fffffffff7eddULL;

    g_assert_cmphex(qtest_readq(q, rnsam + 0x1100), ==,
                    (1ULL << 60) | (4ULL << 48) | 1);
    for (unsigned i = 0; i < ARRAY_SIZE(indices); i++) {
        unsigned n = indices[i];
        unsigned cfg1 = (n < 24 ? 0xc00 : 0x2000) + n * 8;
        unsigned cfg2 = (n < 24 ? 0xcc0 : 0x2400) + n * 8;

        g_assert_cmphex(qtest_readq(q, rnsam + cfg1), ==, 0x80);
        qtest_writeq(q, rnsam + cfg1, UINT64_MAX);
        g_assert_cmphex(qtest_readq(q, rnsam + cfg1), ==, region_mask);
        qtest_writeq(q, rnsam + cfg2, UINT64_MAX);
        g_assert_cmphex(qtest_readq(q, rnsam + cfg2), ==,
                        0x000fffffffff0000ULL);
    }
    qtest_writel(q, rnsam + 0xc00, 0x12340085);
    qtest_writel(q, rnsam + 0xc04, 0x02000000);
    g_assert_cmphex(qtest_readq(q, rnsam + 0xc00), ==,
                    0x0200000012340085ULL);
    qtest_writeq(q, rnsam + 0xd80, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, rnsam + 0xd80), ==,
                    0x00007ff7ff7ff7ffULL);
    qtest_writeq(q, rnsam + 0x1100, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x1100), ==,
                    0x77ff00000007ff03ULL);
    qtest_writeq(q, rnsam + 0x980, UINT64_MAX);
    qtest_writeq(q, rnsam + 0x988, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x980), ==, 1);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x988), ==, 1);
    qtest_writeq(q, rnsam + 0x2100, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x2100), ==, 0);

    /* Programming one RN cannot alter another requester's SAM. */
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x28a0c00), ==, 0x80);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x28a0d80), ==, 0);

    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readq(q, rnsam + 0xc00), ==, 0x80);
    g_assert_cmphex(qtest_readq(q, rnsam + 0xcc0), ==, 0);
    g_assert_cmphex(qtest_readq(q, rnsam + 0xd80), ==, 0);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x1100), ==,
                    (1ULL << 60) | (4ULL << 48) | 1);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x980), ==, 0);
    g_assert_cmphex(qtest_readq(q, rnsam + 0x988), ==, 0);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/arm-cmn-s3/discovery", discovery);
    qtest_add_func("/arm-cmn-s3/configuration", configuration);
    return g_test_run();
}
