/*
 * Zena RSE boot controls. CPU register locks run on a Secure TCG guest;
 * qtest MMIO accesses alone cannot select Secure NVIC register banks.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define SYSCTRL 0x58021000
#define CPUCTRL 0x50011000
#define LCM 0x500a0000
#define OTP (LCM + 0x1000)
#define SAM 0x5009f000
#define INTEG_SYSCTRL 0x58100000
#define ILCU 0x58110000
#define OTPW 0x58111000
#define DCSU 0x58112000
#define COMMANDS 0x31001000
#define COMPLETE 0x31000800
#define DONE 0xb007cafe

static QTestState *start(void)
{
    return qtest_init("-M zena-css-rse -nodefaults");
}

static void wait_reset(QTestState *q, uint32_t syndrome)
{
    int64_t deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (qtest_readl(q, SYSCTRL + 0x100) != syndrome &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x100), ==, syndrome);
}

static void sysctrl(void)
{
    QTestState *q = start();

    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0xfe0), ==, 0xc2);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x100), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x120), ==, 0xe);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x254), ==, 0);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x25c), ==, 0xaaaaaaaa);
    qtest_writel(q, SYSCTRL + 0x14, 0x32);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x14), ==, 0x00320032);
    qtest_writel(q, SYSCTRL + 0x110, 0x31000181);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000181);
    qtest_writel(q, SYSCTRL + 0x110, 0x31000200);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000181);
    qtest_writel(q, CPUCTRL, 3);
    qtest_writel(q, CPUCTRL, 0);
    g_assert_cmphex(qtest_readl(q, CPUCTRL), ==, 3);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, CPUCTRL), ==, 0);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000000);
    qtest_writel(q, SYSCTRL + 0x110, 0x31000200);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000200);
    qtest_quit(q);
}

static void watchdog_reset_sources(void)
{
    QTestState *q = start();

    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x104), ==, 0x100);
    qtest_set_irq_in(q, "/machine/bootctrl", "watchdog-reset", 0, 1);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x100), ==, 0x80000000);
    /* A pending level must also reset when its mask is opened later. */
    qtest_writel(q, SYSCTRL + 0x104, UINT32_MAX);
    wait_reset(q, 2);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x104), ==, 0x100);
    qtest_set_irq_in(q, "/machine/bootctrl", "watchdog-reset", 0, 0);
    for (unsigned n = 1; n < 3; n++) {
        qtest_writel(q, SYSCTRL + 0x104, 0);
        qtest_writel(q, SYSCTRL + 0x110, 0x31001000);
        qtest_writel(q, SYSCTRL + 0x10c, 0x12345678);
        qtest_set_irq_in(q, "/machine/bootctrl", "watchdog-reset", n, 1);
        wait_reset(q, 1 << (n + 1));
        g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000000);
        g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x10c), ==, 0);
        qtest_set_irq_in(q, "/machine/bootctrl", "watchdog-reset", n, 0);
    }
    qtest_quit(q);
}

