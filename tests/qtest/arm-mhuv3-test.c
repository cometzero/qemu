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

static void fast_disabled(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults");
    static const unsigned registers[] = { 0x40, 0x140, 0x144, 0x470, 0x480,
                                          0x3000, 0x3ffc };

    g_assert_cmphex(qtest_readl(q, AP_RX + 0x10), ==, 1);
    for (unsigned i = 0; i < ARRAY_SIZE(registers); i++) {
        qtest_writel(q, AP_TX + registers[i], UINT32_MAX);
        qtest_writel(q, AP_RX + registers[i], UINT32_MAX);
        g_assert_cmphex(qtest_readl(q, AP_TX + registers[i]), ==, 0);
        g_assert_cmphex(qtest_readl(q, AP_RX + registers[i]), ==, 0);
    }
    qtest_quit(q);
}

static void fast_transmit(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
                              "-global arm-mhuv3.num-fast-channels=1024");
    static const unsigned channels[] = { 0, 31, 32, 1023 };
    uint32_t config = (32U << 21) | (31U << 16) | (31U << 11) | 1023;

    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x10), ==, 0x101);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x40), ==, config);
    g_assert_cmphex(si_read(q, SI_RX + 0x40), ==, config | (1U << 10));
    g_assert_cmphex(si_read(q, SI_RX + 0x140), ==, 4);
    g_assert_cmphex(si_read(q, SI_RX + 0x144), ==, UINT32_MAX);
    for (unsigned i = 0; i < ARRAY_SIZE(channels); i++) {
        unsigned ch = channels[i];

        qtest_writel(q, AP_TX + 0x3000 + ch * 4, 0x1000 + ch);
        qtest_writel(q, AP_TX + 0x3000 + ch * 4, 0x2000 + ch);
        g_assert_cmphex(qtest_readl(q, AP_TX + 0x3000 + ch * 4), ==,
                        0x2000 + ch);
    }
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_cmphex(si_read(q, SI_RX + 0x470), ==, 0x80000003);
    g_assert_cmphex(si_read(q, SI_RX + 0x480), ==, 0x80000001);
    g_assert_cmphex(si_read(q, SI_RX + 0x484), ==, 1);
    g_assert_cmphex(si_read(q, SI_RX + 0x4fc), ==, 0x80000000);
    for (unsigned i = 0; i < ARRAY_SIZE(channels); i++) {
        unsigned ch = channels[i];

        g_assert_cmphex(si_read(q, SI_RX + 0x3000 + ch * 4), ==,
                        0x2000 + ch);
        g_assert_cmphex(si_read(q, SI_RX + 0x480 + (ch / 32) * 4) &
                        (1U << (ch % 32)), ==, 0);
    }
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(si_read(q, SI_RX + 0x470), ==, 0);
    qtest_writel(q, AP_TX + 0x3000, 0x12345678);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(si_read(q, SI_RX + 0x470), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x3000), ==, 0);
    qtest_quit(q);
}

static void fast_receive(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=65 "
        "-device loader,id=fc0,addr=0x38003000,data=0xaa,data-len=4,cpu-num=4 "
        "-device loader,id=fc32,addr=0x38003080,data=0xbb,data-len=4,cpu-num=4 "
        "-device loader,id=fc64,addr=0x38003100,data=0xcc,data-len=4,cpu-num=4");
    static const char *loaders[] = { "fc0", "fc32", "fc64" };

    qtest_irq_intercept_out_named(q, "/machine/si-to-ap", "sysbus-irq");
    for (unsigned i = 0; i < ARRAY_SIZE(loaders); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                               loaders[i]);
        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x40), ==,
                    (32U << 21) | (31U << 16) | (2U << 11) | (1U << 10) | 64);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x144), ==, 7);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 7);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_writel(q, AP_RX + 0x470, UINT32_MAX);
    qtest_writel(q, AP_RX + 0x480, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 7);

    qtest_writel(q, AP_RX + 0x140, 0);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x480), ==, 1);
    qtest_writel(q, AP_RX + 0x144, 2);
    qtest_writel(q, AP_RX + 0x140, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x140), ==, 4);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 2);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3080), ==, 0xbb);
    g_assert_false(qtest_get_irq(q, 1));

    /* Receiver writes update local payload without a transfer or sender ACK. */
    qtest_writel(q, AP_RX + 0x3080, 0xdd);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3080), ==, 0xdd);
    g_assert_cmphex(si_read(q, SI_TX + 0x3080), ==, 0xbb);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, AP_RX + 0x3000, 0xee);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x480), ==, 1);
    qtest_writel(q, AP_RX + 0x144, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x144), ==, 7);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 5);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3000), ==, 0xee);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3100), ==, 0xcc);
    g_assert_false(qtest_get_irq(q, 1));

    /* The incomplete final group has only one implemented payload. */
    qtest_writel(q, AP_RX + 0x3104, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3104), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x488), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x48c), ==, 0);
    qtest_quit(q);
}

