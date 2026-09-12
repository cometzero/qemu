/*
 * Cortex-A720AE pseudo faults and their architectural delivery paths.
 * Run on virt with EL3, GICv3 and -icount shift=0.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

#define READ_SYSREG(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE_SYSREG(reg, val) do { \
    uint64_t v = (val); \
    asm volatile("msr " #reg ", %0; isb" : : "r"(v) : "memory"); \
} while (0)
/* Volatile accesses issue actual GIC register reads and writes. */
#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define FHI (1U << 17)

static unsigned int checks, failures;
/* Assembly exception handlers update these asynchronously. */
static volatile uint64_t irq_count, irq_id, serror_count, serror_esr;

/* The handlers preserve every register they modify, including NZCV. */
asm(".pushsection .text\n"
    ".balign 2048\n"
    "inject_vectors:\n"
    ".set slot, 0\n .rept 16\n"
    ".if (slot % 4) == 3\n b inject_serror\n"
    ".elseif (slot % 4) == 1 || (slot % 4) == 2\n b inject_irq\n"
    ".else\n b .\n .endif\n"
    ".balign 128\n .set slot, slot + 1\n .endr\n"
    "inject_serror:\n"
    "stp x0, x1, [sp, #-16]!\n"
    "adrp x0, serror_esr\n add x0, x0, :lo12:serror_esr\n"
    "mrs x1, esr_el3\n str x1, [x0]\n"
    "adrp x0, serror_count\n add x0, x0, :lo12:serror_count\n"
    "ldr x1, [x0]\n add x1, x1, #1\n str x1, [x0]\n"
    "ldp x0, x1, [sp], #16\n eret\n"
    "inject_irq:\n"
    "stp x0, x1, [sp, #-16]!\n"
    "mrs x1, S3_0_C12_C8_0\n" /* ICC_IAR0_EL1 */
    "adrp x0, irq_id\n add x0, x0, :lo12:irq_id\n str x1, [x0]\n"
    "mrs x0, S3_0_C5_C4_2\n msr S3_0_C5_C4_2, x0\n"
    "dsb sy\n msr S3_0_C12_C8_1, x1\n isb\n" /* EOIR0 */
    "adrp x0, irq_count\n add x0, x0, :lo12:irq_count\n"
    "ldr x1, [x0]\n add x1, x1, #1\n str x1, [x0]\n"
    "ldp x0, x1, [sp], #16\n eret\n"
    ".popsection\n");
static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        ml_printf("FAIL: %s actual=%lx expected=%lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
        failures++;
    }
}

static void wait_fault(void)
{
    /* Bounded execution advances the virtual clock without a host timer. */
    asm volatile(".rept 4096; nop; .endr" : : : "memory");
}

static void reset_record(uint64_t ctlr, uint64_t misc)
{
    WRITE_SYSREG(S3_0_C5_C4_5, 0);
    WRITE_SYSREG(S3_0_C5_C4_2, UINT64_MAX);
    WRITE_SYSREG(S3_0_C5_C4_2, 0);
    WRITE_SYSREG(S3_0_C5_C5_0, misc);
    WRITE_SYSREG(S3_0_C5_C4_1, ctlr);
}

static void inject(uint64_t kind)
{
    WRITE_SYSREG(S3_0_C5_C4_6, 64);
    WRITE_SYSREG(S3_0_C5_C4_5, 0x80001000 | kind);
    wait_fault();
}

static void test_records(void)
{
    reset_record(0, 0);
    inject(0x40);
    check("ED disabled suppresses CE", READ_SYSREG(S3_0_C5_C4_2), 0);
    reset_record(1, 0x0200810000000001ULL);
    inject(0x40);
    check("CE status", READ_SYSREG(S3_0_C5_C4_2), 0x46000012);
    check("CE repeat count", READ_SYSREG(S3_0_C5_C5_0),
          0x0200810100000001ULL);
    wait_fault();
    check("countdown is one shot", READ_SYSREG(S3_0_C5_C5_0),
          0x0200810100000001ULL);
    inject(0x40);
    check("rearming countdown increments repeat count",
          READ_SYSREG(S3_0_C5_C5_0), 0x0200810200000001ULL);

    reset_record(0x101, 0x0200007f00000001ULL);
    inject(0x40);
    check("CE overflow status", READ_SYSREG(S3_0_C5_C4_2), 0x4e000012);
    check("CE overflow count", READ_SYSREG(S3_0_C5_C5_0),
          0x0200008000000001ULL);
    check("overflow asserts FHI", MMIO32(0x080b0200) & FHI, FHI);
    WRITE_SYSREG(S3_0_C5_C4_1, 1);
    check("CFI clear deasserts FHI", MMIO32(0x080b0200) & FHI, 0);
    WRITE_SYSREG(S3_0_C5_C4_1, 0x101);
    check("CFI reenable asserts FHI", MMIO32(0x080b0200) & FHI, FHI);
    WRITE_SYSREG(S3_0_C5_C5_0, 0x0200000000000001ULL);
    check("clearing repeat counter overflow deasserts FHI",
          MMIO32(0x080b0200) & FHI, 0);
    check("counter clear preserves STATUS OF",
          READ_SYSREG(S3_0_C5_C4_2), 0x4e000012);
    WRITE_SYSREG(S3_0_C5_C5_0, 0x0200800000000001ULL);
    check("other counter overflow asserts FHI",
          MMIO32(0x080b0200) & FHI, FHI);
    WRITE_SYSREG(S3_0_C5_C5_0, 0x0200000000000001ULL);
    check("clearing other counter overflow deasserts FHI",
          MMIO32(0x080b0200) & FHI, 0);
    WRITE_SYSREG(S3_0_C5_C4_2, READ_SYSREG(S3_0_C5_C4_2));
    check("record clear deasserts FHI", MMIO32(0x080b0200) & FHI, 0);

    reset_record(9, 0);
    inject(0x20);
    check("DE status", READ_SYSREG(S3_0_C5_C4_2), 0x40800012);
    check("DE asserts FHI", MMIO32(0x080b0200) & FHI, FHI);
    WRITE_SYSREG(S3_0_C5_C5_0, 0x02007f0000000001ULL);
    inject(0x40);
    check("CE after DE preserves higher priority syndrome",
          READ_SYSREG(S3_0_C5_C4_2), 0x4a800012);
    check("other corrected-error counter overflow",
          READ_SYSREG(S3_0_C5_C5_0), 0x0200800000000001ULL);
    WRITE_SYSREG(S3_0_C5_C4_2, UINT64_MAX);
    check("valid flags clear leaves writable syndrome",
          READ_SYSREG(S3_0_C5_C4_2), 0x1f1f);
    check("DE clear deasserts FHI", MMIO32(0x080b0200) & FHI, 0);

    reset_record(0x101, 0);
    inject(0x20);
    inject(0x20);
    check("repeated DE sets STATUS OF", READ_SYSREG(S3_0_C5_C4_2),
          0x48800012);
    check("CFI alone does not report repeated DE",
          MMIO32(0x080b0200) & FHI, 0);
    reset_record(0x101, 0);
    inject(2);
    inject(2);
    check("repeated UC sets STATUS OF", READ_SYSREG(S3_0_C5_C4_2),
          0x68000012);
    check("CFI alone does not report repeated UC",
          MMIO32(0x080b0200) & FHI, 0);
    /* Consume the masked SError before the dedicated delivery tests. */
    asm volatile("hint #16" : : : "memory");
    WRITE_SYSREG(S3_0_C12_C1_1, 0);
}