static void otp_lifecycle(void)
{
    QTestState *q = start();

    g_assert_cmphex(qtest_readl(q, LCM), ==, 0xcccc3c3c);
    g_assert_cmphex(qtest_readl(q, LCM + 8), ==, 0x33cc);
    qtest_writel(q, OTP + 0x180, 0x000f00f0);
    qtest_writel(q, OTP + 0x180, 0x00f0000f);
    qtest_writel(q, OTP + 0x180, 0);
    g_assert_cmphex(qtest_readl(q, OTP + 0x180), ==, 0x00ff00ff);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, OTP + 0x180), ==, 0x00ff00ff);

    qtest_writel(q, OTP + 0xe0, 0xffff0000);
    g_assert_cmphex(qtest_readl(q, LCM + 8), ==, 0x2222aa55);
    qtest_writel(q, LCM + 0x14, 0x5ec10e1e);
    wait_reset(q, 1 << 6);
    g_assert_cmphex(qtest_readl(q, LCM + 0x14), ==, UINT32_MAX);
    qtest_writel(q, LCM + 0x100, 0x55555555);
    qtest_writel(q, LCM + 0x110, UINT32_MAX);
    qtest_writel(q, LCM + 0x100, 0);
    qtest_writel(q, LCM + 0x110, 0);
    g_assert_cmphex(qtest_readl(q, LCM + 0x100), ==, 0x55555555);

    /* Commit four CM keys and the ROTPK, using their actual zero counts. */
    for (unsigned key = 0; key < 7; key++) {
        if (key == 4 || key == 5) {
            continue;
        }
        for (unsigned word = 0; word < 8; word++) {
            qtest_writel(q, OTP + key * 32 + word * 4, 0x04030201);
        }
    }
    qtest_writel(q, OTP + 0xe4, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, OTP + 0xe4), ==, 0);
    qtest_writel(q, OTP + 0xe8, 0x1234d8);
    g_assert_cmphex(qtest_readl(q, LCM), ==, 0xdddd5a5a);
    g_assert_cmphex(qtest_readl(q, LCM + 0x20), ==, 0x1234);
    for (unsigned offset = 0x80; offset < 0xc0; offset += 4) {
        qtest_writel(q, OTP + offset, 0x04030201);
    }
    qtest_writel(q, OTP + 0xec, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, OTP + 0xec), ==, 0);
    g_assert_cmphex(qtest_readl(q, LCM), ==, 0xeeeea5a5);
    g_assert_cmphex(qtest_readl(q, OTP), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, LCM), ==, 0xeeeea5a5);
    g_assert_cmphex(qtest_readl(q, LCM + 4), ==, 0);
    g_assert_cmphex(qtest_readl(q, OTP + 0x180), ==, 0x00ff00ff);
    qtest_quit(q);
}

static void integration(void)
{
    QTestState *q = start();

    g_assert_cmphex(qtest_readl(q, ILCU + 0xfe0), ==, 0xeb);
    g_assert_cmphex(qtest_readl(q, DCSU + 0xfe0), ==, 0x76);
    g_assert_cmphex(qtest_readl(q, DCSU + 0xff4), ==, 0x90);
    g_assert_cmphex(qtest_readl(q, ILCU + 0x68), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x34), ==, 0x80);
    qtest_writel(q, ILCU + 0x60, 0xdeadbeef);
    qtest_writel(q, ILCU + 0x64, 0x2badfeed);
    qtest_writel(q, ILCU + 0x68, 1);
    qtest_writel(q, ILCU + 0x68, 0);
    qtest_writel(q, ILCU + 4, 2);
    qtest_writel(q, ILCU + 8, 1);
    qtest_writel(q, ILCU + 0xc, 3);
    g_assert_cmphex(qtest_readl(q, ILCU + 0x60), ==, 0); /* WO. */
    g_assert_cmphex(qtest_readl(q, ILCU + 0x64), ==, 0);
    g_assert_cmphex(qtest_readl(q, ILCU + 0x68), ==, 1);
    g_assert_cmphex(qtest_readl(q, ILCU + 0xc), ==, 0x303);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x34), ==, 0xe8);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x60), ==, 0x300);
    qtest_writel(q, OTPW + 8, 0x12345678);
    qtest_writel(q, OTPW + 0xc, 0xabcdef01);
    qtest_writel(q, DCSU, 0xabc);
    qtest_writel(q, DCSU, 0xdef);
    qtest_writel(q, DCSU + 0x30, 0x80000000);
    qtest_writel(q, DCSU + 0xf4, 0xffffffff);
    qtest_writel(q, DCSU + 0x90, 0xff); /* Host CMD is RO to RSE. */
    qtest_writel(q, DCSU + 0xc0, 0xff000001);
    g_assert_cmphex(qtest_readl(q, DCSU), ==, 0xabc);
    g_assert_cmphex(qtest_readl(q, DCSU + 0xf4), ==, 0x1fffffff);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x90), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU + 0xc0), ==, 1); /* No host ACK. */

    qtest_writel(q, SYSCTRL + 0x108, 0x20); /* System cold reset request. */
    wait_reset(q, 0x20);
    g_assert_cmphex(qtest_readl(q, ILCU + 0x68), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x120), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x124), ==, 0xe8);
    qtest_system_reset(q); /* Cold reset, retaining POR-only GP_AON. */
    g_assert_cmphex(qtest_readl(q, OTPW + 8), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(q, OTPW + 0xc), ==, 0xabcdef01);
    g_assert_cmphex(qtest_readl(q, ILCU + 0x68), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x120), ==, 0);
    g_assert_cmphex(qtest_readl(q, DCSU + 0x124), ==, 0x80);
    qtest_writel(q, DCSU, 0xdef);
    g_assert_cmphex(qtest_readl(q, DCSU), ==, 0xdef);
    qtest_quit(q);
}

