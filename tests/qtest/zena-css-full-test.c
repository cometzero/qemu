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

    /* Direct boot retains the firmware-equivalent GIC and RN344 setup. */
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x37);
    g_assert_cmphex(qtest_readl(qts, 0x2000f608), ==, 0x55555555);
    g_assert_cmphex(qtest_readq(qts, 0x10ae01100ULL) & 3, ==, 3);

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

/* Debug accesses use unspecified attributes, not CPU security transactions. */
static void test_ap_sbist(gconstpointer opaque)
{
    unsigned ncpu = GPOINTER_TO_UINT(opaque);
    unsigned nap = ncpu - 6;
    QTestState *q = qtest_initf("-M zena-css-full,boot-mode=rse-rom "
                               "-smp %u -nodefaults", ncpu);

    for (unsigned i = 0; i < nap; i++) {
        uint64_t base = UINT64_C(0x140100000) + (i / 4) * 0x4000000 +
                        (i % 4) * 0x10000;

        /* FVP cold-reset values; only the five observed 64-bit words exist. */
        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
        g_assert_cmphex(qtest_readq(q, base + 8), ==, 0);
        g_assert_cmphex(qtest_readq(q, base + 16), ==, 0);
        g_assert_cmphex(qtest_readq(q, base + 24), ==, 0x41000000);
        g_assert_cmphex(qtest_readq(q, base + 32), ==, 0);

        /* Narrow, unaligned and unsupported commands cannot arm a fault. */
        qtest_writel(q, base, 4);
        qtest_writeq(q, base + 1, 4);
        qtest_writeq(q, base, 1);
        qtest_writeq(q, base + 8, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
        g_assert_cmphex(qtest_readq(q, base + 8), ==, 0);

        qtest_writeq(q, base, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
        qtest_writeq(q, base, 4);
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
        qtest_writeq(q, base, 0); /* No invented clear operation. */
        g_assert_cmphex(qtest_readq(q, base), ==, 4);
    }
    qtest_system_reset(q);
    for (unsigned i = 0; i < nap; i++) {
        uint64_t base = UINT64_C(0x140100000) + (i / 4) * 0x4000000 +
                        (i % 4) * 0x10000;

        g_assert_cmphex(qtest_readq(q, base), ==, UINT64_C(160) << 32);
    }
    qtest_quit(q);
}

/* HMP selects a CPU address space; these are debug, not security accesses. */
static uint32_t cpu_read(QTestState *q, unsigned cpu, uint64_t addr)
{
    g_autofree char *command = g_strdup_printf("xp /1wx 0x%" PRIx64, addr);
    QDict *reply = qtest_qmp(q,
        "{'execute':'human-monitor-command','arguments':{"
        "'command-line':%s,'cpu-index':%u}}", command, cpu);
    const char *text = qdict_get_str(reply, "return");
    const char *value = strchr(text, ':');
    uint32_t result;

    g_assert_nonnull(value);
    g_assert_null(strstr(value, "Cannot"));
    result = g_ascii_strtoull(value + 1, NULL, 0);
    qobject_unref(reply);
    return result;
}

static uint32_t si_read(QTestState *q, uint64_t addr)
{
    return cpu_read(q, 4, addr);
}

static void ap_fmu_write(QTestState *q, unsigned offset, uint32_t value)
{
    const uint64_t base = UINT64_C(0x20000d2500000);

    qtest_writel(q, base + 0xf20, 0xbe);
    qtest_writel(q, base + offset, value);
}

/* FMU1 ERR<n>IMPDEF[23:16] counts rising edges on this record input. */
static unsigned fmu1_event_count(QTestState *q, unsigned record)
{
    return (si_read(q, 0x2a528000 + 8 * record) >> 16) & 0xff;
}

static void test_ap_gic_fmu(void)
{
    const uint64_t base = UINT64_C(0x20000d2500000);
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                              "-smp 10 -nodefaults");

    g_assert_cmphex(qtest_readl(q, base + 0xe10), ==, 0x49a0043b);
    g_assert_cmphex(qtest_readl(q, base + 0xfc8), ==, 12);
    for (unsigned n = 0; n < 12; n++) {
        g_assert_cmphex(qtest_readl(q, base + n * 64), ==,
                        n & 1 ? 0x22 : 0x800002);
        g_assert_cmphex(qtest_readl(q, base + n * 64 + 4), ==, 0);
    }
    for (unsigned irq = 0; irq < 2; irq++) {
        unsigned status = irq * 64 + 0x10;
        unsigned parent = 78 - irq;

        /* Explicit SMCR avoids relying on FVP's different SM24 default. */
        ap_fmu_write(q, 0xf08, 0x100 | !irq);
        ap_fmu_write(q, 0xf04, 0x100);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0);
        ap_fmu_write(q, irq * 64 + 8, irq ? 7 : 0x2003);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 1);
        g_assert_cmpuint(fmu1_event_count(q, 155 - parent), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0x60001001);
        g_assert_cmphex(si_read(q, 0x2a520010 + (155 - parent) * 64), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a510050), ==, 0x60001001);
        /* Both inputs are NC at FMU1; GICT's independent RAS SPIs stay low. */
        g_assert_cmphex(si_read(q, 0x30000210) & 3, ==, 2);
        g_assert_cmphex(si_read(q, 0x30000228) & (3U << 28), ==, 0);
        ap_fmu_write(q, irq * 64 + 8, 3);
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 1);
        ap_fmu_write(q, status, 0x60000000);
        g_assert_cmphex(qtest_readl(q, base + status), ==, 1);
        ap_fmu_write(q, irq * 64 + 8, irq ? 7 : 0x2003);
        ap_fmu_write(q, 0xf04, 0x100);
        /* The second rising edge requires the previous level to clear. */
        g_assert_cmpuint(fmu1_event_count(q, parent), ==, 2);
        qtest_system_reset(q);
        g_assert_cmpuint(fmu1_event_count(q, 78), ==, 0);
        g_assert_cmpuint(fmu1_event_count(q, 77), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a520010 + parent * 64), ==, 0);
        g_assert_cmphex(si_read(q, 0x2a510050), ==, 0);
    }
    qtest_quit(q);
}

