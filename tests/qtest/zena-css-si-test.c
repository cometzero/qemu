/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define MASTER 0x30000000
#define CL0 0x30100000
#define CL1 0x30200000
#define TIMER 0x2a720000
#define SYSCTL 0x2a6b0000
#define FMU0 0x2a510000
#define FMU4 0x2a550000
#define GIC_FMU 0x32020000

static void topology(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    QDict *reply = qtest_qmp(q, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    unsigned seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, 5);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        g_assert_cmpuint(i, <, 5);
        seen |= 1U << i;
        g_assert_cmpint(qdict_get_int(props, "cluster-id"), ==, !!i);
        g_assert_cmpint(qdict_get_int(props, "core-id"), ==, i ? i - 1 : 0);
        uint64_t rd = (i ? MASTER : CL0) + 0x40000 + i * 0x20000;
        uint64_t typer = qtest_readq(q, rd + 8);
        g_assert_cmphex(typer >> 32, ==, i ? 0x10000 + ((i - 1) << 8) : 0);
        g_assert_cmpuint(!!(typer & 0x10), ==, !i || i == 4);
        g_assert_cmphex(typer & 3, ==, 0); /* No LPI/vLPI. */
    }
    g_assert_cmphex(seen, ==, 0x1f);
    qobject_unref(reply);
    g_assert_cmphex(qtest_readq(q, CL0 + 0xf000), ==,
                    (1ULL << 53) | (3ULL << 48) | (30 << 15) | 1);
    g_assert_cmphex(qtest_readl(q, CL0 + 4) & 0x1f, ==, 30);
    g_assert_cmphex(qtest_readq(q, CL0 + 0x60008), ==, 0);
    g_assert_cmphex(qtest_readq(q, CL1 + 0x40008), ==, 0);
    qtest_writeq(q, 0x120000000ULL, 0x1122334455667788ULL);
    qtest_writeq(q, 0x140000000ULL, 0x8877665544332211ULL);
    g_assert_cmphex(qtest_readq(q, 0x120000000ULL), ==, 0x1122334455667788ULL);
    g_assert_cmphex(qtest_readq(q, 0x140000000ULL), ==, 0x8877665544332211ULL);
    qtest_quit(q);
}

static void views(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_writel(q, CL0, 3);
    /* Byte priority accesses must preserve ownership of adjacent interrupts. */
    qtest_writeb(q, CL0 + 0x400 + 40, 0x40);
    qtest_writeb(q, MASTER + 0x400 + 39, 0x80);
    qtest_writeb(q, CL0 + 0x400 + 39, 0xff);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 40), ==, 0x40);
    g_assert_cmphex(qtest_readb(q, MASTER + 0x400 + 39), ==, 0x80);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 39), ==, 0);
    qtest_writel(q, CL0 + 0x104, (1U << 2) | (1U << 7));
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    /* qtest transactions use CL0's AS: CL1 view is intentionally blocked. */
    g_assert_cmphex(qtest_readl(q, CL1 + 0x104), ==, 0);
    qtest_writeq(q, MASTER + 0x6000 + 39 * 8, 0x10000);
    qtest_writeq(q, CL0 + 0x6000 + 39 * 8, 0); /* Unowned: ignored. */
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 39 * 8), ==, 0x10000);
    qtest_writel(q, CL0, 0);
    /* Group gating must not discard programmed interrupt enable bits. */
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    qtest_writel(q, CL0, 3);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    qtest_writel(q, MASTER, 0);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x104), ==, 1U << 2);
    /* The final SPI bank extends IROUTER beyond offset 0x7000. */
    qtest_writeq(q, MASTER + 0x6000 + 990 * 8, 0x10000);
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 990 * 8), ==, 0x10000);
    g_assert_cmphex(qtest_readq(q, CL0 + 0x6000 + 990 * 8), ==, 0x10000);
    qtest_writeq(q, CL0 + 0x6000 + 990 * 8, 0);
    g_assert_cmphex(qtest_readq(q, MASTER + 0x6000 + 990 * 8), ==, 0);
    qtest_quit(q);
}