static void software_cold_reset(void)
{
    QTestState *q = start();

    qtest_writel(q, SYSCTRL + 0x10c, 0x12345678);
    qtest_writel(q, SYSCTRL + 0x250, 0x87654321);
    qtest_writel(q, SYSCTRL + 0x110, 0x31000181);
    qtest_writel(q, OTPW + 8, 0x13579bdf);
    /* SWSYN alone does not request reset or latch a new syndrome. */
    qtest_writel(q, SYSCTRL + 0x108, 0xa5000000);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x100), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x10c), ==, 0x12345678);
    qtest_writel(q, SYSCTRL + 0x108, 0xa5000020);
    wait_reset(q, 0xa5000020);
    /* Guide 9.4.13.7: SWRESET has cold reset semantics, including VTOR. */
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x10c), ==, 0);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x250), ==, 0);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000000);
    g_assert_cmphex(qtest_readl(q, OTPW + 8), ==, 0x13579bdf);
    qtest_quit(q);
}

static void provisioning_reset(void)
{
    QTestState *q = start();

    qtest_writel(q, LCM + 0x14, 0x5ec10e1e); /* Virgin TP cannot enter SP. */
    g_assert_cmphex(qtest_readl(q, LCM + 0x14), ==, 0);
    qtest_writel(q, OTP + 0xe0, 0xffff);
    qtest_writel(q, ILCU + 4, 2);
    qtest_writel(q, LCM + 0x100, 0x55555555);
    qtest_writel(q, LCM + 0x110, 0x11111111);
    qtest_writel(q, LCM + 0x14, 0x5ec10e1e);
    wait_reset(q, 1 << 6);
    g_assert_cmphex(qtest_readl(q, LCM + 0x14), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, ILCU + 4), ==, 2);
    g_assert_cmphex(qtest_readl(q, LCM + 0x100), ==, 0x55555555);
    g_assert_cmphex(qtest_readl(q, LCM + 0x110), ==, 0x11111111);
    qtest_writel(q, SYSCTRL + 0x108, 0x20);
    wait_reset(q, 0x20);
    g_assert_cmphex(qtest_readl(q, LCM + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(q, OTP + 0xe0), ==, 0xffff);
    qtest_quit(q);
}

static void integration_sysctrl(void)
{
    QTestState *q = start();

    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL), ==, 0x101);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 4), ==, 0xf000f);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0x10), ==, 3);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0xfe0), ==, 0xef);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0xfe4), ==, 0xb7);
    qtest_writel(q, INTEG_SYSCTRL, 0xffff0002);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL), ==, 0x202);
    qtest_writel(q, INTEG_SYSCTRL + 4, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 4), ==, 0x1f001f);
    qtest_writel(q, INTEG_SYSCTRL + 4, 0);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 4), ==, 0);
    qtest_writel(q, INTEG_SYSCTRL + 0x10, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0x10), ==, 0x1b);
    qtest_writel(q, INTEG_SYSCTRL + 0x14, UINT32_MAX);
    qtest_writel(q, INTEG_SYSCTRL + 8, UINT32_MAX);
    qtest_writel(q, INTEG_SYSCTRL + 0xfe0, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 8), ==, 0);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0xfe0), ==, 0xef);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL), ==, 0x101);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 4), ==, 0xf000f);
    g_assert_cmphex(qtest_readl(q, INTEG_SYSCTRL + 0x10), ==, 3);
    qtest_quit(q);
}

