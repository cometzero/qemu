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

static void setup(ZenaSMMUTest *s)
{
    s->qts = qtest_init("-M zena-css -nodefaults "
                        "-device iommu-testdev,addr=1");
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/zena/smmu/pci-translate-invalidate",
                   test_translate_and_invalidate);
    qtest_add_func("/zena/smmu/pci-bypass-abort-reset",
                   test_bypass_abort_reset);
    return g_test_run();
}
