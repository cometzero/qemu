/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

static void flash_program(QTestState *q, uint64_t address, uint32_t word)
{
    qtest_writel(q, address, 0x40);
    qtest_writel(q, address, word);
    qtest_writel(q, address, 0xff);
}

/* Execute a flash instruction, reprogram it from RAM, and execute it again. */
static void test_mmio_xip(void)
{
    static const uint32_t code[] = {
        0xd2a00023, /* mov x3, #0x10000 (target in flash) */
        0xd2a80404, /* mov x4, #0x40200000 (results in RAM) */
        0xd63f0060, /* blr x3 */
        0xb9000085, /* str w5, [x4] */
        0x52800801, /* mov w1, #0x40 (single word program) */
        0xb9000061, /* str w1, [x3] */
        0x5280a8a1, /* mov w1, #0x545 */
        0x72aa5001, /* movk w1, #0x5280, lsl #16 (mov w5, #42) */
        0xb9000061, /* str w1, [x3] */
        0x52801fe1, /* mov w1, #0xff (read array) */
        0xb9000061, /* str w1, [x3] */
        0xd5033f9f, /* dsb sy */
        0xd5033fdf, /* isb */
        0xd63f0060, /* blr x3, with no intervening array data read */
        0xb9000485, /* str w5, [x4, #4] */
        0x14000000, /* b . */
    };
    QTestState *q;
    int64_t deadline;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("requires TCG");
        return;
    }
    q = qtest_init("-M virt -cpu cortex-a53 -accel tcg -S -nodefaults "
                   "-global driver=cfi.pflash01,property=direct-reads,value=off "
                   "-blockdev driver=null-co,node-name=flash,size=67108864,"
                   "read-zeroes=on -machine pflash0=flash "
                   "-device loader,addr=0x40210000,cpu-num=0");
    flash_program(q, 0x10000, 0x52800025); /* mov w5, #1 */
    flash_program(q, 0x10004, 0xd65f03c0); /* ret */
    for (unsigned i = 0; i < ARRAY_SIZE(code); i++) {
        qtest_writel(q, 0x40210000 + i * 4, code[i]);
    }
    qtest_qmp_assert_success(q, "{'execute':'cont'}");
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!qtest_readl(q, 0x40200004) && g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(q, 0x40200000), ==, 1);
    g_assert_cmphex(qtest_readl(q, 0x40200004), ==, 42);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("pflash-cfi01/mmio-xip", test_mmio_xip);
    return g_test_run();
}
