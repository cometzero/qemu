/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define DMA 0x50002000
#define CH(n) (DMA + 0x1000 + (n) * 0x100)
#define SRC 0x31000000
#define DST 0x31001000

static QTestState *start(void)
{
    QTestState *qts = qtest_init("-M zena-css-rse -display none -serial null");

    qtest_irq_intercept_out_named(qts, "/machine/dma350", "sysbus-irq");
    return qts;
}

static void configure(QTestState *qts, unsigned ch, uint32_t src, uint32_t dst,
                       unsigned count, unsigned width)
{
    qtest_writel(qts, CH(ch), 2);
    qtest_writel(qts, CH(ch) + 8, 3);
    qtest_writel(qts, CH(ch) + 12, 0x00200200 | width);
    qtest_writel(qts, CH(ch) + 16, src);
    qtest_writel(qts, CH(ch) + 24, dst);
    qtest_writel(qts, CH(ch) + 32, count | (count << 16));
    qtest_writel(qts, CH(ch) + 40, 0);
    qtest_writel(qts, CH(ch) + 44, 0);
    qtest_writel(qts, CH(ch) + 48, 0x00010001);
}

static void test_copy_irq(void)
{
    QTestState *qts = start();
    uint8_t src[1024], dst[1024];

    for (unsigned i = 0; i < sizeof(src); i++) {
        src[i] = i ^ (i >> 8);
    }
    g_assert_cmphex(qtest_readl(qts, 0x5802000c), ==, 0x1000);
    g_assert_cmphex(qtest_readl(qts, DMA + 0xfc8), ==, 0x3a00043b);
    g_assert_cmphex(qtest_readl(qts, DMA + 0xfb0), ==, 0x37c30);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0xfc), ==, 0x28073f);
    qtest_writel(qts, DMA + 0x10c, 1);
    for (unsigned width = 0; width < 4; width++) {
        unsigned ch = width;
        unsigned count = sizeof(src) >> width;

        qtest_memwrite(qts, SRC, src, sizeof(src));
        qtest_memset(qts, DST, 0, sizeof(dst));
        configure(qts, ch, SRC, DST, count, width);
        qtest_writel(qts, CH(ch), 1);
        g_assert_cmphex(qtest_readl(qts, CH(ch)), ==, 1);
        /* Configuration is read-only while enabled. */
        qtest_writel(qts, CH(ch) + 24, DST + 2048);
        g_assert_cmphex(qtest_readl(qts, CH(ch) + 24), ==, DST);
        qtest_clock_step(qts, 10);
        qtest_memread(qts, DST, dst, sizeof(dst));
        g_assert_cmpmem(src, sizeof(src), dst, sizeof(dst));
        g_assert_cmphex(qtest_readl(qts, CH(ch)), ==, 0);
        g_assert_cmphex(qtest_readl(qts, CH(ch) + 4), ==, 0x10001);
        g_assert_cmphex(qtest_readl(qts, CH(ch) + 32), ==, 0);
        g_assert_true(qtest_get_irq(qts, 0));
        /* Interrupt enable gates assertion, not an already pending event. */
        qtest_writel(qts, CH(ch) + 8, 0);
        g_assert_true(qtest_get_irq(qts, 0));
        qtest_writel(qts, CH(ch) + 4, 0x10000);
        g_assert_false(qtest_get_irq(qts, 0));
    }
    qtest_quit(qts);
}

