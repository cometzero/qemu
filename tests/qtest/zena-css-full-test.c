/*
 * Zena CSS multi-domain topology and CLI contracts.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

static uint64_t get_uint(QTestState *qts, const char *path,
                         const char *property)
{
    QDict *reply = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                            "'path':%s,'property':%s}}", path, property);
    uint64_t value = qdict_get_int(reply, "return");

    qobject_unref(reply);
    return value;
}

static void test_topology(gconstpointer opaque)
{
    unsigned ncpu = GPOINTER_TO_UINT(opaque);
    unsigned nap = ncpu - 6;
    QTestState *qts = qtest_initf("-M zena-css-full -smp %u -nodefaults", ncpu);
    QDict *reply = qtest_qmp(qts, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    uint32_t seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, ncpu);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        const char *path = qdict_get_str(cpu, "qom-path");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        unsigned cluster, core;
        QDict *mt = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                              "'path':%s,'property':'mp-is-mt'}}", path);

        g_assert_cmpint(qdict_get_bool(mt, "return"), ==, i < nap);
        qobject_unref(mt);

        g_assert_cmpuint(i, <, ncpu);
        g_assert_cmphex(seen & (1U << i), ==, 0);
        seen |= 1U << i;
        if (i < nap) {
            cluster = i / 4;
            core = i % 4;
            g_assert_true(g_str_has_prefix(path, "/machine/ap/cluster"));
            g_assert_cmphex(get_uint(qts, path, "mp-affinity"), ==,
                            (cluster << 16) | (core << 8));
        } else if (i < nap + 5) {
            unsigned si = i - nap;

            cluster = nap / 4 + (si != 0);
            core = si ? si - 1 : 0;
            g_assert_true(g_str_has_prefix(path, "/machine/si/cluster"));
            g_assert_cmphex(get_uint(qts, path, "mp-affinity"), ==,
                            si ? 0x10000 + (core << 8) : 0);
        } else {
            cluster = nap / 4 + 2;
            core = 0;
            g_assert_true(g_str_has_prefix(path, "/machine/rse/cluster/"));
            g_assert_cmphex(get_uint(qts, path, "init-svtor"), ==, 0x31000000);
        }
        g_assert_cmpuint(qdict_get_int(props, "cluster-id"), ==, cluster);
        g_assert_cmpuint(qdict_get_int(props, "core-id"), ==, core);
    }
    g_assert_cmphex(seen, ==, (1U << ncpu) - 1);
    qobject_unref(reply);

    g_assert_cmpuint(get_uint(qts, "/machine/ap/gic", "first-cpu-index"),
                     ==, 0);
    g_assert_cmpuint(get_uint(qts, "/machine/ap/gic", "num-cpu"), ==, nap);
    g_assert_cmpuint(get_uint(qts, "/machine/si/gic", "first-cpu-index"), ==,
                     nap);
    g_assert_cmpuint(get_uint(qts, "/machine/si/gic", "num-cpu"), ==, 5);

    /* The AP sees its RoS devices, not the overlapping SI GIC or RSE TCM. */
    g_assert_cmphex(qtest_readl(qts, 0x30020000), ==, 0x74726976);
    g_assert_cmphex(qtest_readl(qts, 0x300d0fe0), ==, 0x31);
    qtest_writeq(qts, 0x80000000, UINT64_C(0x0123456789abcdef));
    g_assert_cmphex(qtest_readq(qts, 0x80000000), ==,
                    UINT64_C(0x0123456789abcdef));
    for (unsigned i = 0; i < nap; i++) {
        uint64_t typer = qtest_readq(qts, 0x20880008 + i * 0x40000);

        g_assert_cmphex(typer >> 32, ==, ((i / 4) << 16) | ((i % 4) << 8));
        g_assert_cmpuint(!!(typer & (1U << 4)), ==, 1);
        g_assert_cmpuint(!!(qtest_readq(qts, 0x20080008 + i * 0x40000) &
                            (1U << 4)), ==, i == nap - 1);
    }
    qtest_quit(qts);
}

static void test_rom_watchdog(void)
{
    QTestState *qts = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");
    const uint64_t refresh = 0x1a420000, control = 0x1a430000;

    g_assert_cmpuint(get_uint(qts, "/machine/ap-watchdog", "clock-frequency"),
                     ==, 125000000);
    g_assert_cmphex(qtest_readl(qts, refresh + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, control + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, refresh), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);

    /* 125 ticks at 125 MHz is a 1 us first-stage timeout. */
    qtest_writel(qts, control + 8, 125);
    qtest_writel(qts, control, 1);
    qtest_clock_step(qts, 600);
    qtest_writel(qts, refresh, 0);
    qtest_clock_step(qts, 999);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, control), ==, 3);
    /* SPI50 is architectural INTID82, bit18 of GICD_ISPENDR2. */
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 18), ==, 1U << 18);
    /* The native watchdog progresses even while the SMD counter is stopped. */
    g_assert_cmpuint(qtest_readq(qts, UINT64_C(0x20000d0110000)), ==, 0);
    qtest_writel(qts, control, 0);
    qtest_writel(qts, 0x20000288, 1U << 18);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 18), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);

    /* Intercept only after checking the real GIC route above. */
    qtest_irq_intercept_out_named(qts, "/machine/ap-watchdog", "sysbus-irq");
    qtest_writel(qts, control, 1);
    qtest_clock_step(qts, 1000);
    g_assert_true(qtest_get_irq(qts, 0));
    qtest_writel(qts, refresh, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_clock_step(qts, 999);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_clock_step(qts, 1);
    g_assert_true(qtest_get_irq(qts, 0));
    qtest_system_reset(qts);
    g_assert_false(qtest_get_irq(qts, 0));
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control + 8), ==, 0);
    qtest_clock_step(qts, 2000);
    g_assert_false(qtest_get_irq(qts, 0));
    qtest_quit(qts);
}