static void test_rom_mhu(void)
{
    static const struct {
        uint32_t tx, rx, doorbells;
    } links[] = {
        { 0x3b000000, 0x38040000, 32 },
        { 0x38000000, 0x3b040000, 32 },
        { 0x3b080000, 0x380c0000, 32 },
        { 0x38080000, 0x3b0c0000, 32 },
        { 0x3b380000, 0x383c0000, 32 },
        { 0x38380000, 0x3b3c0000, 32 },
        { 0x3b100000, 0x39040000, 32 },
        { 0x39000000, 0x3b140000, 32 },
        { 0x38200000, 0x39240000, 8 },
        { 0x39200000, 0x38240000, 8 },
    };
    static const char *loaders[] = { "mhu-ctrl", "mhu-push", "mhu-full" };

    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        uint32_t tx = links[i].tx, rx = links[i].rx;
        QTestState *q = qtest_initf(
            "-M zena-css-full,boot-mode=rse-rom -smp 10 -nodefaults "
            "-device loader,id=mhu-ctrl,addr=0x%x,data=5,data-len=4,cpu-num=4 "
            "-device loader,id=mhu-push,addr=0x%x,data=0x12345678,"
            "data-len=4,cpu-num=4 "
            "-device loader,id=mhu-full,addr=0x%x,data=0xaabbccdd,"
            "data-len=4,cpu-num=4", rx + 0x2020, tx + 0x2000, tx + 0x2000);

        for (unsigned side = 0; side < 2; side++) {
            uint32_t base = side ? rx : tx;

            g_assert_cmphex(si_read(q, base + 0x10), ==, 0x111);
            g_assert_cmphex(si_read(q, base + 0x20), ==, links[i].doorbells - 1);
            /* TRM encoding of observed FIFO1/depth4, not FVP's 0x40401. */
            g_assert_cmphex(si_read(q, base + 0x30), ==, 0x30400);
            g_assert_cmphex(si_read(q, base + 0x40), ==, 0x04000000);
            g_assert_cmphex(si_read(q, base + 0x144), ==, 0);
            g_assert_cmphex(si_read(q, base + 0x2064), ==, 0);
        }
        /* Run the SI-AS loader transactions after the device reset callback. */
        for (unsigned j = 0; j < ARRAY_SIZE(loaders); j++) {
            g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                    loaders[j]);

            qtest_qom_set_bool(q, path, "realized", false);
            qtest_qom_set_bool(q, path, "realized", true);
        }
        qtest_system_reset(q);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 0x10000);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 4);
        g_assert_cmphex(si_read(q, rx + 0x2000), ==, 0x12345678);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 0);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 0x10004);
        for (unsigned j = 0; j < ARRAY_SIZE(loaders); j++) {
            g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                    loaders[j]);

            qtest_qom_set_bool(q, path, "realized", false);
        }
        qtest_system_reset(q);
        g_assert_cmphex(si_read(q, tx + 0x2024), ==, 4);
        g_assert_cmphex(si_read(q, rx + 0x2024), ==, 0);
        g_assert_cmpuint(get_uint(q, "/machine/rse-to-ap-secure",
                                  "num-fifo-channels"), ==, 1);
        g_assert_cmpuint(get_uint(q, "/machine/ap-to-rse-secure",
                                  "num-fast-channels"), ==, 1);
        qtest_quit(q);
    }
}