static void timer(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint64_t before = qtest_readq(q, TIMER);

    g_assert_cmpuint(qtest_readl(q, TIMER + 0x10), ==, 100000000);
    /* Frequency metadata is writable without changing counter tick rate. */
    qtest_writel(q, 0x2a6f0000, 125000000);
    g_assert_cmpuint(qtest_readl(q, 0x2a6f0000), ==, 125000000);
    g_assert_cmpuint(qtest_readl(q, TIMER + 0x10), ==, 125000000);
    qtest_writel(q, TIMER + 0x28, 1000);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_clock_step(q, 9990);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 1);
    qtest_clock_step(q, 10);
    g_assert_cmpuint(qtest_readq(q, TIMER) - before, ==, 1000);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 5);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x204) & 4, ==, 4);
    qtest_writel(q, TIMER + 0x2c, 3);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 7);
    qtest_writel(q, TIMER + 0x28, 500);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 3);
    g_assert_cmphex(qtest_readq(q, TIMER), ==, qtest_readq(q, 0x170720000ULL));
    qtest_quit(q);
}

static void ppu_status(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    const uint64_t core = 0x28840000;

    g_assert_cmphex(qtest_readl(q, core), ==, 0);
    g_assert_cmphex(qtest_readl(q, core + 0xfb0), ==, 1 << 16);
    g_assert_cmphex(qtest_readl(q, core + 0xfcc), ==, 0x11);
    g_assert_cmphex(qtest_readl(q, core + 0x30), ==, 0x3a);
    qtest_writel(q, core + 0x30, 0);
    qtest_writel(q, core + 0x40, 0x10000);
    qtest_writel(q, core, 8);
    g_assert_cmphex(qtest_readl(q, core + 8), ==, 8);
    g_assert_cmphex(qtest_readl(q, core + 0x10), ==, 0x100);
    g_assert_cmphex(qtest_readl(q, core + 0x38), ==, 0x10003);
    qtest_writel(q, core + 0x38, 3);
    g_assert_cmphex(qtest_readl(q, core + 0x38), ==, 0x10000);
    qtest_writel(q, core + 0x38, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, core + 0x38), ==, 0);
    qtest_writel(q, core + 0x30, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, core + 0x30), ==, 0x3f);
    /* The development runtime retains its original ON-only policy. */
    qtest_writel(q, core, 0x100);
    qtest_writel(q, core, 5);
    qtest_writel(q, core + 8, 0);
    g_assert_cmphex(qtest_readl(q, core), ==, 8);
    g_assert_cmphex(qtest_readl(q, core + 8), ==, 8);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, core + 0x30), ==, 0x3a);
    g_assert_cmphex(qtest_readl(q, core + 0x38), ==, 0);
    g_assert_cmphex(qtest_readl(q, core + 0x40), ==, 0);
    g_assert_cmphex(qtest_readl(q, core + 8), ==, 0);
    qtest_quit(q);
}

static void management_view(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint32_t power = qtest_readl(q, MASTER + 0x40024);

    g_assert_cmphex(power & 0xf, ==, 0);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x4002c), ==, 1);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x4002c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x40024), ==, 0);
    qtest_writel(q, CL0 + 0x40024, power ^ 1);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x40024), ==, power);
    qtest_writel(q, MASTER, 0);
    qtest_writel(q, CL0 + 0x4002c, 2);
    g_assert_cmphex(qtest_readl(q, MASTER + 0x4002c), ==, 1);
    /* IVIEWR0/1 cover SGIs/PPIs and are unimplemented. */
    qtest_writel(q, MASTER + 0xf600, UINT32_MAX);
    qtest_writel(q, MASTER + 0xf604, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, MASTER + 0xf600), ==, 0);
    g_assert_cmphex(qtest_readl(q, MASTER + 0xf604), ==, 0);
    /* Reassign SPI40 from CL0 to CL1 through management view. */
    uint32_t views = qtest_readl(q, MASTER + 0xf608);

    views = (views & ~(3U << 16)) | (2U << 16);
    qtest_writel(q, MASTER + 0xf608, views);
    qtest_writeb(q, MASTER + 0x400 + 40, 0x40);
    g_assert_cmphex(qtest_readb(q, CL0 + 0x400 + 40), ==, 0);
    qtest_writeb(q, CL0 + 0x400 + 40, 0x80);
    g_assert_cmphex(qtest_readb(q, MASTER + 0x400 + 40), ==, 0x40);
    qtest_quit(q);
}