static void otp_key_counts(void)
{
    g_autofree char *dir = g_dir_make_tmp("zena-rse-keys-XXXXXX", NULL);
    g_autofree char *input = g_build_filename(dir, "input.bin", NULL);
    g_autofree char *data = g_malloc0(0x10000);
    static const uint32_t expected_errors[] = { 0, 1 << 6, 1 };

    g_assert_nonnull(dir);
    for (unsigned i = 0; i < ARRAY_SIZE(expected_errors); i++) {
        QTestState *q;

        memset(data, 0, 0x10000);
        /* Six synthetic secret keys with 128 zero bits each, blank ROTPK. */
        memset(data, 0x55, 0xc0);
        data[0xe0] = data[0xe1] = 0xff; /* TCI. */
        memset(data + 0xe4, 0x80, 4);
        data[0xe9] = 8; /* GPPC=8, ROTPK zero count 256 encoded as 0. */
        data[0xec] = data[0xed] = 0x80;
        if (i == 1) {
            data[0xc0] = 1; /* ROTPK no longer matches zero count 0. */
        } else if (i == 2) {
            memset(data, 0, 32); /* Blank secret keys must still fail. */
            data[0xe4] = 0;
        }
        g_assert_true(g_file_set_contents(input, data, 0x10000, NULL));
        q = qtest_initf("-M zena-css-rse -nodefaults "
                        "-global zena-rse-bootctrl.otp-image=%s", input);
        g_assert_cmphex(qtest_readl(q, LCM), ==, 0xeeeea5a5);
        g_assert_cmphex(qtest_readl(q, LCM + 4), ==, expected_errors[i]);
        qtest_system_reset(q);
        g_assert_cmphex(qtest_readl(q, LCM + 4), ==, expected_errors[i]);
        qtest_quit(q);
    }
    unlink(input);
    rmdir(dir);
}

static void otp_output(void)
{
    g_autofree char *dir = g_dir_make_tmp("zena-rse-otp-XXXXXX", NULL);
    g_autofree char *input = g_build_filename(dir, "input.bin", NULL);
    g_autofree char *output = g_build_filename(dir, "output.bin", NULL);
    g_autofree char *data = g_malloc0(0x10000);
    g_autofree char *saved = NULL;
    gsize size;
    QDict *response;
    QTestState *q;

    g_assert_nonnull(dir);
    g_assert_true(g_file_set_contents(input, data, 0x10000, NULL));
    q = qtest_initf("-M zena-css-rse -nodefaults "
                    "-global zena-rse-bootctrl.otp-image=%s "
                    "-global zena-rse-bootctrl.otp-output=%s", input, output);
    qtest_writel(q, OTP + 0x180, 0x78563412);
    response = qtest_qmp(q, "{'execute':'qom-get', 'arguments':{"
                         "'path':'/machine/bootctrl',"
                         "'property':'lifecycle-state'}}");
    g_assert_cmphex(qdict_get_int(response, "return"), ==, 0xcccc3c3c);
    qobject_unref(response);
    response = qtest_qmp(q, "{'execute':'qom-get', 'arguments':{"
                         "'path':'/machine/bootctrl',"
                         "'property':'cm-keys-committed'}}");
    g_assert_false(qdict_get_bool(response, "return"));
    qobject_unref(response);
    qtest_qmp_assert_success(q, "{'execute':'quit'}");
    qtest_wait_qemu(q);
    qtest_quit(q);
    g_assert_true(g_file_get_contents(output, &saved, &size, NULL));
    g_assert_cmpuint(size, ==, 0x10000);
    g_assert_cmpmem(saved + 0x180, 4, "\x12\x34\x56\x78", 4);
    g_clear_pointer(&saved, g_free);
    g_assert_true(g_file_get_contents(input, &saved, &size, NULL));
    g_assert_cmpmem(saved, size, data, 0x10000); /* Input was preserved. */
    unlink(output);
    unlink(input);
    rmdir(dir);
}

static unsigned sam_stage(QTestState *q, const uint32_t *config)
{
    unsigned zeros = 0;

    for (unsigned i = 0; i < (0x70 - 0x14) / 4; i++) {
        qtest_writel(q, SAM + 0x14 + i * 4, config[i]);
        zeros += 32 - ctpop32(config[i]);
    }
    return zeros;
}