static void test_error(void)
{
    QTestState *qts = start();

    qtest_writel(qts, DMA + 0x10c, 1);
    qtest_writel(qts, DST, 0xaabbccdd);
    configure(qts, 0, 0x60000000, DST, 1, 2);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x20002);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x10001);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0xaabbccdd);
    g_assert_true(qtest_get_irq(qts, 0));
    qtest_writel(qts, CH(0) + 4, 0x20000);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0);
    g_assert_false(qtest_get_irq(qts, 0));

    configure(qts, 0, SRC, 0x60000000, 1, 2);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x20001);
    configure(qts, 0, SRC, DST, 1, 2);
    qtest_writel(qts, CH(0) + 12, 0x00400202); /* Reserved DONETYPE. */
    qtest_writel(qts, CH(0), 1);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x2000002);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0xaabbccdd);

    /* A nonsecure channel cannot clear NONSECATTR to read secure SRAM. */
    qtest_writel(qts, DMA, 1);
    configure(qts, 0, SRC, DST, 1, 2);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 40) & 0x400, ==, 0x400);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    /* MPC defaults to RAZ/WI: access is denied without a bus error. */
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0xaabbccdd);
    /* qtest attributes are nonsecure to the MPC; use a secure DMA master. */
    qtest_writel(qts, SRC + 4, 0x10); /* MPC SEC_RESP: bus error. */
    qtest_writel(qts, DMA + 0x114, 1);
    qtest_writel(qts, DMA + 0x118, 1 << 17);
    configure(qts, 1, SRC + 4, 0x50083000, 1, 2);
    qtest_writel(qts, CH(1) + 44, 1 << 11);
    qtest_writel(qts, CH(1), 1);
    qtest_clock_step(qts, 10);
    configure(qts, 0, SRC, DST, 1, 2);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x10001);
    qtest_quit(qts);
}

static void test_pause_stop_reset(void)
{
    QTestState *qts = start();

    configure(qts, 0, SRC, DST, 1024, 0);
    qtest_writel(qts, CH(0), 1);
    qtest_writel(qts, CH(0), 16);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x300000);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 32), ==, 0x4000400);
    qtest_writel(qts, CH(0), 32);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 32), ==, 0x3000300);
    qtest_writel(qts, CH(0), 8);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x80000);
    qtest_writel(qts, DMA, 15);
    qtest_writel(qts, DMA + 0x40, 0x80000000);
    qtest_writel(qts, DMA, 0);
    g_assert_cmphex(qtest_readl(qts, DMA), ==, 15);
    configure(qts, 0, SRC, DST, 1, 0);
    qtest_writel(qts, CH(0), 1);
    qtest_system_reset(qts);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, DMA), ==, 0);
    g_assert_cmphex(qtest_readl(qts, DMA + 0x40), ==, 0);
    g_assert_cmphex(qtest_readl(qts, CH(0)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 12), ==, 0x00200200);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_quit(qts);
}

static void test_increment(void)
{
    QTestState *qts = start();

    qtest_writel(qts, SRC, 0x12345678);
    configure(qts, 0, SRC, DST + 12, 4, 2);
    /* Fixed source, negative destination increment in transfer units. */
    qtest_writel(qts, CH(0) + 48, 0xffff0000);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, DST + i * 4), ==, 0x12345678);
    }
    g_assert_cmphex(qtest_readl(qts, CH(0) + 16), ==, SRC);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 24), ==, DST - 4);
    qtest_quit(qts);
}

static void test_empty_and_alignment(void)
{
    QTestState *qts = start();

    configure(qts, 0, 0x60000000, 0x60000000, 0, 0);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10001);
    configure(qts, 0, 0x60000000, 0x60000000, 1, 0);
    qtest_writel(qts, CH(0) + 12, 0x00200000); /* XTYPE disabled. */
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10001);
    /* Empty producers stay empty in wrap and 2D continue modes. */
    for (unsigned ytype = 0; ytype < 3; ytype++) {
        configure(qts, 0, 0x60000000, 0x60000000, 0, 0);
        qtest_writel(qts, CH(0) + 12, 0x00200400 | (ytype << 12));
        qtest_writel(qts, CH(0) + 32, 4 << 16);
        qtest_writel(qts, CH(0) + 0x3c, 0x10001);
        qtest_writel(qts, CH(0), 1);
        qtest_clock_step(qts, 1);
        g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10001);
    }
    qtest_writel(qts, SRC, 0x12345678);
    configure(qts, 0, SRC + 1, DST + 3, 1, 2);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0x12345678);
    qtest_quit(qts);
}

