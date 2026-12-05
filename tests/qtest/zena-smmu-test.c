/*
 * Zena PCI requester -> SMMUv3 -> AP memory integration.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/generic-pcihost.h"
#include "libqos/qos-iommu-testdev.h"
#include "hw/arm/smmuv3-common.h"

#define SMMU_BASE UINT64_C(0x1c0000000)
#define ECAM_BASE UINT64_C(0x10000000000)
#define STRTAB   UINT64_C(0x80010000)
#define PGTABLE  UINT64_C(0x80020000)
#define CMDQ     UINT64_C(0x80030000)
#define EVENTQ   UINT64_C(0x80040000)
#define CDTABLE  UINT64_C(0x80050000)
#define S1TABLE  UINT64_C(0x80060000)
#define IOVA     UINT64_C(0x6000)
#define TARGET   UINT64_C(0x80006000)
#define RN344_STATUS UINT64_C(0x10ae01100)

typedef struct ZenaSMMUTest {
    QTestState *qts;
    QGenericPCIBus bus;
    QPCIDevice *dev;
    QPCIBar bar;
    uint32_t prod;
} ZenaSMMUTest;

static void setup_machine(ZenaSMMUTest *s, const char *machine)
{
    s->qts = qtest_initf("-M %s -nodefaults -device iommu-testdev,addr=1",
                         machine);
    qpci_init_generic(&s->bus, s->qts, NULL, false);
    s->bus.ecam_alloc_ptr = ECAM_BASE;
    s->bus.bus.mmio_alloc_ptr = 0x60000000;
    s->bus.bus.mmio_limit = 0x80000000;
    s->dev = qpci_device_find(&s->bus.bus, QPCI_DEVFN(1, 0));
    g_assert_nonnull(s->dev);
    qpci_device_enable(s->dev);
    s->bar = qpci_iomap(s->dev, 0, NULL);

    qtest_writeq(s->qts, SMMU_BASE + A_STRTAB_BASE, STRTAB);
    qtest_writel(s->qts, SMMU_BASE + A_STRTAB_BASE_CFG, 5);
    qtest_writeq(s->qts, SMMU_BASE + A_CMDQ_BASE, CMDQ | 4);
    qtest_writeq(s->qts, SMMU_BASE + A_EVENTQ_BASE, EVENTQ | 4);
    qtest_writel(s->qts, SMMU_BASE + A_CR0, 0xd);
    g_assert_cmphex(qtest_readl(s->qts, SMMU_BASE + A_CR0ACK), ==, 0xd);
}

static void setup(ZenaSMMUTest *s)
{
    setup_machine(s, "zena-css");
}

static void cleanup(ZenaSMMUTest *s)
{
    g_free(s->dev);
    qtest_quit(s->qts);
}

static void command(ZenaSMMUTest *s, uint64_t cmd)
{
    qtest_writeq(s->qts, CMDQ + (s->prod % 16) * 16, cmd);
    qtest_writeq(s->qts, CMDQ + (s->prod % 16) * 16 + 8, 0);
    s->prod = (s->prod + 1) % 32;
    qtest_writel(s->qts, SMMU_BASE + A_CMDQ_PROD, s->prod);
    g_assert_cmphex(qtest_readl(s->qts, SMMU_BASE + A_CMDQ_CONS), ==,
                    s->prod);
}

static void stream(ZenaSMMUTest *s, unsigned config)
{
    STE ste = {};

    STE_SET_CTXPTR(&ste, CDTABLE);
    STE_SET_VALID(&ste, 1);
    STE_SET_CONFIG(&ste, config);
    STE_SET_S2T0SZ(&ste, 25);
    STE_SET_S2SL0(&ste, 1);
    STE_SET_S2PS(&ste, 5);
    STE_SET_S2AA64(&ste, 1);
    ste.word[5] = FIELD_DP32(ste.word[5], STE_5, S2R, 1);
    STE_SET_S2TTB(&ste, PGTABLE);
    for (unsigned i = 0; i < ARRAY_SIZE(ste.word); i++) {
        qtest_writel(s->qts, STRTAB + s->dev->devfn * 64 + i * 4,
                      ste.word[i]);
    }
    command(s, SMMU_CMD_CFGI_STE | ((uint64_t)s->dev->devfn << 32));
    command(s, SMMU_CMD_TLBI_NSNH_ALL);
}

static uint32_t dma(ZenaSMMUTest *s, uint64_t addr)
{
    /* Non-secure transaction with an explicit Arm security space. */
    return qos_iommu_testdev_trigger_dma(s->dev, s->bar, addr, TARGET,
                                        4, 0xa);
}

