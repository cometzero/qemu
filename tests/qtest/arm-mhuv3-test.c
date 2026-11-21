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

/* Exercise group boundaries independently of the payload word width. */
static void fast_topology(gconstpointer opaque)
{
    unsigned flags = GPOINTER_TO_UINT(opaque);
    bool group_irqs = flags & 1;
    bool named_irqs = flags & 2;
    g_autofree char *args = g_strdup_printf(
        "-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=5 "
        "-global arm-mhuv3.fast-channels-per-group=2 "
        "-global arm-mhuv3.fast-group-interrupts=%s "
        "-device loader,id=fc1,addr=0x38003004,data=0x11,data-len=4,cpu-num=4 "
        "-device loader,id=fc2,addr=0x38003008,data=0x22,data-len=4,cpu-num=4 "
        "-device loader,id=fc4,addr=0x38003010,data=0x44,data-len=4,cpu-num=4",
        group_irqs ? "on" : "off");
    QTestState *q = qtest_init(args);
    static const char *ids[] = { "fc1", "fc2", "fc4" };
    uint32_t config = (32U << 21) | (1U << 16) | (2U << 11) | 4;

    qtest_irq_intercept_out_named(q, "/machine/si-to-ap",
                                  named_irqs ? "fast-irq" : "sysbus-irq");
    for (unsigned i = 0; i < ARRAY_SIZE(ids); i++) {
        loader_reset_after_devices(q, ids[i]);
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x40), ==,
                    config | (group_irqs ? 1U << 10 : 0));
    g_assert_cmphex(si_read(q, SI_TX + 0x40), ==, config);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x144), ==, group_irqs ? 7 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, group_irqs ? 7 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x480), ==, group_irqs ? 2 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x484), ==, group_irqs ? 1 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x488), ==, group_irqs ? 1 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x48c), ==, 0);
    if (named_irqs) {
        for (unsigned i = 0; i < 32; i++) {
            g_assert_cmpint(qtest_get_irq(q, i), ==, group_irqs && i < 3);
        }
    } else {
        g_assert_cmpint(qtest_get_irq(q, 1), ==, group_irqs);
        g_assert_false(qtest_get_irq(q, 0));
    }

    /* Group masks affect the combined output, never the named outputs. */
    qtest_writel(q, AP_RX + 0x144, 0);
    g_assert_cmpint(qtest_get_irq(q, 1), ==,
                    named_irqs && group_irqs);
    qtest_writel(q, AP_RX + 0x140, 0);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, AP_RX + 0x144, UINT32_MAX);
    qtest_writel(q, AP_RX + 0x140, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x140), ==, 4);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x144), ==, group_irqs ? 7 : 0);
    g_assert_cmpint(qtest_get_irq(q, 1), ==, group_irqs);

    /* Status is read-only; only payload reads acknowledge transfers. */
    qtest_writel(q, AP_RX + 0x480, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3004), ==, 0x11);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x480), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, group_irqs ? 6 : 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3008), ==, 0x22);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3010), ==, 0x44);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_writel(q, AP_RX + 0x3014, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3014), ==, 0);

    /* Reload pending transfers before checking that reset clears them. */
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_cmpint(qtest_get_irq(q, 1), ==, group_irqs);

    /* Remove the transfer-on-reset fixture to check reset clears pending. */
    for (unsigned i = 0; i < ARRAY_SIZE(ids); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", ids[i]);

        qtest_qom_set_bool(q, path, "realized", false);
    }
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3004), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 0);
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x144), ==, group_irqs ? 7 : 0);
    qtest_quit(q);
}

static void fast_single_channel(void)
{
    QTestState *q = qtest_init("-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=1 "
        "-global arm-mhuv3.fast-channels-per-group=1 "
        "-global arm-mhuv3.fast-group-interrupts=off");

    qtest_irq_intercept_out_named(q, "/machine/ap-to-si", "sysbus-irq");
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x40), ==, 32U << 21);
    g_assert_cmphex(si_read(q, SI_RX + 0x40), ==, 32U << 21);
    qtest_writel(q, AP_TX + 0x3004, 0xdeadbeef);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_TX + 0x3004), ==, 0);
    qtest_writel(q, AP_TX + 0x3000, 0x12345678);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_cmphex(si_read(q, SI_RX + 0x144), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x470), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x480), ==, 0);
    g_assert_cmphex(si_read(q, SI_RX + 0x3000), ==, 0x12345678);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_quit(q);
}

