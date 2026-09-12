/*
 * DSU-120AE shared control, PMU and RAS programming model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

#define READ(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE(reg, value) do { uint64_t v = (value); \
    asm volatile("msr " #reg ", %0; isb" :: "r"(v) : "memory"); \
} while (0)
#define RAS 0x0b100000UL
#define CONTROL 0x0b101000UL
#define PMU 0x0b102000UL
/* MMIO must preserve access width and ordering at the device boundary. */
#define R64(base, off) (*(volatile uint64_t *)((base) + (off)))
/* A 32-bit access tests the partial-register alias independently. */
#define R32(base, off) (*(volatile uint32_t *)((base) + (off)))

static unsigned int checks, failures;
/* CPU1 publishes its observations before setting the final flag. */
static volatile uint64_t secondary[4] __attribute__((used));
static uint64_t trap_esr[3] __attribute__((used));

asm(".pushsection .text\n"
    ".balign 2048\ndsu_vectors_el1:\n"
    ".rept 4\n b .\n .balign 128\n .endr\n"
    "b dsu_trap_el1\n .balign 128\n"
    ".rept 11\n b .\n .balign 128\n .endr\n"
    ".balign 2048\ndsu_vectors_el2:\n"
    ".rept 8\n b .\n .balign 128\n .endr\n"
    "b dsu_trap_el2\n .balign 128\n"
    ".rept 7\n b .\n .balign 128\n .endr\n"
    ".balign 2048\ndsu_vectors_el3:\n"
    ".rept 8\n b .\n .balign 128\n .endr\n"
    "b dsu_trap_el3\n .balign 128\n"
    ".rept 7\n b .\n .balign 128\n .endr\n"
    "dsu_probe:\n"
    "stp x19, x20, [sp, #-32]!\n stp x29, x30, [sp, #16]\n"
    "mrs x19, vbar_el3\n mrs x20, vbar_el2\n"
    "adr x9, dsu_vectors_el3\n msr vbar_el3, x9\n"
    "adr x9, dsu_vectors_el2\n msr vbar_el2, x9\n"
    "mov x9, #0x3c5\n msr spsr_el3, x9\n"
    "adr x9, dsu_probe_el1\n msr elr_el3, x9\n isb\n eret\n"
    "dsu_probe_el1:\n"
    "cmp x0, #1\n b.eq 1f\n cmp x0, #2\n b.eq 2f\n"
    "mrs x0, S3_0_C15_C3_1\n b 3f\n"
    "1: msr S3_0_C15_C3_4, xzr\n b 3f\n"
    "2: mov x9, #0xb100000\n add x9, x9, #0x2000\n"
    "ldr w0, [x9, #0xe00]\n"
    "3: dsu_probe_done: mrs x9, S3_0_C5_C3_0\n b .\n"
    "dsu_trap_el1:\n"
    "mrs x9, esr_el1\n"
    "adrp x10, trap_esr\n add x10, x10, :lo12:trap_esr\n"
    "str x9, [x10, #16]\n"
    "mrs x9, elr_el1\n add x9, x9, #4\n msr elr_el1, x9\n eret\n"
    "dsu_trap_el2:\n"
    "mrs x9, esr_el2\n"
    "adrp x10, trap_esr\n add x10, x10, :lo12:trap_esr\n"
    "str x9, [x10]\n"
    "mrs x9, elr_el2\n add x9, x9, #4\n msr elr_el2, x9\n eret\n"
    "dsu_trap_el3:\n"
    "mrs x9, elr_el3\n adr x10, dsu_probe_done\n"
    "cmp x9, x10\n b.eq dsu_probe_return\n"
    "mrs x9, esr_el3\n lsr x10, x9, #26\n"
    "cmp x10, #0x17\n b.eq dsu_probe_return\n"
    "adrp x10, trap_esr\n add x10, x10, :lo12:trap_esr\n"
    "str x9, [x10, #8]\n"
    "mrs x9, elr_el3\n add x9, x9, #4\n msr elr_el3, x9\n eret\n"
    "dsu_probe_return:\n"
    "msr vbar_el3, x19\n msr vbar_el2, x20\n isb\n"
    "ldp x29, x30, [sp, #16]\n ldp x19, x20, [sp], #32\n ret\n"
    ".popsection\n");