static void fmu_write(QTestState *q, uint64_t base, unsigned offset,
                      uint32_t value)
{
    unsigned key = base >= FMU0 && base <= FMU4 ? 0x8bfc : 0xf20;

    qtest_writel(q, base + key, 0xbe);
    qtest_writel(q, base + offset, value);
}

static void fmu_ack(QTestState *q, uint64_t base, unsigned node)
{
    unsigned offset = 0x8000 + node * 8;

    fmu_write(q, base, offset, qtest_readl(q, base + offset) | 0xc);
}

static void fmu_hierarchy(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    g_assert_cmphex(qtest_readl(q, GIC_FMU + 0xfc8), ==, 12);
    g_assert_cmphex(qtest_readl(q, GIC_FMU + 0x184), ==, 1); /* Two GCIs. */
    g_assert_cmphex(qtest_readl(q, GIC_FMU + 0x200), ==, 0); /* No ITS. */
    g_assert_cmphex(qtest_readl(q, FMU4 + 204 * 64), ==, 0x800002);
    g_assert_cmphex(qtest_readl(q, FMU4 + 203 * 64), ==, 0x800282);
    g_assert_cmphex(qtest_readl(q, FMU4 + 202 * 64), ==, 0x800002);
    fmu_write(q, GIC_FMU, 8, 0x2003);
    fmu_write(q, GIC_FMU, 0x48, 7);
    fmu_write(q, GIC_FMU, 0xf04, 0x100); /* GICD critical SM1. */
    g_assert_cmphex(qtest_readl(q, FMU4 + 204 * 64 + 0x10), ==, 0x40081001);
    g_assert_cmphex(qtest_readl(q, FMU0 + 6 * 64 + 0x10), ==, 0x40081001);
    g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 1U << 12);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe000), ==, 1U << 6);
    /* GIC status acknowledgement requires W1C V together with UE. */
    fmu_write(q, GIC_FMU, 0x10, 1U << 29);
    g_assert_cmphex(qtest_readl(q, GIC_FMU + 0x10) & (1U << 30),
                    ==, 1U << 30);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 1);

    fmu_write(q, GIC_FMU, 0xf04, 0x1800); /* GICD noncritical SM24. */
    g_assert_cmphex(qtest_readl(q, FMU4 + 203 * 64 + 0x10), ==, 0x60001001);
    g_assert_cmphex(qtest_readl(q, FMU0 + 7 * 64 + 0x10), ==, 0x60001001);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 3);

    /* Parent ACK must not swallow a live child fault. */
    fmu_ack(q, FMU4, 204);
    fmu_ack(q, FMU0, 6);
    fmu_write(q, FMU4, 204 * 64 + 0x10, UINT32_MAX);
    fmu_write(q, FMU0, 6 * 64 + 0x10, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 3);
    fmu_write(q, GIC_FMU, 0x10, 0x60000000);
    fmu_ack(q, FMU4, 204);
    fmu_ack(q, FMU0, 6);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 2);
    fmu_write(q, GIC_FMU, 0x50, 0x60000000);
    fmu_ack(q, FMU4, 203);
    fmu_ack(q, FMU0, 7);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 0);
    g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 0);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe000), ==, 0);
    qtest_quit(q);
}