/* Individual transfer outputs exist independently of optional group IRQs. */
static void fast_individual_interrupts(gconstpointer opaque)
{
    unsigned flags = GPOINTER_TO_UINT(opaque);
    bool groups = flags & 1;
    unsigned width = flags & 2 ? 64 : 32;
    unsigned stride = width / 8;
    g_autofree char *args = g_strdup_printf(
        "-M zena-css-full -smp 10 -nodefaults "
        "-global arm-mhuv3.num-fast-channels=5 "
        "-global arm-mhuv3.fast-channels-per-group=2 "
        "-global arm-mhuv3.fast-channel-width=%u "
        "-global arm-mhuv3.fast-group-interrupts=%s "
        "-device loader,id=fc,addr=0x%x,data=0x1234,data-len=4,cpu-num=4 "
        "-device loader,id=fc4,addr=0x%x,data=0x5678,data-len=4,cpu-num=4",
        width, groups ? "on" : "off", SI_TX + 0x3000 + stride,
        SI_TX + 0x3000 + 4 * stride);
    QTestState *q = qtest_init(args);

    qtest_irq_intercept_out_named(q, "/machine/si-to-ap", "fast-channel-irq");
    loader_reset_after_devices(q, "fc");
    loader_reset_after_devices(q, "fc4");
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    for (unsigned i = 0; i < 5; i++) {
        g_assert_cmpint(qtest_get_irq(q, i), ==, i == 1 || i == 4);
    }
    qtest_writel(q, AP_RX + 0x144, 0);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x470), ==, 0);
    qtest_writel(q, AP_RX + 0x140, 0);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_false(qtest_get_irq(q, 4));
    qtest_writel(q, AP_RX + 0x140, 4);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 4));
    /* A postbox read cannot acknowledge the receiver's transfer. */
    g_assert_cmphex(si_read(q, SI_TX + 0x3000 + stride), ==, 0x1234);
    g_assert_true(qtest_get_irq(q, 1));
    g_assert_cmphex(qtest_readl(q, AP_RX + 0x3000 + stride), ==, 0x1234);
    g_assert_false(qtest_get_irq(q, 1));
    g_assert_true(qtest_get_irq(q, 4));
    qtest_writel(q, AP_RX + 0x3000 + stride, 0xabcd);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_qom_set_bool(q, "/machine/peripheral/fc", "realized", false);
    qtest_qom_set_bool(q, "/machine/peripheral/fc4", "realized", false);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    for (unsigned i = 0; i < 5; i++) {
        g_assert_false(qtest_get_irq(q, i));
    }
    qtest_quit(q);
}

static void fast_invalid_topology(gconstpointer opaque)
{
    const char *properties = opaque;
    g_autofree char *args = g_strdup_printf(
        "-M zena-css-full -smp 10 -nodefaults %s", properties);
    QTestState *q = qtest_init_ext("QTEST_QEMU_BINARY", args, NULL, false);

    qtest_set_expected_status(q, 1);
    qtest_wait_qemu(q);
    qtest_quit(q);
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
    qtest_add_data_func("/arm-mhuv3/fast-individual/no-group-32",
                        GUINT_TO_POINTER(0), fast_individual_interrupts);
    qtest_add_data_func("/arm-mhuv3/fast-individual/group-32",
                        GUINT_TO_POINTER(1), fast_individual_interrupts);
    qtest_add_data_func("/arm-mhuv3/fast-individual/no-group-64",
                        GUINT_TO_POINTER(2), fast_individual_interrupts);
    qtest_add_data_func("/arm-mhuv3/fast-individual/group-64",
                        GUINT_TO_POINTER(3), fast_individual_interrupts);
    qtest_add_func("/arm-mhuv3/fast-topology/single-channel",
                   fast_single_channel);
    qtest_add_data_func("/arm-mhuv3/fast-topology/combined-absent",
                        GUINT_TO_POINTER(0), fast_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/combined-mask",
                        GUINT_TO_POINTER(1), fast_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/group-absent",
                        GUINT_TO_POINTER(2), fast_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/group-present",
                        GUINT_TO_POINTER(3), fast_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/zero-per-group",
                        "-global arm-mhuv3.fast-channels-per-group=0",
                        fast_invalid_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/too-many-per-group",
                        "-global arm-mhuv3.fast-channels-per-group=33",
                        fast_invalid_topology);
    qtest_add_data_func("/arm-mhuv3/fast-topology/too-many-groups",
                        "-global arm-mhuv3.fast-channels-per-group=1 "
                        "-global arm-mhuv3.num-fast-channels=33",
                        fast_invalid_topology);
    return g_test_run();
}