static void test_translate_and_invalidate(void)
{
    ZenaSMMUTest s = {};
    uint64_t sam;

    setup(&s);
    /* Stage 2 level 1 block: IOVA 0..1GiB -> PA 0x80000000..0xbfffffff. */
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x800007fd));
    stream(&s, 6);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, ITD_DMA_WRITE_VAL);

    /* The configured CMN requester must mediate actual translated traffic. */
    sam = qtest_readq(s.qts, RN344_STATUS);

    qtest_writeq(s.qts, RN344_STATUS, sam & ~2ULL);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    qtest_writeq(s.qts, RN344_STATUS, sam);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);

    /* Removing write permission must take effect after TLBI. */
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x8000077d));
    command(&s, SMMU_CMD_TLBI_NSNH_ALL);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ) & 0xff, ==, 0x13);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ) >> 32, ==, s.dev->devfn);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 16), ==, IOVA);

    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x800007fd));
    command(&s, SMMU_CMD_TLBI_NSNH_ALL);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    cleanup(&s);
}

static void test_bypass_abort_reset(void)
{
    ZenaSMMUTest s = {};

    setup(&s);
    stream(&s, 4);
    g_assert_cmphex(dma(&s, TARGET), ==, 0);
    stream(&s, 0);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, TARGET), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    stream(&s, 4);
    g_assert_cmphex(dma(&s, TARGET), ==, 0);

    qtest_system_reset(s.qts);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_CR0ACK), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 0);
    cleanup(&s);
}

static void test_stage1_and_nested(gconstpointer opaque)
{
    bool nested = GPOINTER_TO_INT(opaque);
    ZenaSMMUTest s = {};
    CD cd = {};
    uint64_t ste_addr;

    setup(&s);
    CD_SET_VALID(&cd, 1);
    CD_SET_AARCH64(&cd, 1);
    CD_SET_A(&cd, 1);
    CD_SET_R(&cd, 1);
    CD_SET_IPS(&cd, 4);
    CD_SET_EPD(&cd, 1, 1);
    CD_SET_TSZ(&cd, 0, 25);
    CD_SET_TTB(&cd, 0, S1TABLE);
    for (unsigned i = 0; i < ARRAY_SIZE(cd.word); i++) {
        qtest_writel(s.qts, CDTABLE + i * 4, cd.word[i]);
    }
    qtest_writeq(s.qts, S1TABLE,
                  nested ? UINT64_C(0x40000701) : UINT64_C(0x80000701));
    /* Nested: IOVA -> IPA0x40006000 -> PA0x80006000, tables identity-mapped. */
    qtest_writeq(s.qts, PGTABLE + 8, UINT64_C(0x800007fd));
    qtest_writeq(s.qts, PGTABLE + 16, UINT64_C(0x800007fd));
    stream(&s, nested ? 7 : 5);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, ITD_DMA_WRITE_VAL);

    /* Invalid context must not modify the target, and recovery refetches it. */
    qtest_writel(s.qts, CDTABLE, cd.word[0] & ~(1U << 31));
    stream(&s, nested ? 7 : 5);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ) & 0xff, ==, 0xa);
    qtest_writel(s.qts, CDTABLE, cd.word[0]);
    stream(&s, nested ? 7 : 5);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);

    ste_addr = STRTAB + s.dev->devfn * 64;
    qtest_writel(s.qts, ste_addr, qtest_readl(s.qts, ste_addr) & ~1U);
    command(&s, SMMU_CMD_CFGI_STE | ((uint64_t)s.dev->devfn << 32));
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 32) & 0xff, ==, 4);
    stream(&s, nested ? 7 : 5);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);

    /* Both stage-1 and nested cached mappings obey explicit TLBI. */
    qtest_writeq(s.qts, S1TABLE,
                  nested ? UINT64_C(0x40000781) : UINT64_C(0x80000781));
    command(&s, SMMU_CMD_TLBI_NSNH_ALL);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 64) & 0xff, ==, 0x13);
    qtest_writeq(s.qts, S1TABLE,
                  nested ? UINT64_C(0x40000701) : UINT64_C(0x80000701));
    command(&s, SMMU_CMD_TLBI_NSNH_ALL);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    cleanup(&s);
}