static void fast_group_interrupts(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=1024 "
        "-device loader,id=fc,addr=0x38003ffc,data=1,data-len=4,cpu-num=4");

    qtest_irq_intercept_out_named(q, "/machine/si-to-ap", "fast-irq");
    qtest_qom_set_bool(q, "/machine/peripheral/fc", "realized", false);
    qtest_qom_set_bool(q, "/machine/peripheral/fc", "realized", true);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_true(qtest_get_irq(q, 31));
    g_assert_false(qtest_get_irq(q, 0));
    qtest_writel(q, AP_RX + 0x144, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 0);
    g_assert_true(qtest_get_irq(q, 31));
    qtest_writel(q, AP_RX + 0x140, 0);
    g_assert_false(qtest_get_irq(q, 31));
    qtest_writel(q, AP_RX + 0x140, 4);
    g_assert_true(qtest_get_irq(q, 31));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3ffc), ==, 1);
    g_assert_false(qtest_get_irq(q, 31));
    qtest_quit(q);
}

static void loader_reset_after_devices(QTestState *q, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);

    qtest_qom_set_bool(q, path, "realized", false);
    qtest_qom_set_bool(q, path, "realized", true);
}

static void fifo_transmit(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fifo-channels=2 "
        "-global arm-mhuv3.fifo-depth=8 "
        "-device loader,id=ra,addr=0x38042020,data=5,data-len=4,cpu-num=4");

    loader_reset_after_devices(q, "ra");
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x10), ==, 0x11);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x30), ==, 0x70401);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2024), ==, 8);
    qtest_writel(q, AP_TX + 0x2018, 7); /* ACK, low/high tidemark interrupts. */
    qtest_writel(q, AP_TX + 0x2008, 7); /* One transfer, request ACK. */
    qtest_writel(q, AP_TX + 0x2000, 0x44332211);
    qtest_writel(q, AP_TX + 0x2004, 0x88776655);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2024), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x2024), ==, 8);
    g_assert_true(qtest_get_irq(q, 0)); /* Crossed high tide at 4 bytes. */
    g_assert_true(qtest_get_irq(q, 1)); /* EOT + ACK received. */
    qtest_writel(q, AP_TX + 0x2000, 0xffffffff); /* Full: atomic push fails. */
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2000), ==, 0x80000000);
    g_assert_cmphex(si_read(q, SI_RX + 0x2000), ==, 0x44332211);
    g_assert_cmphex(si_read(q, SI_RX + 0x2008), ==, 0x00806445);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2028), ==, 1);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2028), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x2000), ==, 0x88776655);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2010) & 7, ==, 7);
    qtest_writel(q, AP_TX + 0x2014, 7);
    g_assert_false(qtest_get_irq(q, 0));

    /* Partial delineation tracks the next SOT from the preceding EOT. */
    qtest_writel(q, AP_TX + 0x2020, 5);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2008), ==, 3);
    qtest_writel(q, AP_TX + 0x2008, 1);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2008), ==, 3);
    qtest_writel(q, AP_TX + 0x2000, 0xaabbccdd);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2008), ==, 1);
    qtest_writel(q, AP_TX + 0x2008, 5);
    qtest_writel(q, AP_TX + 0x2000, 0x12345678);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2008), ==, 3);

    qtest_writel(q, AP_TX + 0x2020, 0x80000005);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2024), ==, 0x80000008);
    g_assert_cmphex(si_read(q, SI_RX + 0x2024), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x2010), ==, 0x80000000);
    qtest_writel(q, AP_TX + 0x2020, 5);
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2024), ==, 8);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x2008), ==, 2);
    qtest_quit(q);
}