static void fmu_controls(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    unsigned nc = 0x8000 + 203 * 8;

    /* The second noncritical event crosses threshold one. */
    fmu_write(q, FMU4, nc, 0x01000181 | 0x2000);
    g_assert_cmphex(qtest_readl(q, FMU4 + nc), ==, 0x01010181);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 2);
    fmu_ack(q, FMU4, 203);
    fmu_ack(q, FMU0, 7);
    fmu_write(q, FMU4, nc, 0x01010181 | 0x2000);
    g_assert_cmphex(qtest_readl(q, FMU4 + nc), ==, 0x01020181);
    g_assert_cmphex(qtest_readl(q, FMU4 + 203 * 64 + 0x10), ==, 0x40081001);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 1);
    fmu_ack(q, FMU4, 203);
    fmu_ack(q, FMU0, 6);

    /* Disabling detection suppresses injection and leaves the count alone. */
    fmu_write(q, FMU4, nc, 0xfffe0000 | 0x2000);
    g_assert_cmphex(qtest_readl(q, FMU4 + nc), ==, 0xfffe0000);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 0);
    fmu_ack(q, FMU4, 203);
    fmu_write(q, FMU4, nc, 0xfffe0180 | 0x2000);
    fmu_ack(q, FMU4, 203);
    fmu_ack(q, FMU0, 7);
    fmu_write(q, FMU4, nc, 0xffff0180 | 0x2000);
    g_assert_cmphex(qtest_readl(q, FMU4 + nc), ==, 0xffff0180);

    /* Locked writes are rejected and report the internal sequence fault. */
    qtest_writel(q, FMU0 + 6 * 64 + 8, 0);
    g_assert_cmphex(qtest_readl(q, FMU0 + 6 * 64 + 8), ==, 0x2001);
    g_assert_cmphex(qtest_readl(q, FMU0 + 383 * 64 + 0x10), ==, 0x60000201);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe02c), ==, 1U << 31);
    fmu_write(q, FMU0, 383 * 64 + 0x10, 0x60000000);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe02c), ==, 0);

    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, FMU4 + nc), ==, 0x180);
    g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 0);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe000), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 0);
    qtest_quit(q);
}

static void fmu_ack_syndrome(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    unsigned status = 64 + 0x10;
    unsigned impdef = 0x8000 + 8;

    qtest_irq_intercept_out_named(q, "/machine/si/fmu0", "sysbus-irq");
    fmu_write(q, FMU0, impdef, 0x2180);
    g_assert_true(qtest_get_irq(q, 1));
    fmu_ack(q, FMU0, 1);
    /* Reference SCP acknowledges IC before reading IERR for notification. */
    g_assert_cmphex(qtest_readl(q, FMU0 + status), ==, 0x1001);
    g_assert_cmphex(qtest_readl(q, FMU0 + 0xe000), ==, 0);
    g_assert_false(qtest_get_irq(q, 1));

    /* A new parity fault replaces the acknowledged syndrome. */
    fmu_write(q, FMU0, impdef, 0x1180);
    g_assert_cmphex(qtest_readl(q, FMU0 + status), ==, 0x60000801);
    fmu_ack(q, FMU0, 1);
    g_assert_cmphex(qtest_readl(q, FMU0 + status), ==, 0x801);
    g_assert_false(qtest_get_irq(q, 1));
    qtest_quit(q);
}

static void fmu_cfg2_record_ack(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults "
                               "-global arm-zena-fmu.separate-record-ack=on");
    const char *child = "/machine/si/fmu4";
    unsigned status = 203 * 64 + 0x10;

    qtest_irq_intercept_out_named(q, "/machine/si/fmu0", "sysbus-irq");
    for (unsigned i = 0; i < 2; i++) {
        qtest_set_irq_in(q, child, "record", 203, 1);
        g_assert_true(qtest_get_irq(q, 1));
        g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 1U << 11);
        /* SCP acknowledges leaf then root, before servicing the source. */
        fmu_ack(q, FMU4, 203);
        fmu_ack(q, FMU0, 7);
        g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 0);
        g_assert_cmphex(qtest_readl(q, FMU0 + 0xe000), ==, 0);
        g_assert_cmphex(qtest_readl(q, FMU4 + status), ==, 0x60001001);
        g_assert_false(qtest_get_irq(q, 1));
        qtest_set_irq_in(q, child, "record", 203, 0);
    }
    qtest_quit(q);
}