static void test_eventq_overflow(void)
{
    ZenaSMMUTest s = {};
    uint64_t first;

    setup(&s);
    qtest_writel(s.qts, SMMU_BASE + A_CR0, 5);
    qtest_writeq(s.qts, SMMU_BASE + A_EVENTQ_BASE, EVENTQ);
    qtest_writel(s.qts, SMMU_BASE + A_CR0, 0xd);
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x8000077d));
    stream(&s, 6);
    qtest_writel(s.qts, TARGET, 0xa55a1234);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    first = qtest_readq(s.qts, EVENTQ);
    g_assert_cmphex(first & 0xff, ==, 0x13);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);

    /* Full queues lose new records, preserving the old record and index. */
    qtest_writel(s.qts, 0x20000c18, 8); /* INTID 97 is edge-triggered. */
    qtest_writel(s.qts, SMMU_BASE + A_IRQ_CTRL, 4);
    qtest_writel(s.qts, 0x2000028c, 2); /* Clear combined SPI 65 pending. */
    for (unsigned i = 0; i < 2; i++) {
        g_assert_cmphex(dma(&s, IOVA + 4), ==, ITD_DMA_ERR_TX_FAIL);
        g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD),
                        ==, 0x80000001);
        g_assert_cmphex(qtest_readq(s.qts, EVENTQ), ==, first);
        g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 16), ==, IOVA);
        g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_GERROR), ==, 0);
    }
    g_assert_cmphex(qtest_readl(s.qts, 0x2000020c) & 2, ==, 2);
    /* Space can be reused even before software acknowledges overflow. */
    qtest_writel(s.qts, SMMU_BASE + A_EVENTQ_CONS, 1);
    g_assert_cmphex(dma(&s, IOVA + 4), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD),
                    ==, 0x80000000);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 16), ==, IOVA + 4);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD),
                    ==, 0x80000000);

    /* Drain and acknowledge, then a new overflow toggles the flag back. */
    qtest_writel(s.qts, SMMU_BASE + A_EVENTQ_CONS, 0x80000000);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD),
                    ==, 0x80000001);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);
    g_assert_cmphex(qtest_readl(s.qts, TARGET), ==, 0xa55a1234);
    qtest_system_reset(s.qts);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_CONS), ==, 0);
    cleanup(&s);
}

static void test_eventq_abort_recovery(void)
{
    ZenaSMMUTest s = {};
    uint64_t sam;

    setup(&s);
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x8000077d));
    stream(&s, 6);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);
    /* The configuration is cached; a fabric denial aborts event delivery. */
    sam = qtest_readq(s.qts, RN344_STATUS);
    qtest_writeq(s.qts, RN344_STATUS, sam & ~2ULL);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_GERROR), ==, 4);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);

    /* Repairing the route must not restart delivery before GERRORN. */
    qtest_writeq(s.qts, RN344_STATUS, sam);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 1);
    qtest_writel(s.qts, SMMU_BASE + A_GERRORN, 4);
    g_assert_cmphex(dma(&s, IOVA), ==, ITD_DMA_ERR_TX_FAIL);
    g_assert_cmphex(qtest_readl(s.qts, SMMU_BASE + A_EVENTQ_PROD), ==, 2);
    g_assert_cmphex(qtest_readq(s.qts, EVENTQ + 32) & 0xff, ==, 0x13);
    cleanup(&s);
}