/* RSE M55 is CPU9 in this four-AP/five-SI topology. */
static void test_rom_rse_mhu(void)
{
    QTestState *q = qtest_init(
        "-M zena-css-full,boot-mode=rse-rom -smp 10 -nodefaults "
        "-device loader,id=rse-push,addr=0x501a2000,data=0x12345678,"
        "data-len=4,cpu-num=9 "
        "-device loader,id=rse-full,addr=0x501a2000,data=0xaabbccdd,"
        "data-len=4,cpu-num=9");
    static const char *loaders[] = { "rse-push", "rse-full" };

    for (unsigned i = 0; i < 2; i++) {
        uint32_t base = 0x501a0000 + i * 0x10000;

        g_assert_cmphex(cpu_read(q, 9, base), ==, i);
        g_assert_cmphex(cpu_read(q, 9, base + 0x10), ==, 0x111);
        g_assert_cmphex(cpu_read(q, 9, base + 0x20), ==, 3);
        g_assert_cmphex(cpu_read(q, 9, base + 0x30), ==, 0x30400);
        g_assert_cmphex(cpu_read(q, 9, base + 0x40), ==, 0x04000000);
        g_assert_cmphex(cpu_read(q, 9, base + 0x144), ==, 0);
        g_assert_cmphex(cpu_read(q, 9, base + 0x2064), ==, 0);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(loaders); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                loaders[i]);

        qtest_qom_set_bool(q, path, "realized", false);
        qtest_qom_set_bool(q, path, "realized", true);
    }
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 9, 0x501a2024), ==, 0x10000);
    for (unsigned i = 0; i < ARRAY_SIZE(loaders); i++) {
        g_autofree char *path = g_strdup_printf("/machine/peripheral/%s",
                                                loaders[i]);

        qtest_qom_set_bool(q, path, "realized", false);
    }
    qtest_system_reset(q);
    g_assert_cmphex(cpu_read(q, 9, 0x501a2024), ==, 4);
    g_assert_cmphex(cpu_read(q, 9, 0x501b2024), ==, 0);
    qtest_quit(q);
}