static void fifo_receive(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fifo-channels=1 "
        "-global arm-mhuv3.fifo-depth=16 "
        "-global arm-mhuv3.fifo-64bit=on "
        "-device loader,id=fl,addr=0x38002008,data=7,data-len=4,cpu-num=4 "
        "-device loader,id=d0,addr=0x38002000,data=0x44332211,data-len=4,cpu-num=4 "
        "-device loader,id=d1,addr=0x38002000,data=0x88776655,data-len=4,cpu-num=4 "
        "-device loader,id=d2,addr=0x38002000,data=0xabcdef01,data-len=4,cpu-num=4");
    static const char *ids[] = { "fl", "d0", "d1", "d2" };

    for (unsigned i = 0; i < ARRAY_SIZE(ids); i++) {
        loader_reset_after_devices(q, ids[i]);
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_irq_intercept_out_named(q, "/machine/si-to-ap", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 12);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2000), ==, 0x44332211);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 12); /* Peek. */
    qtest_writel(q, AP_RX + 0x2028, 0); /* Unsupported pop count: no-op. */
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 12);
    qtest_writel(q, AP_RX + 0x2028, 3);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 8);
    g_assert_cmphex(si_read(q, SI_TX + 0x2028), ==, 1);
    qtest_writel(q, AP_RX + 0x2020, 13); /* RA_EN + FTAB. */
    g_assert_cmphex(qtest_readq(q, AP_RX + 0x2000), ==, 0x88776655);
    g_assert_cmphex(qtest_readq(q, AP_RX + 0x2008), ==,
                    UINT64_C(0x0080000000006445));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 4);
    qtest_writel(q, AP_RX + 0x2020, 7); /* Read ACK, most significant first. */
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2000), ==, 0x01efcdab);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2008), ==, 0x5446);
    g_assert_cmphex(si_read(q, SI_TX + 0x2028), ==, 2);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x2024), ==, 0);
    qtest_quit(q);
}

static void fast_wide(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=512 "
        "-global arm-mhuv3.fast-channel-width=64");

    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x40), ==,
                    (64U << 21) | (31U << 16) | (15U << 11) | 511);
    qtest_writeq(q, AP_TX + 0x3ff8, UINT64_C(0x123456789abcdef0));
    g_assert_cmphex(qtest_readq(q, AP_TX + 0x3ff8), ==,
                    UINT64_C(0x123456789abcdef0));
    g_assert_cmphex(si_read(q, SI_RX + 0x4bc), ==, 0x80000000);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(si_read(q, SI_RX + 0x3ff8), ==, 0x9abcdef0);
    g_assert_cmphex(si_read(q, SI_RX + 0x3ffc), ==, 0x12345678);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/arm-mhuv3/transmit", tx);
    qtest_add_func("/arm-mhuv3/receive-mask-ack", rx);
    qtest_add_func("/arm-mhuv3/high-channels", high_channels);
    qtest_add_func("/arm-mhuv3/fast-disabled", fast_disabled);
    qtest_add_func("/arm-mhuv3/fast-transmit", fast_transmit);
    qtest_add_func("/arm-mhuv3/fast-receive", fast_receive);
    qtest_add_func("/arm-mhuv3/fast-group-interrupts", fast_group_interrupts);
    qtest_add_func("/arm-mhuv3/fifo-transmit", fifo_transmit);
    qtest_add_func("/arm-mhuv3/fifo-receive", fifo_receive);
    qtest_add_func("/arm-mhuv3/fast-wide", fast_wide);
    return g_test_run();
}
