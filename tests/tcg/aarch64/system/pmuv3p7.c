/*
 * FEAT_PMUv3p7 counter freezing and EL3 controls.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <minilib.h>
#include <stdint.h>

#define READ_SYSREG(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE_SYSREG(reg, val) do { \
    uint64_t v = (val); \
    asm volatile("msr " #reg ", %0; isb" :: "r"(v) : "memory"); \
} while (0)

#define PMCR_E       (1ULL << 0)
#define PMCR_DP      (1ULL << 5)
#define PMCR_LC      (1ULL << 6)
#define PMCR_LP      (1ULL << 7)
#define PMCR_FZO     (1ULL << 9)
#define MDCR_HPME    (1ULL << 7)
#define MDCR_HLP     (1ULL << 26)
#define MDCR_HPMFZO  (1ULL << 29)
#define MDCR_SPME    (1ULL << 17)
#define MDCR_SCCD    (1ULL << 23)
#define MDCR_MCCD    (1ULL << 34)
#define MDCR_MPMX    (1ULL << 35)
#define CYCLE       (1ULL << 31)

static unsigned int failures;
static unsigned int checks;
static unsigned int counters;

static char el1_stack[512] __attribute__((aligned(16), used));

/* Temporarily visit Secure EL1, then use SMC to return to the EL3 caller. */
asm(".pushsection .text\n"
    ".balign 2048\n"
    "pmu_vectors:\n"
    ".rept 8\n"
    "b pmu_unexpected\n"
    ".balign 128\n"
    ".endr\n"
    "b pmu_return\n"
    ".balign 128\n"
    ".rept 7\n"
    "b pmu_unexpected\n"
    ".balign 128\n"
    ".endr\n"
    "pmu_secure_increment:\n"
    "stp x19, x20, [sp, #-32]!\n"
    "stp x29, x30, [sp, #16]\n"
    "mrs x19, vbar_el3\n"
    "mrs x20, scr_el3\n"
    "adr x0, pmu_vectors\n"
    "msr vbar_el3, x0\n"
    "bic x0, x20, #1\n"
    "msr scr_el3, x0\n"
    "adrp x0, el1_stack\n"
    "add x0, x0, :lo12:el1_stack\n"
    "add x0, x0, #512\n"
    "msr sp_el1, x0\n"
    "mov x0, #0x3c5\n" /* EL1h, all interrupt masks set. */
    "msr spsr_el3, x0\n"
    "adr x0, pmu_el1\n"
    "msr elr_el3, x0\n"
    "isb\n"
    "eret\n"
    "pmu_el1:\n"
    "mov x0, #1\n"
    "msr pmswinc_el0, x0\n"
    "isb\n"
    "smc #0\n"
    "pmu_unexpected:\n"
    "add x0, x19, #0x400\n"
    "br x0\n"
    "pmu_return:\n"
    "mrs x0, esr_el3\n"
    "lsr x0, x0, #26\n"
    "cmp x0, #0x17\n" /* SMC64 */
    "b.ne pmu_unexpected\n"
    "msr vbar_el3, x19\n"
    "msr scr_el3, x20\n"
    "isb\n"
    "ldp x29, x30, [sp, #16]\n"
    "ldp x19, x20, [sp], #32\n"
    "ret\n"
    ".popsection\n");

static void secure_increment(void)
{
    asm volatile("bl pmu_secure_increment"
                 : : : "x0", "x30", "cc", "memory");
}

static void check(const char *name, int success)
{
    checks++;
    if (!success) {
        ml_printf("FAIL: %s\n", name);
        failures++;
    }
}

static void select_counter(unsigned int n)
{
    WRITE_SYSREG(pmselr_el0, n);
}

static uint64_t counter(unsigned int n)
{
    select_counter(n);
    return READ_SYSREG(pmxevcntr_el0);
}

static void set_counter(unsigned int n, uint64_t value)
{
    select_counter(n);
    WRITE_SYSREG(pmxevcntr_el0, value);
}

static void set_event(unsigned int n, unsigned int event)
{
    select_counter(n);
    WRITE_SYSREG(pmxevtyper_el0, event);
}

static void work(void)
{
    asm volatile(".rept 128; nop; .endr" : : : "memory");
}