static void test_rom_watchdog(void)
{
    QTestState *qts = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                                "-smp 10 -nodefaults");
    const uint64_t control = 0x1a420000, refresh = 0x1a430000;
    const uint64_t counter = UINT64_C(0x20000d0100000);
    const uint64_t secure = 0x1a460000;

    g_assert_cmpuint(get_uint(qts, "/machine/ap-watchdog", "clock-frequency"),
                     ==, 125000000);
    g_assert_cmphex(qtest_readl(qts, refresh + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, control + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, refresh), ==, 0);
    g_assert_cmphex(qtest_readl(qts, control), ==, 0);

    /* 125 ticks at 125 MHz is a 1 us first-stage timeout. */
    qtest_writel(qts, control + 8, 125);
    qtest_writel(qts, control, 1);
    /* FVP uses the shared SMD counter: stopped CNTCR stops the watchdog. */
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    g_assert_cmpuint(qtest_readq(qts, counter + 0x10000), ==, 0);
    qtest_writel(qts, counter, 1);
    qtest_clock_step(qts, 600);
    qtest_writel(qts, refresh, 0);
    qtest_clock_step(qts, 999);
    g_assert_cmphex(qtest_readl(qts, control), ==, 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, control), ==, 3);
    /* SPI50 is architectural INTID82, bit18 of GICD_ISPENDR2. */
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 18), ==, 1U << 18);
    qtest_clock_step(qts, 1000);
    g_assert_cmphex(qtest_readl(qts, control), ==, 7);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 19), ==, 1U << 19);
    g_assert_cmpuint(qtest_readq(qts, counter + 0x10000), >, 0);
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

    /* Secure WS0 has AP SPI47; both stages also have dedicated SI inputs. */
    g_assert_cmphex(qtest_readl(qts, secure + 0xfcc), ==, 0x1043b);
    g_assert_cmphex(qtest_readl(qts, secure + 0x10000 + 0xfcc), ==, 0x1043b);
    qtest_writel(qts, secure + 8, 125);
    qtest_writel(qts, secure, 1);
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_writel(qts, counter + 0xd0, 8);
    qtest_writel(qts, counter, 1);
    /* Increment8 reaches 125 ticks on the sixteenth 8ns reference edge. */
    qtest_clock_step(qts, 127);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 3);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 15), ==, 1U << 15);
    qtest_writel(qts, counter, 0);
    qtest_clock_step(qts, 4000);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 3);
    qtest_writel(qts, counter, 1);
    qtest_clock_step(qts, 128);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 7);
    qtest_writel(qts, secure + 0x10000, 0);
    g_assert_cmphex(qtest_readl(qts, secure), ==, 1);
    qtest_writel(qts, secure, 0);
    qtest_writel(qts, 0x20000288, 1U << 15);
    g_assert_cmphex(qtest_readl(qts, 0x20000208) & (1U << 15), ==, 0);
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
    /* Cold ROM profile leaves ownership and group enables to firmware. */
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x30);
    g_assert_cmphex(qtest_readl(qts, 0x2000f608), ==, 0);
    g_assert_cmphex(qtest_readq(qts, 0x10ae01100ULL) & 3, ==, 1);
    /* Reference DT maps each OS-view RD as a separate 256 KiB region. */
    for (unsigned i = 0; i < 4; i++) {
        uint64_t typer;

        g_assert_cmphex(qtest_readl(qts, 0x2008002c + i * 0x40000), ==, 0);
        g_assert_cmphex(qtest_readq(qts, 0x20880008 + i * 0x40000), ==, 0);
        qtest_writel(qts, 0x2008002c + i * 0x40000, 1);
        typer = qtest_readq(qts, 0x20880008 + i * 0x40000);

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
    g_assert_cmphex(qtest_readl(qts, 0x2008002c), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x20000000), ==, 0x30);
    g_assert_cmphex(get_uint(qts, "/machine/rse/bootctrl", "lifecycle-state"),
                    ==, 0xcccc3c3c);
    qtest_quit(qts);
}

