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
        g_assert_cmpuint(!!(typer & (1U << 4)), ==, i == nap - 1);
    }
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
    { "rom-boot", "-M", "zena-css-full,boot-mode=rse-rom",
      "RSE ROM boot chain is unsupported" },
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
