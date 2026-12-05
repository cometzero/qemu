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

/* Actual PCI/SMMU RN344 uses this independent SAM instance. */
#define DMA_SAM (CMN_BASE + 0xae00000)
#define SMMU_BASE UINT64_C(0x1c0000000)

static void configure_hash(QTestState *q)
{
    qtest_writeq(q, DMA_SAM + 0xe00, 1);
    qtest_writeq(q, DMA_SAM + 0x3100, 0xffffffc00000ULL);
    qtest_writeq(q, DMA_SAM + 0xe80, 0x1c0);
    qtest_writeq(q, DMA_SAM + 0xea0, 8);
    qtest_writeq(q, DMA_SAM + 0xf00, 0x10c0cc08c04cULL);
    qtest_writeq(q, DMA_SAM + 0xf08, 0x1140d4094054ULL);
    qtest_writeq(q, DMA_SAM + 0x1100, 2);
}

static void sync_queue(QTestState *q, uint64_t queue, bool allowed)
{
    /* A real SMMUv3 CMD_SYNC fetch traverses its connected CMN requester. */
    qtest_writeq(q, queue, 0x46);
    qtest_writeq(q, queue + 8, 0);
    qtest_writeq(q, SMMU_BASE + 0x90, queue | 2);
    qtest_writel(q, SMMU_BASE + 0x20, 8);
    qtest_writel(q, SMMU_BASE + 0x98, 1);
    g_assert_cmphex(qtest_readl(q, SMMU_BASE + 0x9c),
                    ==, allowed ? 1 : 0x02000000);
}

static void hashed_dma(void)
{
    QTestState *q = qtest_init("-M zena-css -nodefaults");
    const uint64_t queue = 0x80010000;

    for (unsigned target = 0; target < 8; target++) {
        qtest_system_reset(q);
        configure_hash(q);
        sync_queue(q, queue + target * 64, true);
    }

    /* Only the selected target is consulted, after applying HASH_ADDR_MASK. */
    qtest_system_reset(q);
    configure_hash(q);
    qtest_writeq(q, DMA_SAM + 0xf08, 0x7ff0d4094054ULL);
    sync_queue(q, queue + 7 * 64, false);
    qtest_system_reset(q);
    configure_hash(q);
    qtest_writeq(q, DMA_SAM + 0xf08, 0x7ff0d4094054ULL);
    qtest_writeq(q, DMA_SAM + 0xe80, 0);
    sync_queue(q, queue + 7 * 64, true);

    /* Reset removes firmware configuration; disabling a range closes it. */
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readq(q, DMA_SAM + 0xe00), ==, 0x80);
    g_assert_cmphex(qtest_readq(q, DMA_SAM + 0xea0), ==, 0);
    g_assert_cmphex(qtest_readq(q, DMA_SAM + 0xf00), ==, 0);
    configure_hash(q);
    qtest_writeq(q, DMA_SAM + 0xe00, 0);
    sync_queue(q, queue, false);

    /* Out-of-range, stalled, malformed and unsupported modes fail closed. */
    static const struct {
        unsigned offset;
        uint64_t value;
    } denied[] = {
        { 0x3100, 0x7fc00000 }, /* End below the command queue */
        { 0x1100, 0 }, /* Requester stalled */
        { 0xea0, 0 }, /* Empty target group */
        { 0xea0, 3 }, /* Non-power-of-two hashing unsupported */
        { 0xe00, 3 }, /* HTG non-hash target selection unsupported */
        { 0xe00, 0xc1 }, /* Reserved trust encoding */
        { 0x1120, 1 }, /* CAL unsupported */
        { 0x3400, 4 }, /* Hierarchical hashing unsupported */
    };

    for (unsigned i = 0; i < ARRAY_SIZE(denied); i++) {
        qtest_system_reset(q);
        configure_hash(q);
        qtest_writeq(q, DMA_SAM + denied[i].offset, denied[i].value);
        sync_queue(q, queue, false);
    }

    /* A matching invalid non-hash target must not fall through to SCG. */
    qtest_system_reset(q);
    configure_hash(q);
    qtest_writeq(q, DMA_SAM + 0xc00, queue | 5);
    qtest_writeq(q, DMA_SAM + 0xcc0, queue);
    qtest_writeq(q, DMA_SAM + 0xd80, 0x7ff);
    sync_queue(q, queue, false);
    qtest_quit(q);
}