asm(".pushsection .text\n"
    ".balign 4\ndsu_secondary:\n"
    "adrp x1, secondary\n add x1, x1, :lo12:secondary\n"
    "mrs x2, S3_0_C15_C3_1\n str x2, [x1, #8]\n"
    "mrs x2, S3_0_C15_C6_2\n str x2, [x1, #16]\n"
    "mov x2, #0xb100000\n add x2, x2, #0x2000\n"
    "mov x3, #0x4567\n str x3, [x2, #32]\n"
    "mov x2, #0xb100000\n add x2, x2, #0x1000\n"
    "ldr x2, [x2]\n str x2, [x1, #24]\n"
    "dsb sy\n mov x2, #1\n str x2, [x1]\n"
    "1: wfi\n b 1b\n"
    ".balign 2048\ndsu_psci_vectors:\n"
    ".rept 8\n b .\n .balign 128\n .endr\n"
    "b dsu_psci_return\n .balign 128\n"
    ".rept 7\n b .\n .balign 128\n .endr\n"
    "dsu_psci_call:\n"
    "stp x19, x20, [sp, #-32]!\n str x30, [sp, #16]\n"
    "mrs x19, scr_el3\n mrs x20, vbar_el3\n"
    "adr x9, dsu_psci_vectors\n msr vbar_el3, x9\n"
    "mov x9, #0x8401\n orr x9, x19, x9\n"
    "bic x9, x9, #0x80\n msr scr_el3, x9\n"
    "mov x9, #0x3c9\n msr spsr_el3, x9\n"
    "adr x9, dsu_psci_ns\n msr elr_el3, x9\n isb\n eret\n"
    "dsu_psci_ns:\n smc #0\n"
    "mrs x9, S3_0_C5_C3_0\n b .\n"
    "dsu_psci_return:\n"
    "mrs x9, esr_el3\n lsr x9, x9, #26\n"
    "cmp x9, #0x18\n b.ne .\n"
    "msr scr_el3, x19\n msr vbar_el3, x20\n isb\n"
    "ldr x30, [sp, #16]\n ldp x19, x20, [sp], #32\n ret\n"
    ".popsection\n");

static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        failures++;
        ml_printf("FAIL %s: %lx != %lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
    }
}

static void advance(void)
{
    asm volatile(".rept 4096; nop; .endr" : : : "memory");
}

static void control_checks(void)
{
    unsigned int timeout;
    register uint64_t x0 asm("x0");
    register uint64_t x1 asm("x1");
    register uint64_t x2 asm("x2");
    register uint64_t x3 asm("x3");

    check("cluster r0p1 IDR", READ(S3_0_C15_C3_1), 1);
    check("cluster IDR alias", R64(CONTROL, 0), 1);
    check("cluster core count", READ(S3_0_C15_C3_0) & 0xff, 0x11);
    check("cluster ECTLR reset", READ(S3_0_C15_C3_4), 0x340000000552ULL);
    WRITE(S3_0_C15_C3_4, UINT64_MAX);
    check("cluster ECTLR mask", R64(CONTROL, 0x60), 0x3c00001f87f2ULL);
    R64(CONTROL, 0x48) = UINT64_MAX;
    check("cluster QOS alias mask", READ(S3_0_C15_C4_4), 0xffff);
    WRITE(S3_0_C15_C4_0, 0x123456789abcdef0ULL);
    check("cluster threshold mask", R64(CONTROL, 0x28), 0x9abcdef0);
    R32(CONTROL, 0x28) = 0x12345678;
    check("cluster threshold MMIO write", READ(S3_0_C15_C4_0), 0x12345678);
    WRITE(S3_0_C15_C5_5, 4);
    WRITE(S3_0_C15_C6_2, 0x1234);
    WRITE(scr_el3, READ(scr_el3) | (1ULL << 10) | (1ULL << 21));
    WRITE(hcr_el2, 1ULL << 31);
    x0 = 0xc4000003;
    x1 = 1;
    x2 = x3 = 0;
    asm volatile("adr x2, dsu_secondary; bl dsu_psci_call"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :: "x9", "x30", "cc", "memory");
    check("CPU_ON", x0, 0);
    for (timeout = 0; timeout < 1000000 && !secondary[0]; timeout++) {
        asm volatile("yield" : : : "memory");
    }
    check("secondary completed", secondary[0], 1);
    check("secondary shared IDR", secondary[1], 1);
    check("secondary shared counter", secondary[2], 0x1234);
    check("NS control inaccessible", secondary[3], 0);
    check("PMU selector cluster shared", READ(S3_0_C15_C5_5), 4);
    check("secondary write shared counter", R64(PMU, 32), 0x4567);
}