static void sam_integrity(void)
{
    QTestState *q = start();
    uint32_t config[(0x70 - 0x14) / 4] = { 0 };
    unsigned zeros;

    qtest_irq_intercept_out_named(q, "/machine/bootctrl", "sysbus-irq");
    config[0] = (1 << 3) | (1 << 4); /* Export masks. */
    config[2] = config[0]; /* Input masks. */
    config[4] = (0xc << 12) | (0xb << 16); /* Severe and critical routes. */
    zeros = sam_stage(q, config);
    g_assert_cmphex(qtest_readl(q, SAM + 0x1c), ==, 0);
    qtest_writel(q, SAM + 0x70, zeros + 1);
    g_assert_cmphex(qtest_readl(q, SAM + 0x1c), ==, 0);
    qtest_writel(q, SAM + 0x70, zeros);
    g_assert_cmphex(qtest_readl(q, SAM + 0x1c), ==, config[2]);
    qtest_set_irq_in(q, "/machine/bootctrl", "event", 3, 1);
    g_assert_cmphex(qtest_readl(q, SAM + 4), ==, 1 << 3);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 2));
    qtest_set_irq_in(q, "/machine/bootctrl", "event", 4, 1);
    g_assert_true(qtest_get_irq(q, 2));
    qtest_writel(q, SAM + 0xc, 1 << 3);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 2));
    qtest_writel(q, SAM + 0xc, 1 << 4);
    g_assert_false(qtest_get_irq(q, 2));
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, SAM + 4), ==, 0);
    g_assert_cmphex(qtest_readl(q, SAM + 0x1c), ==, 0);
    qtest_quit(q);
}

static void cpu_locks(void)
{
    /*
     * Thumb command interpreter. Each 16-byte record contains address,
     * value, write-enable and readback. Address zero terminates the list.
     *
     * ldr r4,=COMMANDS; loop: ldr r0,[r4]; cbz r0,done;
     * ldr r1,[r4,#4]; ldr r2,[r4,#8]; cbz r2,read; str r1,[r0];
     * read: ldr r3,[r0]; str r3,[r4,#12]; adds r4,#16; b loop;
     * done: ldr r0,=COMPLETE; ldr r1,=DONE; str r1,[r0]; wfi; b .-2
     */
    static const uint8_t code[] = {
        0x07, 0x4c, 0x20, 0x68, 0x38, 0xb1, 0x61, 0x68,
        0xa2, 0x68, 0x02, 0xb1, 0x01, 0x60, 0x03, 0x68,
        0xe3, 0x60, 0x10, 0x34, 0xf5, 0xe7, 0x03, 0x48,
        0x03, 0x49, 0x01, 0x60, 0x30, 0xbf, 0xfd, 0xe7,
        0x00, 0x10, 0x00, 0x31, 0x00, 0x08, 0x00, 0x31,
        0xfe, 0xca, 0x07, 0xb0,
    };
    static const struct {
        uint32_t addr, value, expected;
    } commands[] = {
        { 0xe000ed08, 0x31000000, 0x31000000 }, /* Secure VTOR. */
        { 0xe000edd8, 1, 1 },                  /* SAU region selector. */
        { 0xe000eddc, 0x31040000, 0x31040000 }, /* SAU base. */
        { 0xe000ede0, 0x31047fe2, 0x31047fe2 }, /* SAU limit, disabled. */
        { 0xe000ed98, 1, 1 },                  /* Secure MPU selector. */
        { 0xe000ed9c, 0x31000000, 0x31000000 }, /* MPU base. */
        { 0xe000eda0, 0x3107ffe0, 0x3107ffe0 }, /* MPU limit, disabled. */
        { 0xe000edc0, 0x44, 0x44 },            /* Secure MPU MAIR0. */
        { 0xe000ed94, 6, 6 },                  /* MPU disabled. */
        { CPUCTRL, 7, 7 },
        { CPUCTRL, 0, 7 },                     /* W1S cannot clear. */
        { 0xe000ed08, 0x31000100, 0x31000000 },
        { 0xe000edd8, 2, 1 },
        { 0xe000eddc, 0x31050000, 0x31040000 },
        { 0xe000ede0, 0x31057fe0, 0x31047fe2 },
        { 0xe000ed98, 2, 1 },
        { 0xe000ed9c, 0x31040000, 0x31000000 },
        { 0xe000eda0, 0x31047fe0, 0x3107ffe0 },
        { 0xe000edc0, 0xff, 0xff },             /* MAIR is outside LOCKSMPU. */
        { 0xe000ed94, 4, 6 },
        { 0xe000ed0c, 0x05fa6000, 0xfa050000 }, /* AIRCR fields locked. */
        { 0xe000edd0, 2, 0 },                  /* SAU_CTRL locked. */
    };
    QTestState *q;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("TCG is required for Secure CPU lock checks");
        return;
    }
    q = qtest_init("-M zena-css-rse -accel tcg -S -nodefaults");
    qtest_writel(q, 0x31000000, 0x3107f000);
    qtest_writel(q, 0x31000004, 0x31000201);
    qtest_memwrite(q, 0x31000200, code, sizeof(code));
    for (unsigned cycle = 0; cycle < 2; cycle++) {
        int64_t deadline;

        qtest_system_reset(q);
        g_assert_cmphex(qtest_readl(q, CPUCTRL), ==, 0);
        qtest_writel(q, COMPLETE, 0);
        for (unsigned i = 0; i < ARRAY_SIZE(commands); i++) {
            qtest_writel(q, COMMANDS + i * 16, commands[i].addr);
            qtest_writel(q, COMMANDS + i * 16 + 4, commands[i].value);
            qtest_writel(q, COMMANDS + i * 16 + 8, 1);
            qtest_writel(q, COMMANDS + i * 16 + 12, UINT32_MAX);
        }
        qtest_writel(q, COMMANDS + ARRAY_SIZE(commands) * 16, 0);
        qtest_qmp_assert_success(q, "{'execute':'cont'}");
        deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        while (qtest_readl(q, COMPLETE) != DONE &&
               g_get_monotonic_time() < deadline) {
            g_usleep(1000);
        }
        qtest_qmp_assert_success(q, "{'execute':'stop'}");
        g_assert_cmphex(qtest_readl(q, COMPLETE), ==, DONE);
        for (unsigned i = 0; i < ARRAY_SIZE(commands); i++) {
            g_assert_cmphex(qtest_readl(q, COMMANDS + i * 16 + 12),
                            ==, commands[i].expected);
        }
    }
    qtest_quit(q);
}