static void cmn_dma_check(ZenaSMMUTest *s, uint64_t addr, bool allowed)
{
    const uint64_t sentinel = UINT64_C(0x1122334455667788);

    qtest_writeq(s->qts, addr, sentinel);
    g_assert_cmphex(qos_iommu_testdev_trigger_dma(s->dev, s->bar,
                    addr - UINT64_C(0x80000000), addr, 8, 0xa), ==,
                    allowed ? 0 : ITD_DMA_ERR_TX_FAIL);
    if (!allowed) {
        g_assert_cmphex(qtest_readq(s->qts, addr), ==, sentinel);
    }
}

static void test_cmn_boundary(gconstpointer opaque)
{
    bool hashed = GPOINTER_TO_INT(opaque);
    ZenaSMMUTest s = {};
    const uint64_t rn = UINT64_C(0x10ae00000);
    unsigned region = hashed ? 0xe00 : 0xc00;
    unsigned end = hashed ? 0x3100 : 0xcc0;
    unsigned target = hashed ? 0xf00 : 0xd80;
    uint64_t descriptor = UINT64_C(0x80400000) | (hashed ? 1 : 5);
    uint64_t valid_target = hashed ? 76 : 4;

    setup(&s);
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x800007fd));
    stream(&s, 6);
    /* The lower-priority hash range covers all memory, including tables. */
    qtest_writeq(s.qts, rn + 0xe00 + (hashed ? 8 : 0), 1);
    qtest_writeq(s.qts, rn + 0x3100 + (hashed ? 8 : 0),
                  UINT64_C(0xffffffc00000));
    qtest_writeq(s.qts, rn + 0xea0, hashed ? 0x101 : 1);
    qtest_writeq(s.qts, rn + 0xf00, hashed ? 76 << 12 : 76);
    qtest_writeq(s.qts, rn + 0x1100, 2);
    qtest_writeq(s.qts, rn + region, descriptor);
    qtest_writeq(s.qts, rn + end, UINT64_C(0x80400000));

    for (unsigned bad = 0; bad < 2; bad++) {
        qtest_writeq(s.qts, rn + target,
                      (bad ? 0x7ff : valid_target) | (hashed ? 76 << 12 : 0));
        /* An 8-byte S2 block access is not split at the 4MiB SAM boundary. */
        cmn_dma_check(&s, UINT64_C(0x803ffff8), true);
        cmn_dma_check(&s, UINT64_C(0x803ffffc), false);
        cmn_dma_check(&s, UINT64_C(0x80400000), !bad);
        cmn_dma_check(&s, UINT64_C(0x807ffff8), !bad);
        cmn_dma_check(&s, UINT64_C(0x807ffffc), false);
        cmn_dma_check(&s, UINT64_C(0x80800000), true);
    }
    /* Invalid and reversed ranges do not shadow the valid fallback. */
    qtest_writeq(s.qts, rn + region, descriptor & ~1);
    cmn_dma_check(&s, UINT64_C(0x807ffffc), true);
    qtest_writeq(s.qts, rn + region, descriptor);
    qtest_writeq(s.qts, rn + end, UINT64_C(0x80000000));
    cmn_dma_check(&s, UINT64_C(0x803ffffc), true);
    cmn_dma_check(&s, UINT64_C(0x807ffffc), true);
    cleanup(&s);
}