static uint64_t access_probe(unsigned int operation)
{
    register uint64_t value asm("x0") = operation;

    trap_esr[0] = trap_esr[1] = trap_esr[2] = 0;
    asm volatile("bl dsu_probe" : "+r"(value) ::
                 "x9", "x10", "x30", "cc", "memory");
    return value;
}

static void access_checks(void)
{
    uint64_t scr = READ(scr_el3), hcr = READ(hcr_el2);
    uint64_t actlr2 = READ(actlr_el2), actlr3 = READ(actlr_el3);
    uint64_t sctlr1, vbar1, vectors;

    WRITE(scr_el3, (scr | 0x8401) & ~0x80ULL);
    sctlr1 = READ(sctlr_el1);
    vbar1 = READ(vbar_el1);
    asm volatile("adr %0, dsu_vectors_el1" : "=r"(vectors));
    WRITE(vbar_el1, vectors);
    WRITE(sctlr_el1, sctlr1 & ~1ULL);
    WRITE(hcr_el2, 1ULL << 31);
    check("NS EL1 cluster read", access_probe(0), 1);
    check("NS EL1 read no trap", trap_esr[0] | trap_esr[1], 0);
    WRITE(hcr_el2, (1ULL << 31) | (1ULL << 20));
    access_probe(0);
    check("TIDCP read traps EL2", trap_esr[0] >> 26, 0x18);
    WRITE(hcr_el2, 1ULL << 31);
    WRITE(actlr_el2, 0);
    WRITE(actlr_el3, 0);
    access_probe(1);
    check("ECTLR write gate EL2", trap_esr[0] >> 26, 0x18);
    WRITE(actlr_el2, 2);
    access_probe(1);
    check("ECTLR write gate EL3", trap_esr[1] >> 26, 0x18);
    WRITE(actlr_el3, 2);
    access_probe(1);
    check("ECTLR permitted write", trap_esr[0] | trap_esr[1], 0);
    WRITE(S3_6_C15_C6_3, 0);
    check("NS PMU MMIO permitted", access_probe(2), 0x603f05);
    WRITE(S3_6_C15_C6_3, 2);
    WRITE(scr_el3, READ(scr_el3) | 8);
    access_probe(2);
    check("EPMAD causes external abort", trap_esr[2] >> 26, 0x25);
    check("EPMAD abort DFSC", trap_esr[2] & 0x3f, 0x10);
    WRITE(S3_6_C15_C6_3, 0);
    WRITE(actlr_el2, actlr2);
    WRITE(actlr_el3, actlr3);
    WRITE(hcr_el2, hcr);
    WRITE(sctlr_el1, sctlr1);
    WRITE(vbar_el1, vbar1);
    WRITE(scr_el3, scr);
}