static void ras(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults");
    uint64_t hns = CMN_BASE + 0x24d0000;
    uint64_t hni = CMN_BASE + 0xa780000;

    g_assert_cmphex(qtest_readq(q, hns + 0xe040), ==, 0x5200008012c9a2ULL);
    g_assert_cmphex(qtest_readq(q, hni + 0xe800), ==, 0x30001e25);
    qtest_writeq(q, hns + 0xe048, 0x109);
    qtest_writeq(q, hns + 0xe850, 1);
    qtest_writeq(q, hns + 0xe848, 0x80000240);
    g_assert_cmphex(qtest_readq(q, hns + 0xe050), ==, 0x51000000);
    g_assert_cmphex(qtest_readq(q, hns + 0xe010), ==, 0);
    g_assert_cmphex(qtest_readq(q, hns + 0xe060), ==, 1ULL << 32);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x7e00), ==, 1);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x7010), ==, 0x41000000);
    qtest_writeq(q, CMN_BASE + 0x7010, 0x41000000);
    qtest_writeq(q, hns + 0xe050, UINT64_MAX);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0x7e00), ==, 0);
    g_assert_cmphex(qtest_readq(q, hns + 0xe050), ==, 0);

    qtest_writeq(q, hni + 0xe008, 0x109);
    qtest_writeq(q, hni + 0xe810, 1);
    qtest_writeq(q, hni + 0xe808, 0x80000240);
    g_assert_cmphex(qtest_readq(q, hni + 0xe010) & (1U << 30), ==, 0);
    qtest_writeq(q, hni + 0xe808, 0x80000220);
    g_assert_cmphex(qtest_readq(q, hni + 0xe010), ==, 0x50800000);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0xae00), ==, 1);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readq(q, CMN_BASE + 0xae00), ==, 0);
    g_assert_cmphex(qtest_readq(q, hns + 0xe060), ==, 0);
    qtest_quit(q);
}

static void cfg2_dtc_cycles(void)
{
    uint64_t base = CMN_BASE + 0x3d0000;
    uint64_t wrap = 1ULL << 40;
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults");

    qtest_irq_intercept_in(q, "/machine/ap/gic");
    qtest_writel(q, base + 0xa00, 0x401);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readq(q, base + 0xd940), ==, 0);
    qtest_writel(q, base + 0xda00, 0x41);
    qtest_writeq(q, base + 0xd940, wrap - 3);
    qtest_clock_step(q, 2);
    g_assert_cmphex(qtest_readq(q, base + 0xd940), ==, wrap - 1);
    g_assert_false(qtest_get_irq(q, 17));
    qtest_clock_step(q, 1);
    g_assert_true(qtest_get_irq(q, 17));
    g_assert_cmphex(qtest_readl(q, base + 0xda18), ==, 1 << 8);
    qtest_writel(q, base + 0xda20, 1 << 8);
    g_assert_false(qtest_get_irq(q, 17));
    qtest_clock_step(q, 128);
    qtest_writel(q, base + 0xa00, 1);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readq(q, base + 0xd940), ==, 128);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readq(q, base + 0xd940), ==, 0);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/arm-cmn-s3/cfg2-ras", ras);
    qtest_add_func("/arm-cmn-s3/discovery", discovery);
    qtest_add_func("/arm-cmn-s3/cfg2-dtc-cycles", cfg2_dtc_cycles);
    qtest_add_func("/arm-cmn-s3/configuration", configuration);
    qtest_add_func("/arm-cmn-s3/hashed-dma", hashed_dma);
    return g_test_run();
}