static void test_cmn_requester_isolation(void)
{
    ZenaSMMUTest s = {};
    const uint64_t other = UINT64_C(0x1024a0000); /* RN72, not PCI's RN344 */
    uint64_t status;

    setup(&s);
    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x800007fd));
    stream(&s, 6);
    status = qtest_readq(s.qts, RN344_STATUS);
    /* Another RN's stall and unusable route cannot affect PCI DMA. */
    qtest_writeq(s.qts, other + 0x1100, 0);
    qtest_writeq(s.qts, other + 0xc00, UINT64_C(0x80000005));
    qtest_writeq(s.qts, other + 0xcc0, UINT64_C(0x80000000));
    qtest_writeq(s.qts, other + 0xd80, 0x7ff);
    cmn_dma_check(&s, TARGET, true);
    qtest_writeq(s.qts, RN344_STATUS, status & ~2);
    cmn_dma_check(&s, TARGET, false);
    g_assert_cmphex(qtest_readq(s.qts, other + 0x1100), ==, 0);
    g_assert_cmphex(qtest_readq(s.qts, other + 0xd80), ==, 0x7ff);
    qtest_writeq(s.qts, RN344_STATUS, status);
    cmn_dma_check(&s, TARGET, true);
    cleanup(&s);
}

static void test_cfg2_pmcg(void)
{
    static const uint64_t bases[] = {
        0x1c0030000, 0x1c0120000, 0x1c01a0000, 0x1c0220000,
        0x1c02a0000, 0x1c0320000,
    };
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom,"
                               "cfg2-v2-3=on -smp 10 -nodefaults");

    static const uint32_t ceid[] = {0x3e, 0x6, 0, 0, 0, 0};

    qtest_irq_intercept_in(q, "/machine/ap/gic");
    for (unsigned i = 0; i < ARRAY_SIZE(bases); i++) {
        uint64_t cfg = bases[i], ctr = cfg + 0x10000;

        g_assert_cmphex(qtest_readl(q, cfg + 0xe00), ==, 0x901f1f);
        g_assert_cmphex(qtest_readq(q, cfg + 0xe20), ==, ceid[i]);
        qtest_writeq(q, cfg + 0xc00, UINT64_MAX);
        g_assert_cmphex(qtest_readq(q, cfg + 0xc20), ==, UINT32_MAX);
        qtest_writeq(q, cfg + 0xc20, UINT64_MAX);
        g_assert_cmphex(qtest_readq(q, cfg + 0xc00), ==, 0);
        qtest_writel(q, ctr + 31 * 4, 0x12340000 + i);
        g_assert_cmphex(qtest_readl(q, ctr + 31 * 4), ==, 0x12340000 + i);
        qtest_writeq(q, cfg + 0xc40, 1);
        qtest_writel(q, cfg + 0xe50, 1);
        qtest_writeq(q, ctr + 0xcc0, 1);
        g_assert_true(qtest_get_irq(q, 64));
    }
    for (unsigned i = 0; i < ARRAY_SIZE(bases); i++) {
        qtest_writeq(q, bases[i] + 0x10c80, 1);
        g_assert_cmpint(qtest_get_irq(q, 64), ==, i + 1 < ARRAY_SIZE(bases));
    }
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, bases[0] + 0x10000 + 31 * 4), ==, 0);
    qtest_quit(q);
}