static void ras_checks(void)
{
    WRITE(S3_0_C5_C3_1, 0);
    R64(RAS, 8) = UINT64_MAX;
    check("strict RAS control mask", READ(S3_0_C5_C4_1), 0x210d);
    R64(RAS, 8) = 0;
    check("strict ED is writable", READ(S3_0_C5_C4_1), 0);
    R64(RAS, 0x18) = UINT64_MAX;
    check("strict ADDR RAZ", READ(S3_0_C5_C4_3), 0);
    R64(RAS, 0x10) = UINT32_MAX;
    R64(RAS, 0x10) = 0x321;
    R64(RAS, 0x20) = 0x1204;
    R64(RAS, 0x810) = 32;
    R64(RAS, 0x808) = 0x80001040;
    advance();
    check("ED disables logging", R64(RAS, 0x10) & (1ULL << 30), 0);
    R64(RAS, 8) = 1;
    R64(RAS, 0x808) = 0x80001040;
    advance();
    check("PFG preserves seeded syndrome", R64(RAS, 0x10) & 0xffff, 0x321);
    check("PFG preserves seeded location", R64(RAS, 0x20) & UINT32_MAX,
          0x1204);
    check("strict AV remains clear", R64(RAS, 0x10) & (1ULL << 31), 0);
    check("PFG logged CE", R64(RAS, 0x10) & (1ULL << 30), 1ULL << 30);
    R64(RAS, 0x10) = UINT32_MAX;
    R64(RAS, 0x808) = 0;
}