static void test_link_fill_2d(void)
{
    QTestState *qts = start();
    const uint32_t desc = SRC + 0x3000;
    uint32_t header = 1 | (1 << 3) | (1 << 6) | (1 << 8) |
                      (1 << 11) | (1 << 12) | (1 << 14) | (1 << 30);
    uint32_t words[] = {
        header, 0x00200602, DST, 4 << 16, 0, 1 << 16, 0x11223344, 0,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
        qtest_writel(qts, desc + i * 4, words[i]);
    }
    /* Empty command, then fetch descriptor. */
    qtest_writel(qts, CH(0) + 12, 0);
    qtest_writel(qts, CH(0) + 0x78, desc | 1);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10000);
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, DST + i * 4), ==, 0x11223344);
    }

    qtest_writel(qts, SRC, 0x04030201);
    qtest_writel(qts, SRC + 8, 0x08070605);
    configure(qts, 0, SRC, DST, 4, 0);
    qtest_writel(qts, CH(0) + 12, 0x00201200);
    qtest_writel(qts, CH(0) + 0x20, 0x00080004);
    qtest_writel(qts, CH(0) + 0x34, 8);
    qtest_writel(qts, CH(0) + 0x3c, 0x00010002);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0x04030201);
    g_assert_cmphex(qtest_readl(qts, DST + 4), ==, 0x08070605);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10001);

    configure(qts, 0, SRC, DST, 1, 0);
    qtest_writel(qts, CH(0) + 12, 0);
    qtest_writel(qts, desc, 0);
    qtest_writel(qts, CH(0) + 0x78, desc | 1);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x01000002);
    qtest_quit(qts);
}

static void test_wrap_restart_trigger(void)
{
    QTestState *qts = start();

    qtest_writel(qts, SRC, 0x44332211);
    configure(qts, 0, SRC, DST, 4, 0);
    qtest_writel(qts, CH(0) + 12, 0x00200400);
    qtest_writel(qts, CH(0) + 0x20, 0x00080004);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0x44332211);
    g_assert_cmphex(qtest_readl(qts, DST + 4), ==, 0x44332211);

    configure(qts, 0, SRC, DST, 1, 2);
    qtest_memset(qts, DST, 0, 16);
    qtest_writel(qts, CH(0) + 12, 0x002c0202); /* Reload sizes + source. */
    qtest_writel(qts, CH(0) + 0x74, 3);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, DST + i * 4), ==, 0x44332211);
    }

    configure(qts, 0, SRC, DST, 1, 2);
    qtest_writel(qts, DST, 0);
    qtest_writel(qts, CH(0) + 8, 0x703);
    qtest_writel(qts, CH(0) + 12, 0x0e200202);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x03000300);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0);
    qtest_writel(qts, CH(0), (1 << 16) | (1 << 20));
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0x44332211);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x04000400);
    qtest_writel(qts, CH(0), 1 << 24);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x00010001);
    qtest_quit(qts);
}

static void test_peripheral(void)
{
    QTestState *qts = start();

    qtest_writel(qts, 0x58101030, 0x381); /* PL011 internal loopback. */
    qtest_writel(qts, 0x5810102c, 0x70);
    qtest_writel(qts, SRC, 0x44332211);
    configure(qts, 0, SRC, 0x58101000, 4, 0);
    qtest_writel(qts, CH(0) + 0x30, 1);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 4), ==, 0x10001);
    configure(qts, 0, 0x58101000, DST, 4, 0);
    qtest_writel(qts, CH(0) + 0x30, 1 << 16);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0x44332211);
    /* Self-directed MMIO cannot enter the DMA recursively. */
    configure(qts, 0, SRC, CH(0), 1, 2);
    qtest_writel(qts, CH(0), 1);
    qtest_clock_step(qts, 10);
    g_assert_cmphex(qtest_readl(qts, CH(0) + 0x90), ==, 0x20001);
    qtest_quit(qts);
}

