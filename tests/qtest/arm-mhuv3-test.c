/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define AP_TX 0x40020000
#define AP_RX 0x40050000
#define SI_TX 0x38000000
#define SI_RX 0x38040000

/* HMP physical reads select the CPU's AS; they are debug, not access checks. */
static uint32_t si_read(QTestState *q, uint64_t addr)
{
    g_autofree char *command = g_strdup_printf("xp /1wx 0x%" PRIx64, addr);
    QDict *reply = qtest_qmp(q,
        "{'execute':'human-monitor-command','arguments':{"
        "'command-line':%s,'cpu-index':4}}", command);
    const char *text = qdict_get_str(reply, "return");
    const char *value = strchr(text, ':');
    uint32_t result;

    g_assert_nonnull(value);
    g_assert_null(strstr(value, "Cannot"));
    result = g_ascii_strtoull(value + 1, NULL, 0);
    qobject_unref(reply);
    return result;
}

static void tx(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=integrated-runtime "
                              "-smp 10 -nodefaults");

    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x10), ==, 1);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x20), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0xfcc), ==, 0x20);
    g_assert_cmphex(si_read(q, SI_RX + 0x1000), ==, 0);
    qtest_writel(q, AP_TX + 0x100c, 0x80000002);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x1000), ==, 0x80000002);
    g_assert_cmphex(si_read(q, SI_RX + 0x1000), ==, 0x80000002);
    g_assert_cmphex(si_read(q, SI_RX + 0x400), ==, 1);
    qtest_writel(q, AP_TX + 0x100c, 4);
    g_assert_cmphex(si_read(q, SI_RX + 0x1000), ==, 0x80000006);
    /* Invalid channel and writes to status cannot mutate channel zero. */
    qtest_writel(q, AP_TX + 0x102c, 0xffffffff);
    qtest_writel(q, AP_TX + 0x1000, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x1000), ==, 0x80000006);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(si_read(q, SI_RX + 0x1000), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x101c), ==, 1);
    qtest_quit(q);
}

static void rx(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=integrated-runtime "
        "-smp 10 -nodefaults "
        "-device loader,id=si-set,addr=0x3800100c,data=6,data-len=4,cpu-num=4 "
        "-device loader,id=si-ack,addr=0x38001018,data=1,data-len=4,cpu-num=4");

    qtest_irq_intercept_out_named(q, "/machine/si-to-ap", "sysbus-irq");
    /*
     * Generic loader writes use the selected CPU's real address space.
     * Re-register their reset callbacks after the sysbus callback so that
     * device reset does not erase the writes made by the loaders.
     */
    qtest_qom_set_bool(q, "/machine/peripheral/si-set", "realized", false);
    qtest_qom_set_bool(q, "/machine/peripheral/si-set", "realized", true);
    qtest_qom_set_bool(q, "/machine/peripheral/si-ack", "realized", false);
    qtest_qom_set_bool(q, "/machine/peripheral/si-ack", "realized", true);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");

    g_assert_cmphex(qtest_readl(q, AP_RX), ==, 1);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x1000), ==, 6);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x400), ==, 1);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, AP_RX + 0x1014, 6);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x1004), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x400), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x1000), ==, 6);
    qtest_writel(q, AP_RX + 0x1018, 2);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x1004), ==, 2);
    qtest_writel(q, AP_RX + 0x101c, 0);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x400), ==, 0);
    qtest_writel(q, AP_RX + 0x101c, 1);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x400), ==, 1);
    qtest_writel(q, AP_RX + 0x1008, 2);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x1000), ==, 4);
    g_assert_cmphex(si_read(q, SI_TX + 0x1010), ==, 1);
    g_assert_cmphex(si_read(q, SI_TX + 0x400), ==, 1);
    qtest_writel(q, AP_RX + 0x1008, 4);
    g_assert_cmphex(si_read(q, SI_TX + 0x1000), ==, 0);
    qtest_quit(q);
}

static void high_channels(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
                              "-global arm-mhuv3.num-channels=128");
    static const unsigned channels[] = { 31, 32, 63, 64, 95, 96, 127 };

    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x20), ==, 127);
    for (unsigned i = 0; i < ARRAY_SIZE(channels); i++) {
        unsigned ch = channels[i];

        qtest_writel(q, AP_TX + 0x100c + ch * 32, 0x80000001);
        g_assert_cmphex(si_read(q, SI_RX + 0x1000 + ch * 32), ==,
                        0x80000001);
        g_assert_cmphex(si_read(q, SI_RX + 0x400 + (ch / 32) * 4) &
                        (1U << (ch % 32)), ==, 1U << (ch % 32));
        g_assert_true(qtest_get_irq(q, 1));
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_false(qtest_get_irq(q, 1));
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(si_read(q, SI_RX + 0x400 + i * 4), ==, 0);
    }
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/arm-mhuv3/transmit", tx);
    qtest_add_func("/arm-mhuv3/receive-mask-ack", rx);
    qtest_add_func("/arm-mhuv3/high-channels", high_channels);
    return g_test_run();
}