static void mhu_fmu_injection(void)
{
    static const uint64_t bases[] = {
        0x321d0000, 0x321c0000, 0x32110000, 0x32100000, 0x32130000,
        0x32120000, 0x32310000, 0x32300000, 0x32330000, 0x32320000,
    };
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_irq_intercept_out_named(q, "/machine/si/fmu0", "sysbus-irq");
    for (unsigned i = 0; i < G_N_ELEMENTS(bases); i++) {
        uint64_t base = bases[i];

        g_assert_cmphex(qtest_readl(q, base + 0xfc8), ==, 6);
        g_assert_cmphex(qtest_readl(q, base + 0xfe0), ==, i % 2 ? 0x9c : 0x9d);
        g_assert_cmphex(qtest_readl(q, base + 6 * 64), ==, 0);
        /* Injection records the fault, but reset CI/UI gates mask outputs. */
        fmu_write(q, base, 0xf04, 0x20000200);
        g_assert_cmphex(qtest_readl(q, base + 4 * 64 + 16) & 0x6000ff00,
                        ==, 0x60000200);
        g_assert_false(qtest_get_irq(q, 0));
        fmu_write(q, base, 4 * 64 + 8, 0x2003);
        g_assert_true(qtest_get_irq(q, 0));
        fmu_write(q, base, 4 * 64 + 16, 0x20000000);
        g_assert_true(qtest_get_irq(q, 0));
        fmu_write(q, base, 4 * 64 + 16, 0x60000000);
        fmu_ack(q, FMU4, 2 * i);
        fmu_ack(q, FMU0, 6);
        g_assert_false(qtest_get_irq(q, 0));

        fmu_write(q, base, 5 * 64 + 8, 7);
        fmu_write(q, base, 0xf08, 0x20000200);
        fmu_write(q, base, 0xf04, 0x20000200);
        g_assert_true(qtest_get_irq(q, 1));
        fmu_write(q, base, 5 * 64 + 16, 0x60000000);
        fmu_ack(q, FMU4, 2 * i + 1);
        fmu_ack(q, FMU0, 7);
        g_assert_false(qtest_get_irq(q, 1));
    }
    qtest_quit(q);
}