static void test_template_global(void)
{
    QTestState *q = start();
    uint8_t input[16], output[16];

    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i;
    }
    qtest_memwrite(q, SRC, input, sizeof(input));
    configure(q, 0, SRC, DST, 8, 0);
    qtest_writel(q, CH(0) + 0x40, 3 << 8); /* Four address positions. */
    qtest_writel(q, CH(0) + 0x44, 5); /* Copy positions zero and two. */
    qtest_writel(q, CH(0), 1);
    qtest_writel(q, DMA + 0x10c, 0x20e); /* Pause all; unit IRQ enables. */
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DMA + 0x108), ==, 0x80008);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, CH(0) + 0x88, 5);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x8c), ==, 8);
    qtest_writel(q, CH(0), 32); /* SW RESUME cannot revoke global pause. */
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(0) + 4) & 0x100000, ==, 0x100000);
    qtest_writel(q, DMA + 0x108, 0x80000);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DMA + 0x108), ==, 0x20002);
    qtest_memread(q, DST, output, 8);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmpuint(output[i], ==, 2 * i);
    }
    qtest_writel(q, DMA + 0x108, 0x20000);
    g_assert_false(qtest_get_irq(q, 0));

    qtest_writel(q, DMA + 0x10c, 0x104);
    configure(q, 0, SRC, DST, 8, 0);
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    g_assert_cmphex(qtest_readl(q, CH(0) + 4) & 0x80000, ==, 0x80000);
    g_assert_cmphex(qtest_readl(q, DMA + 0x108) & 0x40004, ==, 0x40004);
    qtest_writel(q, DMA + 0x108, 0x40000);
    g_assert_cmphex(qtest_readl(q, DMA + 0x10c), ==, 4);
    qtest_quit(q);
}

static void test_hardware_trigger_gpo(void)
{
    QTestState *q = start();

    qtest_writel(q, SRC, 0x35003500);
    configure(q, 0, SRC, DST, 1, 2);
    qtest_writel(q, CH(0) + 12, 0x12200202);
    qtest_writel(q, CH(0) + 0x4c, 0x205);
    qtest_writel(q, CH(0) + 0x58, 0x1f);
    qtest_writel(q, CH(0) + 0x60, 0x15);
    qtest_writel(q, CH(0), 1);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(0) + 4) & 0x1000000, ==, 0x1000000);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x58112050), ==, 0x15);
    qtest_set_irq_in(q, "/machine/dma350", "trigger", 4, 1);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0);
    qtest_set_irq_in(q, "/machine/dma350", "trigger", 5, 1);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0x35003500);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x58112050), ==, 0x15);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, 0x58112050), ==, 0);
    configure(q, 0, SRC, DST, 1, 2);
    qtest_writel(q, CH(0) + 12, 0x02200202);
    qtest_writel(q, CH(0) + 0x4c, 0x225); /* Invalid 37 must not alias input5. */
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    qtest_quit(q);
}

static void flow_configure(QTestState *q, unsigned ch, unsigned side,
                           unsigned input, unsigned count)
{
    configure(q, ch, SRC, DST, count, 2);
    qtest_writel(q, CH(ch) + 12, 0x00200202 | (1U << (25 + side)));
    qtest_writel(q, CH(ch) + (side ? 0x50 : 0x4c), 0x00010a00 | input);
}

static void flow_request(QTestState *q, unsigned input, bool block, int level)
{
    qtest_set_irq_in(q, "/machine/dma350", "trigger-type", input * 2 + 1,
                     block);
    qtest_set_irq_in(q, "/machine/dma350", "trigger", input, level);
    qtest_clock_step(q, 10);
}