static void test_atu_fault_routing(void)
{
    QTestState *q = qtest_init("-M zena-css-full,boot-mode=rse-rom "
                               "-smp 10 -nodefaults");
    uint64_t mgi = 0x20000d8100000ULL;

    /* Guide 9.2.3: SMD expansion/AP ATU errors reach RSE IRQ145/146. */
    qtest_irq_intercept_in(q, "/machine/rse/cluster/armv7m");
    g_assert_false(qtest_get_irq(q, 145));
    g_assert_false(qtest_get_irq(q, 146));
    qtest_readl(q, 0x40001234); /* AP access with no matching ATU region. */
    g_assert_true(qtest_get_irq(q, 146));
    g_assert_false(qtest_get_irq(q, 145));

    /* SMD MGI DMA uses its own expansion ATU, also reset disabled. */
    qtest_writel(q, mgi + 0x60, 1);
    qtest_writel(q, mgi + 0x170, 0x1234);
    qtest_writel(q, mgi + 0x160, 1);
    qtest_writel(q, mgi + 0x30, 1);
    qtest_clock_step(q, 8);
    g_assert_true(qtest_get_irq(q, 145));
    g_assert_true(qtest_get_irq(q, 146));
    g_assert_cmphex(qtest_readl(q, mgi + 0x150), ==, 0x40000020);
    qtest_system_reset(q);
    g_assert_false(qtest_get_irq(q, 145));
    g_assert_false(qtest_get_irq(q, 146));
    qtest_quit(q);
}

static void test_persistent_flash(void)
{
    g_autofree char *dir = g_dir_make_tmp("zena-full-flash-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "flash.bin", NULL);
    g_autofree char *args = g_strdup_printf(
        "-M zena-css-full,boot-mode=rse-rom,ap-flash-drive=flash "
        "-smp 10 -nodefaults -drive if=none,id=flash,format=raw,file=%s", path);
    uint8_t value = 0xff;
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 128 * 1024 * 1024), ==, 0);
    g_assert_cmpint(pwrite(fd, &value, 1, 0x1234), ==, 1);
    close(fd);
    q = qtest_init(args);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0xff);
    qtest_writeb(q, 0x38001234, 0x40);
    qtest_writeb(q, 0x38001234, 0x5a);
    qtest_writeb(q, 0x38001234, 0xff);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_qmp_assert_success(q, "{'execute':'quit'}");
    qtest_wait_qemu(q);
    qtest_quit(q);
    q = qtest_init(args);
    g_assert_cmphex(qtest_readb(q, 0x38001234), ==, 0x5a);
    qtest_quit(q);
    unlink(path);
    rmdir(dir);
}

typedef struct InvalidArgs {
    const char *name;
    const char *option;
    const char *value;
    const char *message;
} InvalidArgs;

static const InvalidArgs invalid_args[] = {
    { "otp-same-file", "-M",
      "zena-css-full,boot-mode=rse-rom,rse-otp=/tmp/zena-same-otp,"
      "rse-otp-output=/tmp/zena-same-otp",
      "OTP output must differ" },
    { "persistent-runtime", "-M", "zena-css-full,ap-flash-drive=flash",
      "persistent storage requires rse-rom" },
    { "flash-image-drive", "-M",
      "zena-css-full,boot-mode=rse-rom,ap-flash=file,ap-flash-drive=flash",
      "mutually exclusive" },
    { "rse-image-drive", "-M",
      "zena-css-full,boot-mode=rse-rom,rse-flash=file,rse-flash-drive=flash",
      "mutually exclusive" },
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
    qtest_add_data_func("zena-css-full/sbist-ap4", GUINT_TO_POINTER(10),
                        test_ap_sbist);
    qtest_add_data_func("zena-css-full/sbist-ap16", GUINT_TO_POINTER(22),
                        test_ap_sbist);
    qtest_add_func("zena-css-full/atu-fault-routing", test_atu_fault_routing);
    qtest_add_func("zena-css-full/persistent-flash", test_persistent_flash);
    qtest_add_func("zena-css-full/rom-topology", test_rom_topology);
    qtest_add_func("zena-css-full/rom-watchdog", test_rom_watchdog);
    qtest_add_func("zena-css-full/ap-gic-fmu", test_ap_gic_fmu);
    qtest_add_func("zena-css-full/rom-mhu", test_rom_mhu);
    qtest_add_func("zena-css-full/rom-rse-mhu", test_rom_rse_mhu);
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