static void fmu_partial_clear(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    unsigned status = 203 * 64 + 0x10;

    qtest_irq_intercept_out_named(q, "/machine/si/fmu4", "sysbus-irq");
    qtest_set_irq_in(q, "/machine/si/fmu4", NULL, 1, 1);
    qtest_set_irq_in(q, "/machine/si/fmu4", NULL, 1, 0);
    g_assert_true(qtest_get_irq(q, 1));
    fmu_write(q, FMU4, status, 1U << 29); /* Clear UE, retain V. */
    g_assert_cmphex(qtest_readl(q, FMU4 + status), ==, 1U << 30);
    g_assert_cmphex(qtest_readl(q, FMU4 + 0xe018), ==, 1U << 11);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    fmu_write(q, FMU4, status, 1U << 30);

    /* Clearing CI from an upgraded NC record must not create an NC IRQ. */
    fmu_write(q, FMU4, 0x8000 + 203 * 8, 0x181);
    qtest_set_irq_in(q, "/machine/si/fmu4", NULL, 1, 1);
    qtest_set_irq_in(q, "/machine/si/fmu4", NULL, 1, 0);
    g_assert_true(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    fmu_write(q, FMU4, status, 1U << 19); /* Clear CI, retain V. */
    g_assert_cmphex(qtest_readl(q, FMU4 + status), ==, 1U << 30);
    g_assert_false(qtest_get_irq(q, 0));
    g_assert_false(qtest_get_irq(q, 1));
    qtest_quit(q);
}

static void fmu_tree(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    for (unsigned unit = 0; unit < 5; unit++) {
        uint64_t base = FMU0 + unit * 0x10000;
        unsigned count = unit ? 256 : 8;

        for (unsigned record = 0; record < 384; record++) {
            uint32_t fr = qtest_readl(q, base + record * 64);

            if (record < count || record == 383) {
                g_assert_cmphex(fr & 0x800002, ==, 0x800002);
                g_assert_cmphex(qtest_readl(q, base + 0x8000 + record * 8),
                                ==, record == 383 ? 0x70 : 0x180);
            } else {
                g_assert_cmphex(fr, ==, 0);
            }
        }
    }
    for (unsigned child = 1; child < 5; child++) {
        uint64_t base = FMU0 + child * 0x10000;
        unsigned record = child == 4 ? 1 : 0;
        unsigned root_cr = 2 * (child - 1), root_nc = root_cr + 1;
        unsigned impdef = 0x8000 + record * 8;

        fmu_write(q, base, impdef, 0x2180); /* Noncritical source injection. */
        g_assert_cmphex(qtest_readl(q, base + record * 64 + 16),
                        ==, 0x60001001);
        g_assert_cmphex(qtest_readl(q, FMU0 + root_nc * 64 + 16),
                        ==, 0x60001001);
        g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 2);
        fmu_ack(q, base, record);
        fmu_ack(q, FMU0, root_nc);

        fmu_write(q, base, impdef, 0x2181); /* Upgrade routes to CR parent. */
        g_assert_cmphex(qtest_readl(q, base + record * 64 + 16),
                        ==, 0x40081001);
        g_assert_cmphex(qtest_readl(q, FMU0 + root_cr * 64 + 16),
                        ==, 0x40081001);
        g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 1);
        fmu_ack(q, base, record);
        fmu_ack(q, FMU0, root_cr);
        g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & 3, ==, 0);
    }
    qtest_quit(q);
}

static void dma64(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");
    uint64_t dma = 0x08000000, ch = dma + 0x1000;
    uint64_t src = 0x120001000ULL, dst = 0x140002000ULL;
    uint8_t data[128], copy[128];

    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i ^ 0xa5;
    }
    qtest_memwrite(q, src, data, sizeof(data));
    qtest_memset(q, dst, 0, sizeof(data));
    /* One SI channel with address registers above 32 bits. */
    g_assert_cmphex(qtest_readl(q, dma + 0xfb0) & 0x30, ==, 0);
    /* The SI DMA has no trigger inputs and ignores trigger security writes. */
    g_assert_cmphex(qtest_readl(q, dma + 0xfb4), ==, 0);
    qtest_writel(q, dma + 8, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, dma + 8), ==, 0);
    g_assert_cmphex(qtest_readl(q, dma + 0x1100 + 0xfc), ==, 0);
    qtest_writel(q, dma + 0x10c, 1);
    qtest_writel(q, ch + 8, 3);
    qtest_writel(q, ch + 12, 0x00200203);
    qtest_writel(q, ch + 16, src);
    qtest_writel(q, ch + 20, src >> 32);
    qtest_writel(q, ch + 24, dst);
    qtest_writel(q, ch + 28, dst >> 32);
    qtest_writel(q, ch + 32, 0x00100010);
    qtest_writel(q, ch + 40, 0);
    qtest_writel(q, ch + 44, 0);
    qtest_writel(q, ch + 48, 0x00010001);
    qtest_writel(q, ch, 1);
    qtest_clock_step(q, 10);
    qtest_memread(q, dst, copy, sizeof(copy));
    g_assert_cmpmem(data, sizeof(data), copy, sizeof(copy));
    g_assert_cmphex(qtest_readl(q, ch + 4), ==, 0x10001);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & (1U << 10), ==, 1U << 10);
    qtest_writel(q, ch + 4, 0x10000);
    g_assert_cmphex(qtest_readl(q, CL0 + 0x210) & (1U << 10), ==, 0);
    qtest_quit(q);
}