static void test_flow_control(void)
{
    for (unsigned side = 0; side < 2; side++) {
        QTestState *q = qtest_init("-M zena-css-rse -display none -serial null");

        qtest_irq_intercept_out_named(q, "/machine/dma350", "trigger-ack");
        qtest_memset(q, SRC, 0xa5, 20);
        flow_configure(q, 0, side, 5, 5);
        qtest_writel(q, CH(0), 1);
        qtest_clock_step(q, 10);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0);
        g_assert_false(qtest_get_irq(q, 5));
        flow_request(q, 5, true, 1);
        g_assert_true(qtest_get_irq(q, 5));
        g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0x30003);
        g_assert_cmphex(qtest_readl(q, DST + 4), ==, 0xa5a5a5a5);
        g_assert_cmphex(qtest_readl(q, DST + 8), ==, 0);
        /* A held request cannot consume a second block. */
        qtest_clock_step(q, 100);
        g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0x30003);
        flow_request(q, 5, true, 0);
        g_assert_false(qtest_get_irq(q, 5));
        flow_request(q, 5, false, 1);
        g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0x20002);
        flow_request(q, 5, false, 0);
        flow_request(q, 5, true, 1);
        g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0);
        /* Completion waits for the final four-phase handshake to return idle. */
        g_assert_cmphex(qtest_readl(q, CH(0)), ==, 1);
        flow_request(q, 5, true, 0);
        g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
        g_assert_cmphex(qtest_readl(q, DST + 16), ==, 0xa5a5a5a5);
        qtest_quit(q);
    }
}

static void test_flow_pause_stop_reset(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -display none -serial null");

    qtest_irq_intercept_out_named(q, "/machine/dma350", "trigger-ack");
    flow_configure(q, 0, 1, 5, 5);
    qtest_writel(q, CH(0), 1);
    qtest_writel(q, CH(0), 16);
    flow_request(q, 5, true, 1);
    g_assert_false(qtest_get_irq(q, 5));
    g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0x50005);
    qtest_writel(q, CH(0), 32);
    qtest_clock_step(q, 10);
    g_assert_true(qtest_get_irq(q, 5));
    qtest_writel(q, CH(0), 8);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    /* Stopping releases the channel but preserves the outstanding ACK. */
    g_assert_true(qtest_get_irq(q, 5));
    flow_configure(q, 1, 0, 5, 1);
    qtest_writel(q, CH(1), 1);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(1) + 0x90), ==, 0x2000002);
    flow_request(q, 5, true, 0);
    flow_configure(q, 1, 0, 5, 1);
    qtest_writel(q, CH(1), 1);
    flow_request(q, 5, true, 1);
    g_assert_cmphex(qtest_readl(q, CH(1) + 32), ==, 0);
    g_assert_true(qtest_get_irq(q, 5));
    qtest_system_reset(q);
    g_assert_false(qtest_get_irq(q, 5));
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(1)), ==, 0);
    qtest_quit(q);
}

static void test_flow_both_sides(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -display none -serial null");

    qtest_irq_intercept_out_named(q, "/machine/dma350", "trigger-ack");
    qtest_memset(q, SRC, 0x35, 12);
    flow_configure(q, 0, 0, 4, 3);
    qtest_writel(q, CH(0) + 12, 0x06200202);
    qtest_writel(q, CH(0) + 0x50, 0x10a05);
    qtest_writel(q, CH(0), 1);
    flow_request(q, 4, true, 1);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0);
    g_assert_false(qtest_get_irq(q, 4));
    /* Ownership lasts for the whole command, including request-idle gaps. */
    flow_configure(q, 1, 0, 4, 1);
    qtest_writel(q, CH(1), 1);
    g_assert_cmphex(qtest_readl(q, CH(1) + 0x90), ==, 0x2000002);
    flow_request(q, 5, false, 1);
    g_assert_true(qtest_get_irq(q, 5));
    g_assert_false(qtest_get_irq(q, 4));
    g_assert_cmphex(qtest_readl(q, DST), ==, 0x35353535);
    g_assert_cmphex(qtest_readl(q, DST + 4), ==, 0);
    flow_request(q, 5, false, 0);
    flow_request(q, 5, true, 1);
    g_assert_true(qtest_get_irq(q, 4));
    g_assert_false(qtest_get_irq(q, 5));
    g_assert_cmphex(qtest_readl(q, DST + 8), ==, 0);
    flow_request(q, 4, true, 0);
    flow_configure(q, 1, 0, 4, 1);
    qtest_writel(q, CH(1), 1);
    g_assert_cmphex(qtest_readl(q, CH(1) + 0x90), ==, 0x2000002);
    flow_request(q, 4, true, 1);
    g_assert_true(qtest_get_irq(q, 4));
    g_assert_true(qtest_get_irq(q, 5));
    flow_request(q, 4, true, 0);
    flow_request(q, 5, true, 0);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    g_assert_cmphex(qtest_readl(q, DST + 8), ==, 0x35353535);
    /* Same-port and peripheral-controlled modes fail before touching RAM. */
    flow_configure(q, 0, 0, 4, 3);
    qtest_writel(q, CH(0) + 12, 0x06200202);
    qtest_writel(q, CH(0) + 0x50, 0xa04);
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    for (unsigned side = 0; side < 2; side++) {
        flow_configure(q, 0, side, 4, 3);
        qtest_writel(q, CH(0) + 12, 0x06200202);
        qtest_writel(q, CH(0) + (side ? 0x4c : 0x50), 0x204);
        qtest_writel(q, CH(0), 1);
        g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    }
    flow_configure(q, 0, 0, 4, 3);
    qtest_writel(q, CH(0) + 0x4c, 0xe04);
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    g_assert_cmphex(qtest_readl(q, DST + 8), ==, 0x35353535);
    qtest_quit(q);
}