static void test_serror(void)
{
    reset_record(9, 0);
    inject(2);
    check("UC status", READ_SYSREG(S3_0_C5_C4_2), 0x60000012);
    check("UC asserts FHI", MMIO32(0x080b0200) & FHI, FHI);
    check("masked SError has no handler entry", serror_count, 0);
    asm volatile("hint #16" : : : "memory"); /* ESB */
    check("ESB defers syndrome into DISR", READ_SYSREG(S3_0_C12_C1_1),
          0x80000211);
    asm volatile("msr daifclr, #4" : : : "memory");
    wait_fault();
    check("ESB consumes pending physical SError", serror_count, 0);
    reset_record(1, 0);
    inject(2);
    check("unmasked physical SError handler entered", serror_count, 1);
    check("physical SError EC and ISS", serror_esr & 0xffffffffULL,
          0xbe000211);
    wait_fault();
    check("physical SError delivered once", serror_count, 1);
    asm volatile("msr daifset, #4" : : : "memory");
    reset_record(0, 0);
}

static void test_fhi_handler(void)
{
    unsigned int n;

    /* Secure Group 0 PPI17; virt redistributor zero. */
    MMIO32(0x080a0014) = 0; /* GICR_WAKER */
    for (n = 0; n < 10000 && (MMIO32(0x080a0014) & 4); n++) {
        asm volatile("nop");
    }
    check("redistributor awake", MMIO32(0x080a0014) & 4, 0);
    MMIO32(0x080b0080) &= ~FHI; /* IGROUPR0 */
    MMIO32(0x080b0d00) &= ~FHI; /* IGRPMODR0 */
    MMIO32(0x080b0100) = FHI; /* ISENABLER0 */
    MMIO32(0x08000000) = 0x31; /* ARE_S, ARE_NS, EnableGrp0 */
    WRITE_SYSREG(S3_6_C12_C12_5, 0xf); /* ICC_SRE_EL3 */
    WRITE_SYSREG(S3_0_C4_C6_0, 0xff); /* ICC_PMR_EL1 */
    WRITE_SYSREG(S3_0_C12_C12_6, 1); /* ICC_IGRPEN0_EL1 */
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) | 4); /* FIQ to EL3 */
    reset_record(9, 0);
    asm volatile("msr daifclr, #3" : : : "memory");
    inject(0x20);
    asm volatile("msr daifset, #3" : : : "memory");
    check("FHI enters actual Group0 handler", irq_count, 1);
    check("FHI handler acknowledges PPI17", irq_id, 17);
    check("handler clear deasserts FHI", MMIO32(0x080b0200) & FHI, 0);
    check("EOI clears active PPI17", MMIO32(0x080b0300) & FHI, 0);
}

int main(void)
{
    uint64_t old_vectors = READ_SYSREG(vbar_el3);
    uint64_t old_scr = READ_SYSREG(scr_el3);
    uintptr_t vectors;

    check("test starts at EL3", READ_SYSREG(CurrentEL), 12);
    asm volatile("msr daifset, #7" : : : "memory");
    asm volatile("adr %0, inject_vectors" : "=r"(vectors));
    WRITE_SYSREG(vbar_el3, vectors);
    WRITE_SYSREG(scr_el3, old_scr | 8); /* Route physical SError to EL3. */
    WRITE_SYSREG(S3_0_C5_C3_1, 1);
    test_records();
    test_serror();
    test_fhi_handler();
    reset_record(0, 0);
    WRITE_SYSREG(vbar_el3, old_vectors);
    WRITE_SYSREG(scr_el3, old_scr);
    ml_printf("A720AE RAS injection: checks=%u failures=%u\n",
              checks, failures);
    return failures != 0;
}