static void pmu_checks(void)
{
    unsigned int i;
    uint64_t before, after;

    check("six counters", (READ(S3_0_C15_C5_0) >> 11) & 0x1f, 6);
    check("PMU configuration", R32(PMU, 0xe00), 0x603f05);
    check("PMU IIDR", R32(PMU, 0xe08), 0x4ec0143b);
    WRITE(S3_6_C15_C6_3, 1);
    WRITE(S3_0_C15_C5_0, 0);
    for (i = 0; i < 6; i++) {
        uint64_t value = 0x1234567800000000ULL + i;

        WRITE(S3_0_C15_C5_5, i);
        WRITE(S3_0_C15_C6_2, value);
        check("64-bit counter MMIO alias", R64(PMU, i * 8), value);
        R32(PMU, i * 8 + 4) = 0xabcdef01;
        check("32-bit upper alias", READ(S3_0_C15_C6_2),
              0xabcdef0100000000ULL + i);
    }
    WRITE(S3_0_C15_C5_5, 31);
    WRITE(S3_0_C15_C6_2, UINT64_MAX);
    check("invalid selector RAZ", READ(S3_0_C15_C6_2), 0);
    WRITE(S3_0_C15_C6_0, UINT64_MAX);
    check("dedicated cycle counter RAZ", READ(S3_0_C15_C6_0), 0);
    WRITE(S3_0_C15_C5_3, 4);
    WRITE(S3_0_C15_C5_0, 2);
    check("internal PMCR P is RES0", R64(PMU, 40),
          0xabcdef0100000005ULL);
    R32(PMU, 0xe04) = 2;
    check("external PMCR P resets counters", R64(PMU, 40), 0);
    check("external PMCR P preserves overflow", READ(S3_0_C15_C5_3), 4);
    WRITE(S3_0_C15_C5_4, 4);
    WRITE(S3_0_C15_C5_1, UINT64_MAX);
    check("count enable mask", READ(S3_0_C15_C5_1), 0x3f);
    WRITE(S3_0_C15_C5_2, UINT64_MAX);
    check("count disable alias", R32(PMU, 0xc00), 0);
    WRITE(S3_0_C15_C5_5, 0);
    WRITE(S3_0_C15_C6_1, 0x11);
    WRITE(S3_0_C15_C6_2, 0);
    WRITE(S3_0_C15_C5_1, 1);
    advance();
    check("PMCR E clear stops counting", READ(S3_0_C15_C6_2), 0);
    WRITE(S3_0_C15_C5_0, 1);
    before = READ(S3_0_C15_C6_2);
    advance();
    after = READ(S3_0_C15_C6_2);
    check("cycle event advances", after > before, 1);
    WRITE(S3_0_C15_C5_0, 0);
    before = READ(S3_0_C15_C6_2);
    advance();
    check("disabled counter stable", READ(S3_0_C15_C6_2), before);
    R32(PMU, 0xe30) = 1;
    check("snapshot counter", R64(PMU, 0x600), before);
    check("snapshot captured flag", R32(PMU, 0x638), 0);
    R64(PMU, 16) = 55;
    R32(PMU, 0xe38) = 4;
    WRITE(S3_0_C15_C5_3, 4);
    R32(PMU, 0xe30) = 1;
    check("snapshot precedes reset", R64(PMU, 0x610), 55);
    check("snapshot selected reset", R64(PMU, 16), 0);
    check("snapshot preserves old overflow", R32(PMU, 0x640), 4);
    check("snapshot clears selected overflow", READ(S3_0_C15_C5_3), 0);
    WRITE(S3_0_C15_C6_2, UINT64_MAX - 32);
    WRITE(S3_0_C15_C5_6, 1);
    WRITE(S3_0_C15_C5_0, 0x201);
    advance();
    check("overflow status", READ(S3_0_C15_C5_3) & 1, 1);
    before = READ(S3_0_C15_C6_2);
    advance();
    check("FZO freezes counter", READ(S3_0_C15_C6_2), before);
    check("PMU SPI pending", R32(0x08000000UL, 0x218) & (1 << 16),
          1 << 16);
    WRITE(S3_0_C15_C5_4, 1);
    check("overflow clear", READ(S3_0_C15_C5_3), 0);
    R32(0x08000000UL, 0x298) = 1 << 16;
    check("PMU SPI deasserts", R32(0x08000000UL, 0x218) & (1 << 16), 0);
    advance();
    check("overflow clear unfreezes", READ(S3_0_C15_C6_2) > before, 1);
    WRITE(S3_0_C15_C5_0, 0);
    WRITE(S3_0_C15_C6_2, 0x123456789abcdef0ULL);
    WRITE(S3_0_C15_C5_2, 0x3f);
    R64(PMU, 8) = UINT64_MAX - 100000;
    R32(PMU, 0x404) = 0x11;
    WRITE(S3_0_C15_C5_1, 2);
    WRITE(S3_0_C15_C5_6, 2);
    WRITE(S3_0_C15_C5_0, 0x201);
    asm volatile("nop" : : : "memory"); /* DSU120AE_MIGRATION_CHECKPOINT */
    check("counter survives migration", READ(S3_0_C15_C6_2),
          0x123456789abcdef0ULL);
    check("counter MMIO survives migration", R64(PMU, 0),
          0x123456789abcdef0ULL);
    check("PMMDCR survives migration", READ(S3_6_C15_C6_3), 1);
    check("snapshot survives migration", R64(PMU, 0x600) > 0, 1);
    check("snapshot reset mask survives", R32(PMU, 0xe38), 4);
    for (i = 0; i < 32; i++) {
        advance();
    }
    check("migrated running counter overflows", READ(S3_0_C15_C5_3), 2);
    check("migrated overflow raises SPI", R32(0x08000000UL, 0x218) &
          (1 << 16), 1 << 16);
    before = R64(PMU, 8);
    advance();
    check("migrated FZO freezes counter", R64(PMU, 8), before);
    WRITE(S3_0_C15_C5_0, 0);
    WRITE(S3_0_C15_C5_4, 2);
}

int main(void)
{
    check("EL3 boot", READ(CurrentEL), 12);
    control_checks();
    access_checks();
    ras_checks();
    pmu_checks();
    ml_printf("DSU120AE: checks=%u failures=%u\n", checks, failures);
    ml_printf("DSU120AE_RESULT=%s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