static void test_flow_software(void)
{
    QTestState *q = start();

    qtest_memset(q, SRC, 0x55, 12);
    flow_configure(q, 0, 0, 5, 3);
    qtest_writel(q, CH(0), 1);
    qtest_clock_step(q, 10);
    qtest_writel(q, CH(0), 1U << 16); /* Software SINGLE. */
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(0) + 32), ==, 0x20002);
    g_assert_cmphex(qtest_readl(q, DST + 4), ==, 0);
    qtest_writel(q, CH(0), (1U << 16) | (2U << 17)); /* BLOCK. */
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    g_assert_cmphex(qtest_readl(q, DST + 8), ==, 0x55555555);
    flow_configure(q, 0, 0, 5, 1);
    qtest_writel(q, CH(0) + 0x4c, 0xa45); /* 69 must not alias port5. */
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    qtest_quit(q);
}

static void test_flow_security_and_last(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -display none -serial null");

    qtest_irq_intercept_out_named(q, "/machine/dma350", "trigger-ack-type");
    /* Input mapping is bounded, busy-protected and security-lock protected. */
    qtest_writel(q, DMA + 8, 0xffffffff);
    g_assert_cmphex(qtest_readl(q, DMA + 8), ==, 0x3f);
    qtest_writel(q, DMA + 8, 1U << 5);
    flow_configure(q, 0, 0, 5, 1);
    qtest_writel(q, CH(0), 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x2000002);
    qtest_writel(q, DMA, 1); /* Assign channel0 and its trigger to NS. */
    flow_configure(q, 0, 0, 5, 1);
    qtest_writel(q, CH(0), 1);
    qtest_writel(q, DMA + 8, 0);
    g_assert_cmphex(qtest_readl(q, DMA + 8), ==, 0x20);
    flow_request(q, 5, true, 1);
    g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0);
    g_assert_true(qtest_get_irq(q, 11)); /* Short final block: LAST OKAY. */
    flow_request(q, 5, true, 0);
    g_assert_false(qtest_get_irq(q, 11));
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    qtest_writel(q, DMA + 8, 0);
    g_assert_cmphex(qtest_readl(q, DMA + 8), ==, 0);
    qtest_writel(q, DMA + 0x40, 0x80000000);
    qtest_writel(q, DMA + 8, 0x20);
    g_assert_cmphex(qtest_readl(q, DMA + 8), ==, 0);
    qtest_quit(q);
}