static void reset(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    qtest_writel(q, 0x28840000, 8);
    qtest_writel(q, 0x28810000, 8);
    g_assert_cmphex(qtest_readl(q, 0x28840008), ==, 8);
    qtest_writel(q, SYSCTL + 0x600, 0x10000);
    qtest_writel(q, SYSCTL + 0x600, 1); /* Locked until reset. */
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x600), ==, 0x10000);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x170400fe0ULL), ==, 0);
    qtest_writel(q, TIMER + 0x28, 100);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x600), ==, 1);
    g_assert_cmphex(qtest_readl(q, 0x28840008), ==, 0);
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL0), ==, 0x50);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0x11);
    qtest_quit(q);
}

static void cl1_only(void)
{
    QTestState *q = qtest_init("-M zena-css-si-cl1 -nodefaults");
    QDict *reply = qtest_qmp(q, "{'execute':'query-cpus-fast'}");
    QList *cpus = qdict_get_qlist(reply, "return");
    QListEntry *entry;
    unsigned seen = 0;

    g_assert_cmpuint(qlist_size(cpus), ==, 4);
    QLIST_FOREACH_ENTRY(cpus, entry) {
        QDict *cpu = qobject_to(QDict, entry->value);
        QDict *props = qdict_get_qdict(cpu, "props");
        unsigned i = qdict_get_int(cpu, "cpu-index");
        uint64_t typer = qtest_readq(q, CL1 + 0x60008 + i * 0x20000);

        g_assert_cmpuint(i, <, 4);
        seen |= 1U << i;
        g_assert_cmpint(qdict_get_int(props, "cluster-id"), ==, 1);
        g_assert_cmpint(qdict_get_int(props, "core-id"), ==, i);
        g_assert_cmphex(typer >> 32, ==, 0x10000 + (i << 8));
        g_assert_cmpuint(!!(typer & 0x10), ==, i == 3);
    }
    g_assert_cmphex(seen, ==, 0xf);
    qobject_unref(reply);

    /* CL0 objects are absent, rather than allocated and powered off. */
    reply = qtest_qmp(q, "{'execute':'qom-list',"
                     "'arguments':{'path':'/machine/si'}}");
    QLIST_FOREACH_ENTRY(qdict_get_qlist(reply, "return"), entry) {
        const char *name = qdict_get_str(qobject_to(QDict, entry->value),
                                        "name");
        g_assert_cmpstr(name, !=, "cluster0");
        g_assert_cmpstr(name, !=, "uart0");
    }
    qobject_unref(reply);
    g_assert_cmphex(qtest_readq(q, CL1 + 0x40008), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x2a400fe0), ==, 0);
    g_assert_cmphex(qtest_readl(q, 0x2a410fe0), ==, 0x11);
    qtest_writeq(q, 0x120000000ULL, 0xdeadbeef);
    g_assert_cmphex(qtest_readq(q, 0x120000000ULL), ==, 0);
    qtest_writeq(q, 0x140000000ULL, 0x1122334455667788ULL);
    g_assert_cmphex(qtest_readq(q, 0x140000000ULL), ==, 0x1122334455667788ULL);
    qtest_writel(q, CL1, 3);
    qtest_writel(q, CL1 + 0x104, (1U << 2) | (1U << 7) | (1U << 8));
    g_assert_cmphex(qtest_readl(q, CL1 + 0x104), ==, (1U << 2) | (1U << 7));
    /* Frequency metadata is writable without changing counter tick rate. */
    qtest_writel(q, 0x2a6f0000, 125000000);
    g_assert_cmpuint(qtest_readl(q, 0x2a6f0000), ==, 125000000);
    g_assert_cmpuint(qtest_readl(q, TIMER + 0x10), ==, 125000000);
    qtest_writel(q, TIMER + 0x28, 1000);
    qtest_writel(q, TIMER + 0x2c, 1);
    qtest_clock_step(q, 10000);
    g_assert_cmphex(qtest_readl(q, CL1 + 0x204) & 4, ==, 4);
    qtest_qmp_assert_success(q, "{'execute':'system_reset'}");
    qtest_qmp_eventwait(q, "RESET");
    g_assert_cmphex(qtest_readl(q, TIMER + 0x2c), ==, 0);
    g_assert_cmphex(qtest_readl(q, CL1), ==, 0x50);
    g_assert_cmphex(qtest_readl(q, 0x2a410fe0), ==, 0x11);
    qtest_quit(q);
}

