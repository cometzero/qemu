/*
 * Zena RSE board contracts. Real S/NS access checks live in guest probes:
 * qtest's unspecified memory attributes must not be confused with CPU security.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define SACFG 0x50080000
#define NSACFG 0x40080000

static QTestState *start_rse(void)
{
    return qtest_init("-M zena-css-rse -display none -serial null");
}

static void assert_qom_int(QTestState *qts, const char *path,
                           const char *property, uint64_t value)
{
    QDict *rsp = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                          "'path':%s,'property':%s}}", path, property);
    g_assert_cmpuint(qdict_get_int(rsp, "return"), ==, value);
    qobject_unref(rsp);
}

static void test_topology(void)
{
    QTestState *qts = start_rse();
    QDict *rsp = qtest_qmp(qts, "{'execute':'query-cpus-fast'}");

    g_assert_cmpuint(qlist_size(qdict_get_qlist(rsp, "return")), ==, 1);
    qobject_unref(rsp);
    assert_qom_int(qts, "/machine", "init-svtor", 0x31000000);
    /* The realized NVIC property includes its 16 internal exception slots. */
    assert_qom_int(qts, "/machine/armv7m", "num-irq", 192 + 16);
    assert_qom_int(qts, "/machine/armv7m", "num-prio-bits", 3);
    for (unsigned i = 0; i < 4; i++) {
        g_autofree char *path = g_strdup_printf("/machine/timer%u", i);
        rsp = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                        "'path':%s,'property':'counter'}}", path);
        g_assert_cmpstr(qdict_get_str(rsp, "return"), ==, "/machine/counter");
        qobject_unref(rsp);
    }
    qtest_quit(qts);
}

static void test_memory(void)
{
    static const struct {
        uint64_t secure;
        uint64_t ns;
        uint64_t size;
    } ram[] = {
        { 0x31000000, 0x21000000, 256 * 1024 },
        { 0x31040000, 0x21040000, 256 * 1024 },
        { 0x10000000, 0x00000000, 32 * 1024 },
        { 0x30000000, 0x20000000, 32 * 1024 },
    };
    QTestState *qts = start_rse();

    /* Debug accesses intentionally bypass CPU attribution during image load. */
    for (unsigned i = 0; i < ARRAY_SIZE(ram); i++) {
        uint32_t lo = 0xa5000000 | i;
        uint32_t hi = 0x5a000000 | i;

        qtest_writel(qts, ram[i].secure, lo);
        qtest_writel(qts, ram[i].secure + ram[i].size - 4, hi);
        g_assert_cmphex(qtest_readl(qts, ram[i].ns), ==, lo);
        g_assert_cmphex(qtest_readl(qts, ram[i].ns + ram[i].size - 4), ==, hi);
    }
    /* First hole after each implemented TCM and after both VM banks. */
    g_assert_cmphex(qtest_readl(qts, 0x10008000), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x30008000), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x31080000), ==, 0);
    qtest_writel(qts, 0x11000000, 0x12345678);
    qtest_writel(qts, 0x1101fffc, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0x11000000), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x1101fffc), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x11020000), ==, 0);
    qtest_quit(qts);
}

static void test_peripherals(void)
{
    QTestState *qts = start_rse();

    /* PL011 UART and bank-local MPC identification, independent of revision. */
    g_assert_cmphex(qtest_readl(qts, 0x58101fe0), ==, 0x11);
    g_assert_cmphex(qtest_readl(qts, 0x58101fe4) & 15, ==, 0);
    for (unsigned i = 0; i < 2; i++) {
        uint64_t mpc = 0x50083000 + i * 0x1000;
        g_assert_cmphex(qtest_readl(qts, mpc + 0xfe0), ==, 0x60);
        g_assert_cmphex(qtest_readl(qts, mpc + 0xfe4) & 15, ==, 8);
    }
    /* Give qtest's NS peripheral accesses access to all four timer ports. */
    qtest_writel(qts, SACFG + 0x70, 0x27);
    for (unsigned i = 0; i < 4; i++) {
        uint64_t timer = 0x48000000 + i * 0x1000;

        g_assert_cmphex(qtest_readl(qts, timer + 0xff0), ==, 0x0d);
        g_assert_cmphex(qtest_readl(qts, timer + 0xff4), ==, 0xf0);
        qtest_writel(qts, timer + 0x10, 100000000 + i);
        g_assert_cmpuint(qtest_readl(qts, timer + 0x10), ==, 100000000 + i);
        g_assert_cmpuint(qtest_readl(qts, timer + 0x2c), ==, 0);
    }
    g_assert_cmphex(qtest_readl(qts, 0x58020004), ==, 0x30322);
    g_assert_cmphex(qtest_readl(qts, 0x48020004), ==, 0x30322);
    qtest_writel(qts, 0x58020004, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, 0x48020004), ==, 0x30322);
    qtest_quit(qts);
}