static void test_autoboot(void)
{
    g_autofree char *path = NULL;
    g_autoptr(GError) error = NULL;
    int fd = g_file_open_tmp("zena-dma-boot-XXXXXX", &path, &error);
    /* Selected CTRL, SRC/DST, XSIZE, transaction attrs, increment and LINK. */
    uint32_t descriptor[] = {
        0x40001d58, 0x00200202, SRC, DST, 0x00010001, 0, 0, 0x00010001, 0,
    };

    g_assert_no_error(error);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    for (unsigned bad = 0; bad < 3; bad++) {
        uint32_t encoded[ARRAY_SIZE(descriptor)];
        QTestState *q;

        /* CPUWAIT is privileged: an unprivileged DMA must fault and hold. */
        descriptor[3] = bad ? 0x58021120 : DST;
        for (unsigned i = 0; i < ARRAY_SIZE(encoded); i++) {
            encoded[i] = cpu_to_le32(descriptor[i]);
        }
        g_assert_true(g_file_set_contents(path, (char *)encoded,
                                         sizeof(encoded), &error));
        g_assert_no_error(error);
        q = qtest_initf("-M zena-css-rse -nodefaults "
                       "-global zena-rse-bootctrl.dma-boot=on "
                       "-device loader,file=%s,addr=0x1101f000,force-raw=on %s",
                       path, bad == 2 ?
                       "-global zena-rse-bootctrl.fvp-secure-unprivileged=on" : "");
        qtest_writel(q, SRC, bad == 2 ? 0xe : 0x3500beef);
        g_assert_cmphex(qtest_readl(q, 0x58021120) & 1, ==, 1);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0);
        qtest_clock_step(q, 10);
        qtest_clock_step(q, 10);
        g_assert_cmphex(qtest_readl(q, CH(0) + 4), ==,
                        bad == 1 ? 0x20000 : 0x10000);
        g_assert_cmphex(qtest_readl(q, DST), ==, bad ? 0 : 0x3500beef);
        g_assert_cmphex(qtest_readl(q, 0x58021120) & 1, ==, bad == 2 ? 0 : 1);
        if (bad == 1) {
            g_assert_cmphex(qtest_readl(q, CH(0) + 0x90), ==, 0x20001);
        } else if (bad == 2) {
            /* Compatibility never grants a Non-secure DMA SYSCTRL access. */
            qtest_writel(q, 0x5802110c, 0x12345678);
            qtest_writel(q, DMA, 2);
            qtest_writel(q, CH(1) + 12, 0x00200602);
            qtest_writel(q, CH(1) + 24, 0x5802110c);
            qtest_writel(q, CH(1) + 32, 0x10000);
            qtest_writel(q, CH(1) + 0x38, 0xcafe);
            qtest_writel(q, CH(1), 1);
            qtest_clock_step(q, 10);
            g_assert_cmphex(qtest_readl(q, CH(1) + 0x90), ==, 0x20001);
            g_assert_cmphex(qtest_readl(q, 0x5802110c), ==, 0x12345678);
        }
        qtest_quit(q);
    }
    unlink(path);
}

static void test_integrity_trigger(void)
{
    QTestState *q = start();
    const uint64_t ic = 0x5015c000;

    qtest_writeq(q, SRC, UINT64_MAX);
    qtest_writel(q, SRC + 16, 1); /* Wrong zero count. */
    configure(q, 0, SRC, DST, 1, 2);
    qtest_writel(q, CH(0) + 12, 0x02200202);
    qtest_writel(q, CH(0) + 0x4c, 0x205);
    qtest_writel(q, CH(0), 1);
    qtest_writel(q, ic + 0x18, SRC);
    qtest_writel(q, ic + 0x1c, 1);
    qtest_writel(q, ic + 0x20, SRC + 16);
    qtest_writel(q, 0x58110004, 2); /* ILCU selects Integrity Checker. */
    qtest_writel(q, ic + 4, 0x81);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, ic + 8), ==, 3);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0);
    g_assert_cmphex(qtest_readl(q, CH(0) + 4) & 0x1000000, ==, 0x1000000);
    qtest_writel(q, ic + 0x14, 7);
    qtest_writel(q, SRC + 16, 0);
    qtest_writel(q, 0x58110004, 0); /* Successful check, wrong mux source. */
    qtest_writel(q, ic + 4, 0x81);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, ic + 8), ==, 1);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0);
    qtest_writel(q, 0x58110004, 2);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DST), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
    qtest_quit(q);
}