static void boot_power_registers(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    /* The development profile has already powered SYSTOP and CL0 on. */
    g_assert_cmphex(qtest_readl(q, 0x2a600000), ==, 8);
    g_assert_cmphex(qtest_readl(q, 0x2a600008), ==, 8);
    qtest_writel(q, 0x2a600000, 5);
    g_assert_cmphex(qtest_readl(q, 0x2a600008), ==, 8);
    qtest_writel(q, 0x2a600000, 0x108);
    g_assert_cmphex(qtest_readl(q, 0x2a600000), ==, 8);
    qtest_writel(q, 0x2a600008, 0);
    g_assert_cmphex(qtest_readl(q, 0x2a600008), ==, 8);
    qtest_writel(q, 0x28080060, 0xba);
    g_assert_cmphex(qtest_readl(q, 0x28080060), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, 0x2a600008), ==, 8);
    qtest_quit(q);
}

static void memory_protection_control(void)
{
    QTestState *q = qtest_init("-M zena-css-si -nodefaults");

    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x500), ==, 0x133);
    /* BL2 disables LM0/SH1 protection while initializing those memories. */
    qtest_writel(q, SYSCTL + 0x500, 0x122);
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x500), ==, 0x122);
    qtest_writel(q, 0x120000000ULL, 0x12345678);
    qtest_writel(q, 0x40000000, 0x87654321);
    qtest_writel(q, SYSCTL + 0x500, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x500), ==, 0x133);
    g_assert_cmphex(qtest_readl(q, 0x120000000ULL), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(q, 0x40000000), ==, 0x87654321);
    qtest_writel(q, SYSCTL + 0x500, 0);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, SYSCTL + 0x500), ==, 0x133);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-css-si/boot-power-registers", boot_power_registers);
    qtest_add_func("zena-css-si/memory-protection-control",
                   memory_protection_control);
    qtest_add_func("zena-css-si/topology", topology);
    qtest_add_func("zena-css-si/views", views);
    qtest_add_func("zena-css-si/management-view", management_view);
    qtest_add_func("zena-css-si/fmu-hierarchy", fmu_hierarchy);
    qtest_add_func("zena-css-si/fmu-controls", fmu_controls);
    qtest_add_func("zena-css-si/fmu-partial-clear", fmu_partial_clear);
    qtest_add_func("zena-css-si/fmu-ack-syndrome", fmu_ack_syndrome);
    qtest_add_func("zena-css-si/fmu-cfg2-record-ack", fmu_cfg2_record_ack);
    qtest_add_func("zena-css-si/mhu-fmu-injection", mhu_fmu_injection);
    qtest_add_func("zena-css-si/fmu-tree", fmu_tree);
    qtest_add_func("zena-css-si/dma64", dma64);
    qtest_add_func("zena-css-si/timer", timer);
    qtest_add_func("zena-css-si/ppu-status", ppu_status);
    qtest_add_func("zena-css-si/reset", reset);
    qtest_add_func("zena-css-si/cl1-only", cl1_only);
    return g_test_run();
}