static void reset(unsigned int hpmn, uint64_t cr, uint64_t el2,
                  uint64_t el3)
{
    WRITE_SYSREG(pmcntenclr_el0, UINT32_MAX);
    WRITE_SYSREG(pmintenclr_el1, UINT32_MAX);
    WRITE_SYSREG(pmcr_el0, 0);
    WRITE_SYSREG(mdcr_el2, hpmn | el2);
    WRITE_SYSREG(mdcr_el3, el3);
    WRITE_SYSREG(pmovsclr_el0, UINT32_MAX);
    WRITE_SYSREG(pmccfiltr_el0, 0);
    WRITE_SYSREG(pmccntr_el0, 0);
    set_event(0, 0);
    set_event(1, 0);
    set_counter(0, 0);
    set_counter(1, 0);
    WRITE_SYSREG(pmcr_el0, cr | PMCR_LC);
    WRITE_SYSREG(pmcntenset_el0, 3 | CYCLE);
}

static void test_freeze(void)
{
    reset(counters, PMCR_E | PMCR_FZO, 0, MDCR_SPME);
    set_counter(0, UINT32_MAX);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("32-bit overflow sets flag", READ_SYSREG(pmovsclr_el0) & 1);
    check("32-bit overflow wraps low word", (uint32_t)counter(0) == 0);
    WRITE_SYSREG(pmswinc_el0, 3);
    check("overflow freezes sibling without PMINTEN", counter(1) == 0);
    WRITE_SYSREG(pmovsclr_el0, 1);
    WRITE_SYSREG(pmswinc_el0, 3);
    check("clearing overflow resumes", counter(1) == 1);
    WRITE_SYSREG(pmovsset_el0, 1);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("software-set flag freezes", counter(1) == 1);
    WRITE_SYSREG(pmcr_el0, PMCR_E | PMCR_LC);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("clearing FZO resumes with flag set", counter(1) == 2);
    WRITE_SYSREG(pmcr_el0, PMCR_E | PMCR_LC | PMCR_FZO);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("setting FZO freezes existing overflow", counter(1) == 2);

    reset(counters, PMCR_E | PMCR_LP | PMCR_FZO, 0, MDCR_SPME);
    set_counter(0, UINT32_MAX);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("LP permits crossing 32-bit boundary", counter(0) == (1ULL << 32));
    check("LP has no 32-bit overflow", !(READ_SYSREG(pmovsclr_el0) & 1));
    set_counter(0, UINT64_MAX);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("64-bit overflow wraps", counter(0) == 0);
    check("64-bit overflow sets flag", READ_SYSREG(pmovsclr_el0) & 1);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("64-bit overflow freezes sibling", counter(1) == 0);
}

static void test_groups(void)
{
    uint64_t before;

    reset(1, PMCR_E | PMCR_FZO, MDCR_HPME | MDCR_HPMFZO, MDCR_SPME);
    WRITE_SYSREG(pmovsset_el0, 1);
    WRITE_SYSREG(pmswinc_el0, 3);
    check("lower overflow freezes lower", counter(0) == 0);
    check("lower overflow leaves upper running", counter(1) == 1);
    WRITE_SYSREG(pmovsclr_el0, 1);
    WRITE_SYSREG(pmovsset_el0, 2);
    WRITE_SYSREG(pmswinc_el0, 3);
    check("upper overflow leaves lower running", counter(0) == 1);
    check("upper overflow freezes upper", counter(1) == 1);
    WRITE_SYSREG(mdcr_el2, 1 | MDCR_HPME);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("clearing HPMFZO resumes upper", counter(1) == 2);

    reset(0, PMCR_E | PMCR_FZO, MDCR_HPME, MDCR_SPME);
    WRITE_SYSREG(pmovsset_el0, 1);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("HPMN zero makes FZO group empty", counter(1) == 1);
    WRITE_SYSREG(mdcr_el2, MDCR_HPME | MDCR_HPMFZO);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("HPMN zero makes HPMFZO cover all", counter(1) == 1);

    reset(counters, PMCR_E, MDCR_HPME | MDCR_HPMFZO, MDCR_SPME);
    WRITE_SYSREG(pmovsset_el0, 1);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("HPMN N makes HPMFZO group empty", counter(1) == 1);

    /* Secure EL2 disabled: freeze groups still use the raw HPMN value. */
    reset(1, PMCR_E | PMCR_FZO | PMCR_DP, MDCR_HPMFZO, MDCR_SPME);
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) & ~1ULL);
    WRITE_SYSREG(pmovsset_el0, 2);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("secure upper overflow leaves cycle running",
          READ_SYSREG(pmccntr_el0) > before);
    WRITE_SYSREG(pmovsset_el0, 1);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("secure lower overflow freezes cycle",
          READ_SYSREG(pmccntr_el0) == before);
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) | 1);
}