static void test_cfg2_pmcg_dma(void)
{
    ZenaSMMUTest s = {};
    uint64_t cfg = 0x1c0030000, ctr = cfg + 0x10000;
    uint64_t rn = RN344_STATUS - 0x1100;
    uint64_t tbu = 0x1c0120000;

    setup_machine(&s, "zena-css-full,boot-mode=rse-rom,cfg2-v2-3=on -smp 10");
    /* ROM-mode RN SAM reset stalls DMA until firmware programs a route. */
    qtest_writeq(s.qts, rn + 0xe00, 1);
    qtest_writeq(s.qts, rn + 0x3100, UINT64_C(0xffffffc00000));
    qtest_writeq(s.qts, rn + 0xea0, 1);
    qtest_writeq(s.qts, rn + 0xf00, 76);
    qtest_writeq(s.qts, RN344_STATUS, 2);

    qtest_writeq(s.qts, PGTABLE, UINT64_C(0x800007fd));
    stream(&s, 6);
    for (unsigned i = 0; i < 5; i++) {
        qtest_writel(s.qts, cfg + 0x400 + i * 4, i + 1);
    }
    qtest_writel(s.qts, cfg + 0xa00, s.dev->devfn + 1);
    qtest_writel(s.qts, cfg + 0xc00, 0x1f);
    qtest_writel(s.qts, cfg + 0xe04, 1);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, ctr), ==, 0);

    stream(&s, 6);
    qtest_writel(s.qts, tbu + 0xa00, s.dev->devfn);
    qtest_writel(s.qts, tbu + 0x400, 1);
    qtest_writel(s.qts, tbu + 0x404, 2);
    qtest_writel(s.qts, tbu + 0xc00, 3);
    qtest_writel(s.qts, tbu + 0xe04, 1);
    qtest_writel(s.qts, cfg + 0xa00, s.dev->devfn);
    qtest_writel(s.qts, ctr, UINT32_MAX);
    qtest_writel(s.qts, cfg + 0xc40, 1);
    qtest_writel(s.qts, cfg + 0xe50, 1);
    qtest_irq_intercept_in(s.qts, "/machine/ap/gic");
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, ctr), ==, 0); /* DMA write wraps */
    for (unsigned i = 1; i < 5; i++) {
        g_assert_cmphex(qtest_readl(s.qts, ctr + i * 4), ==, 1);
    }
    g_assert_true(qtest_get_irq(s.qts, 64));
    qtest_writel(s.qts, ctr + 0xc80, 1);
    g_assert_false(qtest_get_irq(s.qts, 64));

    /* A cache hit adds transactions but no fetch or miss. */
    qtest_writel(s.qts, cfg + 0x400, (1U << 29) | 1);
    qtest_writel(s.qts, cfg + 0xa00, UINT32_MAX);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, ctr), ==, 1);
    for (unsigned i = 1; i < 5; i++) {
        g_assert_cmphex(qtest_readl(s.qts, ctr + i * 4), ==, 1);
    }
    g_assert_cmphex(qtest_readl(s.qts, tbu + 0x10000), ==, 2);
    g_assert_cmphex(qtest_readl(s.qts, tbu + 0x10004), ==, 1);
    qtest_writel(s.qts, cfg + 0xe04, 0);
    g_assert_cmphex(dma(&s, IOVA), ==, 0);
    g_assert_cmphex(qtest_readl(s.qts, ctr), ==, 1);
    g_assert_cmphex(qtest_readl(s.qts, tbu + 0x10000), ==, 3);
    cleanup(&s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena/smmu/cfg2-pmcg", test_cfg2_pmcg);
    qtest_add_func("/zena/smmu/cfg2-pmcg-dma", test_cfg2_pmcg_dma);
    qtest_add_data_func("/zena/smmu/cmn-boundary/non-hash",
                        GINT_TO_POINTER(0), test_cmn_boundary);
    qtest_add_data_func("/zena/smmu/cmn-boundary/hash",
                        GINT_TO_POINTER(1), test_cmn_boundary);
    qtest_add_func("/zena/smmu/cmn-requester-isolation",
                   test_cmn_requester_isolation);
    qtest_add_func("/zena/smmu/pci-translate-invalidate",
                   test_translate_and_invalidate);
    qtest_add_func("/zena/smmu/pci-bypass-abort-reset",
                   test_bypass_abort_reset);
    qtest_add_func("/zena/smmu/eventq-overflow", test_eventq_overflow);
    qtest_add_func("/zena/smmu/eventq-abort-recovery",
                   test_eventq_abort_recovery);
    qtest_add_data_func("/zena/smmu/pci-stage1-errors",
                        GINT_TO_POINTER(0), test_stage1_and_nested);
    qtest_add_data_func("/zena/smmu/pci-nested-errors",
                        GINT_TO_POINTER(1), test_stage1_and_nested);
    return g_test_run();
}