static void test_timestamp_watchdog(void)
{
    QTestState *q = start_rse();
    uint64_t ctl = 0x48040000, ref = 0x48041000;
    const uint64_t counter = 0x5015a000;

    qtest_irq_intercept_in(q, "/machine/armv7m");
    /* qtest bus requests are NS: allow the counter port for this diagnostic. */
    qtest_set_irq_in(q, "/machine/ppcexp0", "cfg_nonsec", 9, 1);
    qtest_writel(q, ctl + 8, 100); /* 100 ticks at 100 MHz = 1 us. */
    qtest_writel(q, ctl, 1);
    qtest_clock_step(q, 10000);
    g_assert_cmphex(qtest_readl(q, ctl), ==, 1); /* Counter remains gated. */
    qtest_writel(q, counter, 1);
    qtest_clock_step(q, 400);
    qtest_writel(q, counter, 0);
    qtest_clock_step(q, 10000);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, counter, 1);
    qtest_clock_step(q, 599);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 1);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 0));
    qtest_clock_step(q, 1000);
    g_assert_true(qtest_get_irq(q, 0)); /* NS reset masked; delivered as IRQ0. */
    g_assert_cmphex(qtest_readl(q, ctl), ==, 7);
    qtest_writel(q, ref, 0);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 999);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_clock_step(q, 1);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_system_reset(q);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, ctl), ==, 0);
    qtest_quit(q);
}

static void test_slowclk_watchdog(void)
{
    QTestState *q = start_rse();
    const uint64_t wd = 0x5802e000;
    int64_t deadline;

    qtest_irq_intercept_out_named(q, "/machine/slowclk-watchdog", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, wd + 0xfe0), ==, 0x24);
    qtest_writel(q, wd, 32);
    qtest_writel(q, wd + 8, 1);
    /* The timestamp counter remains disabled throughout this test. */
    qtest_clock_step(q, 999999);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_clock_step(q, 2);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_cmphex(qtest_readl(q, wd + 0x10), ==, 1);
    qtest_writel(q, wd + 0xc, 1);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, wd + 8, 3);
    qtest_clock_step(q, 1000001);
    qtest_clock_step(q, 1031250);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_quit(q);

    /* IRQ interception replaces the wire: repeat with the board reset path. */
    q = start_rse();
    qtest_writel(q, wd, 32);
    qtest_writel(q, wd + 8, 3);
    qtest_clock_step(q, 1000001);
    qtest_clock_step(q, 1031250);
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qtest_readl(q, 0x58021100) != 8 &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(q, 0x58021100), ==, 8);
    g_assert_cmphex(qtest_readl(q, wd + 8), ==, 0);
    qtest_quit(q);
}

static void test_flash(void)
{
    QTestState *qts = start_rse();
    uint64_t addr = 0xb3000042;

    g_assert_cmphex(qtest_readb(qts, addr), ==, 0xff);
    qtest_writeb(qts, addr, 0x40);
    qtest_writeb(qts, addr, 0x5a);
    qtest_writeb(qts, addr, 0x70);
    g_assert_cmphex(qtest_readb(qts, addr) & 0x80, ==, 0x80);
    qtest_writeb(qts, addr, 0xff);
    g_assert_cmphex(qtest_readb(qts, addr), ==, 0x5a);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readb(qts, addr), ==, 0x5a);
    qtest_writeb(qts, addr, 0x20);
    qtest_writeb(qts, addr, 0xd0);
    qtest_writeb(qts, addr, 0xff);
    g_assert_cmphex(qtest_readb(qts, addr), ==, 0xff);
    qtest_quit(qts);
}