static void unprivileged_lock_fault(void)
{
    /*
     * Set LOCKSVTAIRCR, enter unprivileged Secure thread mode (CONTROL=1),
     * then write VTOR. The lock must not suppress the access fault. The
     * HardFault handler at +0x40 records CFSR/HFSR and its completion marker;
     * reaching the instruction after the forbidden write records 0xbadbad.
     */
    static const uint8_t code[] = {
        0x14, 0x48, 0x01, 0x21, 0x01, 0x60, 0x14, 0x48,
        0x14, 0x49, 0x01, 0x22, 0x82, 0xf3, 0x14, 0x88,
        0xbf, 0xf3, 0x6f, 0x8f, 0x01, 0x60, 0x12, 0x48,
        0x12, 0x49, 0x01, 0x60, 0xfe, 0xe7,
        [0x40] = 0x07, 0x48, 0x09, 0x49, 0x0a, 0x68, 0x42, 0x60,
        0x4a, 0x68, 0x82, 0x60, 0x07, 0x49, 0x01, 0x60,
        0xfe, 0xe7, 0x00, 0x00, 0x00, 0x10, 0x01, 0x50,
        0x08, 0xed, 0x00, 0xe0, 0x00, 0x01, 0x00, 0x31,
        0x00, 0x08, 0x00, 0x31, 0xad, 0xdb, 0xba, 0x00,
        0x28, 0xed, 0x00, 0xe0, 0xfe, 0xca, 0xce, 0xfa,
    };
    QTestState *q;
    int64_t deadline;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("TCG is required for the unprivileged lock regression");
        return;
    }
    q = qtest_init("-M zena-css-rse -accel tcg -S -nodefaults");
    qtest_writel(q, 0x31000000, 0x3107f000);
    qtest_writel(q, 0x31000004, 0x31000201);
    qtest_writel(q, 0x3100000c, 0x31000241);
    qtest_memwrite(q, 0x31000200, code, sizeof(code));
    qtest_system_reset(q);
    qtest_qmp_assert_success(q, "{'execute':'cont'}");
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qtest_readl(q, COMPLETE) == 0 &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    qtest_qmp_assert_success(q, "{'execute':'stop'}");
    g_assert_cmphex(qtest_readl(q, COMPLETE), ==, 0xfacecafe);
    g_assert_cmphex(qtest_readl(q, COMPLETE + 4) & 0x200, ==, 0x200);
    g_assert_cmphex(qtest_readl(q, COMPLETE + 8), ==, 0x40000000);
    qtest_quit(q);
}