static void test_cycle(void)
{
    uint64_t before;

    reset(counters, PMCR_E | PMCR_FZO, 0, MDCR_SPME);
    WRITE_SYSREG(pmovsset_el0, 1);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("FZO DP zero leaves cycle running",
          READ_SYSREG(pmccntr_el0) > before);
    WRITE_SYSREG(pmcr_el0, PMCR_E | PMCR_LC | PMCR_FZO | PMCR_DP);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("FZO DP one freezes cycle", READ_SYSREG(pmccntr_el0) == before);
    WRITE_SYSREG(pmovsclr_el0, 1);
    work();
    check("clearing flag resumes cycle", READ_SYSREG(pmccntr_el0) > before);
    WRITE_SYSREG(pmovsset_el0, CYCLE);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("cycle overflow flag cannot freeze events", counter(0) == 1);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("cycle overflow flag cannot freeze cycle",
          READ_SYSREG(pmccntr_el0) > before);

    reset(1, PMCR_E | PMCR_DP, MDCR_HPME | MDCR_HPMFZO, MDCR_SPME);
    WRITE_SYSREG(pmovsset_el0, 2);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("HPMFZO never freezes cycle", READ_SYSREG(pmccntr_el0) > before);
}

static void test_el3(void)
{
    uint64_t before;

    reset(1, PMCR_E, MDCR_HPME, MDCR_SPME | MDCR_MPMX);
    WRITE_SYSREG(pmswinc_el0, 3);
    check("MPMX prohibits lower events at EL3", counter(0) == 0);
    check("SPME permits upper events with MPMX", counter(1) == 1);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("MPMX DP zero leaves cycle running",
          READ_SYSREG(pmccntr_el0) > before);
    WRITE_SYSREG(pmcr_el0, PMCR_E | PMCR_LC | PMCR_DP);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("MPMX DP one prohibits cycle", READ_SYSREG(pmccntr_el0) == before);
    WRITE_SYSREG(mdcr_el3, MDCR_MPMX);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("SPME zero prohibits upper with MPMX", counter(1) == 1);
    WRITE_SYSREG(mdcr_el3, MDCR_SPME);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("clearing MPMX resumes EL3 events", counter(0) == 1);

    reset(counters, PMCR_E, 0, MDCR_SPME | MDCR_MCCD);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("MCCD prohibits cycle with DP zero",
          READ_SYSREG(pmccntr_el0) == before);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("MCCD leaves events running", counter(0) == 1);
    WRITE_SYSREG(mdcr_el3, MDCR_SPME);
    work();
    check("clearing MCCD resumes cycle", READ_SYSREG(pmccntr_el0) > before);
    WRITE_SYSREG(mdcr_el3, MDCR_SPME | MDCR_SCCD);
    before = READ_SYSREG(pmccntr_el0);
    work();
    check("SCCD prohibits cycle at EL3", READ_SYSREG(pmccntr_el0) == before);
    WRITE_SYSREG(mdcr_el3, MDCR_SPME);
    work();
    check("clearing SCCD resumes cycle", READ_SYSREG(pmccntr_el0) > before);
}

static void test_timed_event(unsigned int event)
{
    uint64_t before, after;

    reset(counters, PMCR_E | PMCR_FZO, 0, MDCR_SPME);
    WRITE_SYSREG(pmcntenclr_el0, 1);
    set_event(0, event);
    set_counter(0, UINT32_MAX - 8);
    WRITE_SYSREG(pmcntenset_el0, 1);
    work();
    check("timed event overflow sets flag", READ_SYSREG(pmovsclr_el0) & 1);
    before = counter(0);
    work();
    check("timed event freezes itself", counter(0) == before);
    WRITE_SYSREG(pmswinc_el0, 2);
    check("timed event freezes software sibling", counter(1) == 0);
    WRITE_SYSREG(pmovsclr_el0, 1);
    work();
    after = counter(0);
    check("timed event resumes without counting frozen time",
          after > before && after - before < 1000);
}