static void test_boot_triggers(void)
{
    for (unsigned trigger = 0; trigger <= 4; trigger += 4) {
        QTestState *q = start();

        qtest_writel(q, SRC, 0xcafe3500);
        configure(q, 0, SRC, DST, 1, 2);
        qtest_writel(q, CH(0) + 12, 0x02200202);
        qtest_writel(q, CH(0) + 0x4c, 0x200 | trigger);
        qtest_writel(q, CH(0), 1);
        qtest_clock_step(q, 10);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0);
        if (trigger == 0) {
            /* Virgin CM diagnostic trigger waits for actual seed VALID. */
            qtest_writel(q, 0x58110068, 1);
        } else {
            /* SAM zero-count validation must reject a wrong integrity value. */
            for (unsigned a = 0x14; a < 0x70; a += 4) {
                qtest_writel(q, 0x5009f000 + a, 0);
            }
            qtest_writel(q, 0x5009f070, 735);
            qtest_clock_step(q, 10);
            g_assert_cmphex(qtest_readl(q, DST), ==, 0);
            qtest_writel(q, 0x5009f070, 736);
        }
        qtest_clock_step(q, 10);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0xcafe3500);
        g_assert_cmphex(qtest_readl(q, CH(0)), ==, 0);
        qtest_quit(q);
    }
}

static void test_cross_channel_programming(void)
{
    QTestState *q = start();

    /* A ROM ICS channel can arm another channel, without recursive DMA. */
    qtest_writel(q, SRC, 1);
    qtest_writel(q, SRC + 4, 0x3500cafe);
    configure(q, 1, SRC + 4, DST, 1, 2);
    configure(q, 0, SRC, CH(1), 1, 2);
    qtest_writel(q, CH(0), 1);
    qtest_clock_step(q, 10);
    qtest_clock_step(q, 10);
    g_assert_cmphex(qtest_readl(q, DST), ==, 0x3500cafe);
    g_assert_cmphex(qtest_readl(q, CH(0) + 4), ==, 0x10001);
    g_assert_cmphex(qtest_readl(q, CH(1) + 4), ==, 0x10001);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/arm-dma350/flow-software", test_flow_software);
    qtest_add_func("/arm-dma350/flow-both-sides", test_flow_both_sides);
    qtest_add_func("/arm-dma350/flow-control", test_flow_control);
    qtest_add_func("/arm-dma350/flow-pause-stop-reset", test_flow_pause_stop_reset);
    qtest_add_func("/arm-dma350/flow-security-last", test_flow_security_and_last);
    qtest_add_func("/arm-dma350/boot-triggers", test_boot_triggers);
    qtest_add_func("/arm-dma350/integrity-trigger", test_integrity_trigger);
    qtest_add_func("/arm-dma350/autoboot", test_autoboot);
    qtest_add_func("/arm-dma350/hardware-trigger-gpo", test_hardware_trigger_gpo);
    qtest_add_func("/arm-dma350/cross-channel", test_cross_channel_programming);
    qtest_add_func("/arm-dma350/copy-irq", test_copy_irq);
    qtest_add_func("/arm-dma350/errors", test_error);
    qtest_add_func("/arm-dma350/pause-stop-reset", test_pause_stop_reset);
    qtest_add_func("/arm-dma350/increments", test_increment);
    qtest_add_func("/arm-dma350/empty-alignment", test_empty_and_alignment);
    qtest_add_func("/arm-dma350/link-fill-2d", test_link_fill_2d);
    qtest_add_func("/arm-dma350/wrap-restart-trigger",
                   test_wrap_restart_trigger);
    qtest_add_func("/arm-dma350/peripheral", test_peripheral);
    qtest_add_func("/arm-dma350/template-global", test_template_global);
    return g_test_run();
}