static void test_security_config_reset(void)
{
    QTestState *qts = start_rse();

    qtest_writel(qts, SACFG + 0x70, 0xffffffff);
    qtest_writel(qts, SACFG + 0xb0, 0xffffffff);
    qtest_writel(qts, NSACFG + 0xb0, 0xffffffff);
    qtest_writel(qts, SACFG + 0x14, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x70), ==, 0x27);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0xb0), ==, 0x67);
    g_assert_cmphex(qtest_readl(qts, NSACFG + 0xb0), ==, 0x67);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x14), ==, 3);
    /* Write-once configuration lock, RAZ on read. */
    qtest_writel(qts, SACFG, 1);
    qtest_writel(qts, SACFG + 0x70, 0);
    qtest_writel(qts, SACFG + 0x14, 0);
    g_assert_cmphex(qtest_readl(qts, SACFG), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x70), ==, 0x27);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x14), ==, 3);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x70), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0xb0), ==, 0);
    g_assert_cmphex(qtest_readl(qts, NSACFG + 0xb0), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x14), ==, 0);
    qtest_writel(qts, SACFG + 0x14, 2);
    g_assert_cmphex(qtest_readl(qts, SACFG + 0x14), ==, 2);
    qtest_quit(qts);
}

static const struct InvalidArgs {
    const char *name;
    const char *option;
    const char *value;
    const char *message;
} invalid[] = {
    { "smp", "-smp", "2", "Invalid SMP CPUs" },
    { "ram", "-m", "1M", "fixed 576 KiB" },
    { "cpu", "-cpu", "cortex-m33", "Invalid CPU model" },
    { "rom-kernel", "-M", "zena-css-rse,boot-mode=rom", "requires -bios" },
    { "bl2-mode", "-M", "zena-css-rse,boot-mode=bl2", "boot-mode=runtime" },
    { "vector-align", "-M", "zena-css-rse,init-svtor=0x31000004",
      "128-byte aligned" },
    { "vector-ns", "-M", "zena-css-rse,init-svtor=0x21000000", "Secure VM" },
    { "vector-overflow", "-M", "zena-css-rse,init-svtor=0x100000000",
      "32 bits" },
    { "bios", "-bios", "unused.bin", "unsupported" },
    { "dtb", "-dtb", "unused.dtb", "unsupported" },
    { "initrd", "-initrd", "unused.img", "unsupported" },
    { "cmdline", "-append", "console=ttyAMA0", "unsupported" },
};

static void test_invalid(gconstpointer data)
{
    const struct InvalidArgs *arg = data;
    const char *argv[] = {
        qtest_qemu_binary(NULL), "-M", "zena-css-rse", "-accel", "qtest",
        "-display", "none", "-nodefaults", "-serial", "none",
        "-monitor", "none",
        "-kernel", "unused.elf",
        arg->option, arg->value, NULL,
    };
    g_autofree char *err = NULL;
    g_autoptr(GError) error = NULL;
    int status;

    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL,
                              G_SPAWN_STDOUT_TO_DEV_NULL,
                              NULL, NULL, NULL, &err, &status, &error));
    g_assert_no_error(error);
    g_assert_false(g_spawn_check_exit_status(status, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 1);
    g_assert_nonnull(strstr(err, arg->message));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-css-rse/topology", test_topology);
    qtest_add_func("zena-css-rse/memory", test_memory);
    qtest_add_func("zena-css-rse/peripherals", test_peripherals);
    qtest_add_func("zena-css-rse/flash", test_flash);
    qtest_add_func("zena-css-rse/timestamp-watchdog", test_timestamp_watchdog);
    qtest_add_func("zena-css-rse/slowclk-watchdog", test_slowclk_watchdog);
    qtest_add_func("zena-css-rse/security-config-reset",
                   test_security_config_reset);
    for (unsigned i = 0; i < ARRAY_SIZE(invalid); i++) {
        g_autofree char *name = g_strdup_printf("zena-css-rse/reject/%s",
                                               invalid[i].name);
        qtest_add_data_func(name, &invalid[i], test_invalid);
    }
    return g_test_run();
}