static void cold_reset_vector(void)
{
    /* Each reset handler records its initial stack and a distinct marker. */
    static const uint8_t code[] = {
        0x03, 0x48, 0x69, 0x46, 0x41, 0x60, 0x03, 0x49,
        0x01, 0x60, 0x30, 0xbf, 0xff, 0xf7, 0xfd, 0xbf,
        0x00, 0x08, 0x00, 0x31, 0xfe, 0xca, 0x07, 0xb0,
    };
    QTestState *q;
    int64_t deadline;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("TCG is required for the cold reset vector regression");
        return;
    }
    q = qtest_init("-M zena-css-rse -accel tcg -S -nodefaults");
    qtest_writel(q, 0x31000000, 0x3107f000);
    qtest_writel(q, 0x31000004, 0x31000201);
    qtest_writel(q, 0x31000100, 0x3107e000);
    qtest_writel(q, 0x31000104, 0x31000301);
    qtest_memwrite(q, 0x31000200, code, sizeof(code));
    qtest_memwrite(q, 0x31000300, code, sizeof(code));
    qtest_writel(q, 0x31000314, 0xbadbad);
    qtest_writel(q, SYSCTRL + 0x110, 0x31000101);
    qtest_writel(q, SYSCTRL + 0x108, 0x20);
    wait_reset(q, 0x20);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x110), ==, 0x31000000);
    qtest_qmp_assert_success(q, "{'execute':'cont'}");
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qtest_readl(q, COMPLETE) == 0 &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    qtest_qmp_assert_success(q, "{'execute':'stop'}");
    g_assert_cmphex(qtest_readl(q, COMPLETE), ==, DONE);
    g_assert_cmphex(qtest_readl(q, COMPLETE + 4), ==, 0x3107f000);
    qtest_quit(q);
}

static void subpage_fetch(void)
{
    /* Enable an MPU subpage spanning the VM boundary, then branch into it. */
    static const uint8_t setup[] = {
        0x09, 0x48, 0x00, 0x21, 0x01, 0x60, 0x09, 0x49,
        0x41, 0x60, 0x09, 0x49, 0x81, 0x60, 0x4f, 0xf0,
        0x44, 0x01, 0x81, 0x62, 0x05, 0x21, 0x40, 0xf8,
        0x04, 0x1c, 0xbf, 0xf3, 0x4f, 0x8f, 0xbf, 0xf3,
        0x6f, 0x8f, 0x04, 0x48, 0x00, 0x47, 0x00, 0x00,
        0x98, 0xed, 0x00, 0xe0, 0xe0, 0xff, 0x03, 0x31,
        0x01, 0x00, 0x04, 0x31, 0xff, 0xff, 0x03, 0x31,
    };
    /* MOVW r0,#0xcafe crosses the page; store r0 at COMPLETE and wait. */
    static const uint8_t cross[] = {
        0x4c, 0xf6, 0xfe, 0x20, 0x40, 0xf6, 0x00, 0x01,
        0xc3, 0xf2, 0x00, 0x11, 0x08, 0x60, 0x30, 0xbf,
        0xff, 0xf7, 0xfd, 0xbf,
    };
    QTestState *q;
    int64_t deadline;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("TCG is required for the subpage fetch regression");
        return;
    }
    q = qtest_init("-M zena-css-rse -accel tcg -S -nodefaults");
    qtest_writel(q, 0x31000000, 0x3107f000);
    qtest_writel(q, 0x31000004, 0x31000201);
    qtest_memwrite(q, 0x31000200, setup, sizeof(setup));
    qtest_memwrite(q, 0x3103fffe, cross, sizeof(cross));
    qtest_system_reset(q);
    qtest_qmp_assert_success(q, "{'execute':'cont'}");
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qtest_readl(q, COMPLETE) != 0xcafe &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    qtest_qmp_assert_success(q, "{'execute':'stop'}");
    g_assert_cmphex(qtest_readl(q, COMPLETE), ==, 0xcafe);
    qtest_quit(q);
}