static void test_secure_el1(void)
{
    reset(counters, PMCR_E, 0, MDCR_MPMX);
    secure_increment();
    check("MPMX permits secure EL1 events with SPME zero", counter(0) == 1);
    WRITE_SYSREG(mdcr_el3, 0);
    secure_increment();
    check("MPMX zero SPME zero prohibits secure EL1 events", counter(0) == 1);
    WRITE_SYSREG(mdcr_el3, MDCR_SPME);
    secure_increment();
    check("SPME permits secure EL1 events", counter(0) == 2);
}

static void test_irq(void)
{
    /* virt GICv3 redistributor zero, SGI frame, GICR_ISPENDR0. */
    volatile uint32_t *pending = (void *)0x080b0200;
    const uint32_t pmu_ppi = 1U << 23;

    reset(counters, PMCR_E | PMCR_FZO, 0, MDCR_SPME);
    check("PMU PPI initially low", !(*pending & pmu_ppi));
    WRITE_SYSREG(pmintenset_el1, 1);
    set_counter(0, UINT32_MAX);
    WRITE_SYSREG(pmswinc_el0, 1);
    check("overflow asserts PMU PPI23", *pending & pmu_ppi);
    WRITE_SYSREG(pmintenclr_el1, 1);
    check("masking interrupt deasserts PPI23", !(*pending & pmu_ppi));
    WRITE_SYSREG(pmswinc_el0, 2);
    check("masking interrupt does not unfreeze", counter(1) == 0);
    WRITE_SYSREG(pmintenset_el1, 1);
    check("unmasking pending overflow asserts PPI23", *pending & pmu_ppi);
    WRITE_SYSREG(pmovsclr_el0, 1);
    check("clearing overflow deasserts PPI23", !(*pending & pmu_ppi));
    WRITE_SYSREG(pmswinc_el0, 2);
    check("clearing interrupt resumes counter", counter(1) == 1);
}

int main(void)
{
    unsigned int version = (READ_SYSREG(id_aa64dfr0_el1) >> 8) & 15;

    check("booted at EL3", READ_SYSREG(CurrentEL) == 12);
    counters = (READ_SYSREG(pmcr_el0) >> 11) & 31;
    check("at least two event counters", counters >= 2);
    if (failures) {
        return 1;
    }
    /* Make EL2 controls effective while retaining execution at EL3. */
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) | 1 | (1ULL << 10));
#ifdef PMUV3P5_COMPAT
    check("PMUv3p5 CPU", version == 6);
    {
        reset(counters, PMCR_E | PMCR_FZO, MDCR_HPMFZO,
              MDCR_SPME | MDCR_MPMX | MDCR_MCCD);
        check("pre-v3p7 FZO is RES0", !(READ_SYSREG(pmcr_el0) & PMCR_FZO));
        check("pre-v3p7 HPMFZO is RES0",
              !(READ_SYSREG(mdcr_el2) & MDCR_HPMFZO));
        check("pre-v3p7 MPMX MCCD are RES0",
              !(READ_SYSREG(mdcr_el3) & (MDCR_MPMX | MDCR_MCCD)));
        WRITE_SYSREG(pmovsset_el0, 1);
        WRITE_SYSREG(pmswinc_el0, 2);
        check("pre-v3p7 overflow does not freeze", counter(1) == 1);
    }
#else
    check("PMUv3p7 CPU", version >= 7);
    if (version >= 7) {
        test_freeze();
        test_groups();
        test_cycle();
        test_el3();
        test_secure_el1();
        test_timed_event(0x11); /* CPU_CYCLES */
        test_timed_event(0x08); /* INST_RETIRED */
        test_irq();
    }
#endif
    ml_printf("PMUv3p7: version=%u checks=%u failures=%u\n",
              version, checks, failures);
    return failures != 0;
}
