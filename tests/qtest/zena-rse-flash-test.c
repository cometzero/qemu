/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define FLASH UINT64_C(0xb0000000)
#define ATU UINT64_C(0x50150000)
#define WINDOW UINT64_C(0x60000000)

static QTestState *start(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    uint64_t offset = (UINT64_C(0x8000060000000) - WINDOW) >> 13;

    qtest_writel(q, ATU + 0x20, WINDOW >> 13);
    qtest_writel(q, ATU + 0xa0, (WINDOW + 0x3ffffff) >> 13);
    qtest_writel(q, ATU + 0x120, offset);
    qtest_writel(q, ATU + 0x1a0, offset >> 32);
    qtest_writel(q, ATU + 0x220, 0x8000);
    qtest_writel(q, ATU + 4, 1);
    return q;
}

static void program_byte(QTestState *q, uint64_t addr, uint8_t value)
{
    qtest_writeb(q, addr, 0x50);
    qtest_writeb(q, addr, 0x40);
    qtest_writeb(q, addr, value);
    qtest_writeb(q, addr, 0x70);
    g_assert_cmphex(qtest_readb(q, addr), ==, 0x80);
    qtest_writeb(q, addr, 0xff);
}

static void program_and_status(void)
{
    QTestState *q = start();
    unsigned offset = 0x3110000;

    g_assert_cmphex(qtest_readq(q, FLASH + offset), ==, UINT64_MAX);
    for (unsigned i = 0; i < 8; i++) {
        program_byte(q, FLASH + offset + i, 0x10 + i);
    }
    g_assert_cmphex(qtest_readq(q, WINDOW + offset), ==,
                    UINT64_C(0x1716151413121110));
    /* Both views share command state, including repeated status bytes. */
    qtest_writeb(q, WINDOW + offset, 0x70);
    g_assert_cmphex(qtest_readl(q, FLASH + offset), ==, 0x80808080);
    g_assert_cmphex(qtest_readq(q, WINDOW + offset), ==,
                    UINT64_C(0x8080808080808080));
    qtest_writeb(q, FLASH + offset, 0xff);
    program_byte(q, WINDOW + offset + 1, 0x01);
    g_assert_cmphex(qtest_readb(q, FLASH + offset + 1), ==, 0x01);
    qtest_quit(q);
}

static void erase_and_reset(void)
{
    QTestState *q = start();
    unsigned offset = 0x3100000;

    program_byte(q, FLASH + offset + 0xfff, 0x21);
    program_byte(q, FLASH + offset + 0x1000, 0x32);
    qtest_writeb(q, WINDOW + offset, 0x20);
    qtest_writeb(q, WINDOW + offset, 0xd0);
    qtest_writeb(q, WINDOW + offset, 0x70);
    g_assert_cmphex(qtest_readb(q, FLASH + offset), ==, 0x80);
    qtest_writeb(q, FLASH + offset, 0xff);
    g_assert_cmphex(qtest_readb(q, FLASH + offset + 0xfff), ==, 0xff);
    g_assert_cmphex(qtest_readb(q, FLASH + offset + 0x1000), ==, 0x32);
    qtest_writeb(q, WINDOW + offset, 0x70);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readb(q, FLASH + offset), ==, 0xff);
    g_assert_cmphex(qtest_readb(q, FLASH + offset + 0x1000), ==, 0x32);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-rse-flash/program-status", program_and_status);
    qtest_add_func("zena-rse-flash/erase-reset", erase_and_reset);
    return g_test_run();
}