static void sam_four_counters(void)
{
    static const uint32_t config[23] = {
        0xffffffff, 0x1f, 0xf99fffff, 0x1f,
        0xccccbb8b, 0xcccccccc, 0xcccccccc, 0xcccccccc, 0x000cccac,
    };
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults "
                              "-global zena-rse-bootctrl.sam-event-counters=4");

    g_assert_cmphex(qtest_readl(q, SAM) & 0x700, ==, 0x300);
    for (unsigned i = 0; i < ARRAY_SIZE(config); i++) {
        qtest_writel(q, SAM + 0x14 + 4 * i, config[i]);
    }
    /* Reserved SAMEC4..7 neither accept writes nor contribute zero bits. */
    qtest_writel(q, SAM + 0x54, UINT32_MAX);
    qtest_writel(q, SAM + 0x70, 0x24e); /* Wrong eight-counter value. */
    g_assert_cmphex(qtest_readl(q, SAM + 0x14), ==, 0);
    qtest_writel(q, SAM + 0x70, 0x1ce); /* Value in the reference OTP ICS. */
    g_assert_cmphex(qtest_readl(q, SAM + 0x14), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, SAM + 0x54), ==, 0);
    g_assert_cmphex(qtest_readl(q, SAM + 0x70), ==, 0x1ce);
    qtest_quit(q);
}

static void dma_cpu_hold(void)
{
    /* Secure reset handler stores DONE then sleeps. */
    static const uint8_t code[] = {
        0x03, 0x48, 0x69, 0x46, 0x41, 0x60, 0x03, 0x49,
        0x01, 0x60, 0x30, 0xbf, 0xff, 0xf7, 0xfd, 0xbf,
        0x00, 0x08, 0x00, 0x31, 0xfe, 0xca, 0x07, 0xb0,
    };
    QTestState *q;
    int64_t deadline;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("TCG is required for DMA CPU hold checks");
        return;
    }
    q = qtest_init("-M zena-css-rse -accel tcg -S -nodefaults "
                   "-global zena-rse-bootctrl.dma-boot=on");
    qtest_writel(q, 0x31000000, 0x3107f000);
    qtest_writel(q, 0x31000004, 0x31000201);
    qtest_memwrite(q, 0x31000200, code, sizeof(code));
    qtest_system_reset(q);
    qtest_qmp_assert_success(q, "{'execute':'cont'}");
    /* The empty ROM descriptor fails; no CPU instruction may run. */
    deadline = g_get_monotonic_time() + 100 * G_TIME_SPAN_MILLISECOND;
    while (g_get_monotonic_time() < deadline) {
        g_assert_cmphex(qtest_readl(q, COMPLETE), ==, 0);
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(q, 0x50003004) & 0x20000, ==, 0x20000);
    g_assert_cmphex(qtest_readl(q, SYSCTRL + 0x120) & 1, ==, 1);
    /* An explicit debugger release remains possible after diagnosing error. */
    qtest_writel(q, SYSCTRL + 0x120, 0xe);
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (qtest_readl(q, COMPLETE) != DONE &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    qtest_qmp_assert_success(q, "{'execute':'stop'}");
    g_assert_cmphex(qtest_readl(q, COMPLETE), ==, DONE);
    g_assert_cmphex(qtest_readl(q, COMPLETE + 4), ==, 0x3107f000);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-rse-bootctrl/sysctrl", sysctrl);
    qtest_add_func("zena-rse-bootctrl/sam-four-counters", sam_four_counters);
    qtest_add_func("zena-rse-bootctrl/dma-cpu-hold", dma_cpu_hold);
    qtest_add_func("zena-rse-bootctrl/watchdog-reset-sources",
                   watchdog_reset_sources);
    qtest_add_func("zena-rse-bootctrl/otp-lifecycle", otp_lifecycle);
    qtest_add_func("zena-rse-bootctrl/otp-key-counts", otp_key_counts);
    qtest_add_func("zena-rse-bootctrl/integration", integration);
    qtest_add_func("zena-rse-bootctrl/integration-sysctrl",
                   integration_sysctrl);
    qtest_add_func("zena-rse-bootctrl/provisioning-reset", provisioning_reset);
    qtest_add_func("zena-rse-bootctrl/software-cold-reset", software_cold_reset);
    qtest_add_func("zena-rse-bootctrl/otp-output", otp_output);
    qtest_add_func("zena-rse-bootctrl/sam-integrity", sam_integrity);
    qtest_add_func("zena-rse-bootctrl/cpu-locks", cpu_locks);
    qtest_add_func("zena-rse-bootctrl/unprivileged-lock-fault",
                   unprivileged_lock_fault);
    qtest_add_func("zena-rse-bootctrl/cold-reset-vector", cold_reset_vector);
    qtest_add_func("zena-rse-bootctrl/subpage-fetch", subpage_fetch);
    return g_test_run();
}