static void test_rom_topology(void)
{
    QTestState *qts = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");
    QDict *reply = qtest_qmp(qts, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;

    g_assert_cmpuint(qlist_size(cpus), ==, 10);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        unsigned i = qdict_get_int(cpu, "cpu-index");
        const char *path = qdict_get_str(cpu, "qom-path");
        QDict *prop = qtest_qmp(qts, "{'execute':'qom-get','arguments':{"
                               "'path':%s,'property':'start-powered-off'}}",
                               path);

        g_assert_cmpint(qdict_get_bool(prop, "return"), ==, i != 9);
        qobject_unref(prop);
        if (i == 9) {
            g_assert_cmphex(get_uint(qts, path, "init-svtor"), ==, 0x11000000);
        }
    }
    qobject_unref(reply);
    /* Unchanged reference HW_CONFIG probes all six FVP transports. */
    for (unsigned slot = 2; slot <= 8; slot++) {
        uint64_t base = 0x30000000 + slot * 0x10000;

        if (slot == 7) {
            continue;
        }
        g_assert_cmphex(qtest_readl(qts, base), ==, 0x74726976);
        g_assert_cmpuint(qtest_readl(qts, base + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(qts, base + 8), ==, 0);
    }
    /* Reference DT maps each OS-view RD as a separate 256 KiB region. */
    for (unsigned i = 0; i < 4; i++) {
        uint64_t typer = qtest_readq(qts, 0x20880008 + i * 0x40000);

        g_assert_cmphex(typer >> 32, ==, i << 8);
        g_assert_cmphex(typer & 0x10, ==, 0x10);
    }
    /* ROM backing covers reference SRAM, both DRAM banks and full NOR. */
    qtest_writel(qts, 0x82000, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0x82000), ==, 0x12345678);
    qtest_writeq(qts, 0x20000000000ULL, 0xabcdef);
    g_assert_cmphex(qtest_readq(qts, 0x20000000000ULL), ==, 0xabcdef);
    g_assert_cmphex(qtest_readl(qts, 0x3ffc0000), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(qts, 0x32030000), ==, 31);
    g_assert_cmphex(qtest_readl(qts, 0x32030004), ==, 223);
    qtest_writel(qts, 0x32030000, 0);
    g_assert_cmphex(qtest_readl(qts, 0x32030000), ==, 31);
    g_assert_cmphex(qtest_readl(qts, 0x1a4a0040), ==, 0x47773c);
    for (unsigned page = 0; page < 16; page++) {
        g_assert_cmphex(qtest_readl(qts, 0x1a400fe0 + page * 0x1000), ==, 0x11);
        g_assert_cmphex(qtest_readl(qts, 0x1a410fe0 + page * 0x1000), ==, 0x11);
        g_assert_cmphex(qtest_readl(qts, 0x300d0fe0 + page * 0x1000), ==, 0x31);
    }
    qtest_writel(qts, 0x1a41f024, 0x1234);
    g_assert_cmphex(qtest_readl(qts, 0x1a410024), ==, 0x1234);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, 0x1a41f024), ==, 0);
    g_assert_cmphex(get_uint(qts, "/machine/rse/bootctrl", "lifecycle-state"),
                    ==, 0xcccc3c3c);
    qtest_quit(qts);
}

typedef struct InvalidArgs {
    const char *name;
    const char *option;
    const char *value;
    const char *message;
} InvalidArgs;

static const InvalidArgs invalid_args[] = {
    { "ap-only-count", "-smp", "4", "10 or 22 total CPUs" },
    { "other-count", "-smp", "16", "10 or 22 total CPUs" },
    { "count-overflow", "-smp", "4294967306", "10 or 22 total CPUs" },
    { "hotplug", "-smp", "10,maxcpus=22", "without CPU hotplug" },
    { "symmetric-topology", "-smp", "10,cores=10", "without symmetric" },
    { "ram", "-m", "1G", "2 GiB AP RAM" },
    { "boot-mode", "-M", "zena-css-full,boot-mode=invalid",
      "integrated-runtime or rse-rom" },
    { "firmware", "-bios", "unused.bin", "-bios/-dtb are unsupported" },
};

static void test_invalid(gconstpointer opaque)
{
    const InvalidArgs *args = opaque;
    const char *argv[] = {
        qtest_qemu_binary(NULL), "-M", "zena-css-full", "-accel", "qtest",
        "-display", "none", "-nodefaults", "-monitor", "none",
        args->option, args->value, NULL,
    };
    g_autofree char *err = NULL;
    g_autoptr(GError) error = NULL;
    int status;

    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL,
                              G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                              NULL, &err, &status, &error));
    g_assert_no_error(error);
    g_assert_false(g_spawn_check_exit_status(status, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 1);
    g_assert_nonnull(strstr(err, args->message));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-css-full/rom-topology", test_rom_topology);
    qtest_add_func("zena-css-full/rom-watchdog", test_rom_watchdog);
    qtest_add_data_func("zena-css-full/ap4", GUINT_TO_POINTER(10),
                        test_topology);
    qtest_add_data_func("zena-css-full/ap16", GUINT_TO_POINTER(22),
                        test_topology);
    for (unsigned i = 0; i < ARRAY_SIZE(invalid_args); i++) {
        g_autofree char *name = g_strdup_printf("zena-css-full/reject/%s",
                                                invalid_args[i].name);

        qtest_add_data_func(name, &invalid_args[i], test_invalid);
    }
    return g_test_run();
}
