/*
 * A720AE utility-bus aliases, shared DSU, and pending fault migration.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

#define READ(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE(reg, value) do { uint64_t v = (value); \
    asm volatile("msr " #reg ", %0; isb" :: "r"(v) : "memory"); \
} while (0)
#define DSU 0x0b100000UL
#define CORE0 0x0b101000UL
#define CORE1 0x0b102000UL
/* Volatile MMIO accesses must reach the modeled hardware on every operation. */
#define MMIO64(base, off) (*(volatile uint64_t *)((base) + (off)))
/* The 32-bit access width is part of the utility-bus alias test. */
#define MMIO32(base, off) (*(volatile uint32_t *)((base) + (off)))

/* CPU1's assembly updates this shared handshake, ordered by its DSB. */
static volatile uint64_t secondary[4] __attribute__((used));
static unsigned int checks, failures;

/* PSCI starts CPU1 at Non-secure EL2. No stack or C runtime is needed. */
asm(".pushsection .text\n"
    ".balign 4\nras_secondary:\n"
    "adrp x1, secondary\n add x1, x1, :lo12:secondary\n"
    "mrs x2, CurrentEL\n str x2, [x1, #8]\n"
    "msr S3_0_C5_C3_1, xzr\n isb\n"
    "mrs x2, S3_0_C5_C4_1\n str x2, [x1, #16]\n"
    "mov x2, #9\n msr S3_0_C5_C4_1, x2\n"
    "mov x2, #1\n msr S3_0_C5_C3_1, x2\n isb\n"
    "mov x2, #4\n msr S3_0_C5_C4_1, x2\n"
    "mov x2, #0x0b100000\n ldr x3, [x2]\n"
    "str x3, [x1, #24]\n"
    "mov x3, #0x101\n str x3, [x2, #8]\n"
    "dsb sy\n mov x2, #1\n str x2, [x1]\n"
    "1: wfi\n b 1b\n"
    ".balign 2048\nras_psci_vectors:\n"
    ".rept 8\n b .\n .balign 128\n .endr\n"
    "b ras_psci_return\n .balign 128\n"
    ".rept 7\n b .\n .balign 128\n .endr\n"
    "ras_psci_call:\n"
    "stp x19, x20, [sp, #-32]!\n str x30, [sp, #16]\n"
    "mrs x19, scr_el3\n mrs x20, vbar_el3\n"
    "adr x9, ras_psci_vectors\n msr vbar_el3, x9\n"
    "mov x9, #0x8401\n orr x9, x19, x9\n"
    "bic x9, x9, #0x80\n msr scr_el3, x9\n"
    "mov x9, #0x3c9\n msr spsr_el3, x9\n"
    "adr x9, ras_psci_ns\n msr elr_el3, x9\n isb\n eret\n"
    "ras_psci_ns:\n smc #0\n"
    /* SCR.TERR routes this deliberate register access back to EL3. */
    "mrs x9, S3_0_C5_C3_0\n b .\n"
    "ras_psci_return:\n"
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

static uint64_t cpu_on(void)
{
    register uint64_t x0 asm("x0") = 0xc4000003;
    register uint64_t x1 asm("x1") = 1;
    register uint64_t x2 asm("x2") = 0;
    register uint64_t x3 asm("x3") = 0;

    asm volatile("adr x2, ras_secondary; bl ras_psci_call"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :: "x9", "x30", "cc", "memory");
    return x0;
}

static void dsu_inject(uint64_t flags)
{
    MMIO64(DSU, 0x808) = 0;
    MMIO64(DSU, 0x10) = UINT32_MAX;
    MMIO64(DSU, 0x20) = 0;
    MMIO64(DSU, 0x810) = 32;
    MMIO64(DSU, 0x808) = 0x80000000 | flags;
    asm volatile(".rept 16384; nop; .endr" : : : "memory");
}

static void dsu_pfg_checks(void)
{
    WRITE(S3_0_C5_C3_1, 0);
    MMIO64(DSU, 0x808) = 0x3fffffff;
    check("DSU PFG writable fields", MMIO64(DSU, 0x808), 0x15e3);
    MMIO64(DSU, 8) = 1;
    dsu_inject(0x1040);
    check("DSU CE status", MMIO64(DSU, 0x10), 0x46000002);
    check("DSU CE L3 syndrome and counter", MMIO64(DSU, 0x20),
          0x100000004ULL);
    check("DSU PFG shared with sysreg", READ(S3_0_C5_C4_2), 0x46000002);
    check("DSU GSR reports valid", MMIO64(DSU, 0xe00), 1);
    MMIO64(DSU, 0x20) = 0x7f00000000ULL;
    MMIO64(DSU, 0x808) = 0x80001040;
    asm volatile(".rept 16384; nop; .endr" : : : "memory");
    check("DSU CE counter overflows", MMIO64(DSU, 0x20), 0x8000000004ULL);
    check("DSU CE overflow status", MMIO64(DSU, 0x10), 0x4e000002);
    dsu_inject(0x1020);
    check("DSU deferred error", MMIO64(DSU, 0x10), 0x44800002);
    dsu_inject(0x1002);
    check("DSU uncontainable error", MMIO64(DSU, 0x10), 0x64000002);
    dsu_inject(0x1402);
    check("DSU poison flag", MMIO64(DSU, 0x10), 0x64400002);
    dsu_inject(0x1102);
    check("DSU critical snoop-filter syndrome", MMIO64(DSU, 0x10),
          0x64080207);
    MMIO64(DSU, 0x10) = 0x60000000;
    check("DSU clear must acknowledge CI", MMIO64(DSU, 0x10), 0x64080207);
    MMIO64(DSU, 0x10) = UINT32_MAX;
    check("DSU W1C clears group status", MMIO64(DSU, 0xe00), 0);
    MMIO64(DSU, 0x808) = 0;
    WRITE(S3_0_C5_C3_1, 1);
}

int main(void)
{
    unsigned int timeout;

    check("boot EL3", READ(CurrentEL), 12);
    check("DSU FR", MMIO64(DSU, 0), 0x90a9a6);
    check("core FR", MMIO64(CORE0, 0), 0x10a9a2);
    check("core1 FR", MMIO64(CORE1, 0), 0x10a9a2);
    check("core IIDR", MMIO32(CORE0, 0xe10), 0xd890043b);
    check("core DEVID", MMIO32(CORE0, 0xfc8), 1);
    check("core DEVARCH", MMIO32(CORE0, 0xfbc), 0x47710a00);
    check("core0 affinity", MMIO64(CORE0, 0xfa8), 0x80000000);
    check("core1 affinity", MMIO64(CORE1, 0xfa8), 0x80000001);
    check("core PFG capability", MMIO64(CORE0, 0x800), 0x40000062);
    check("DSU PFG capability", MMIO64(DSU, 0x800), 0x60001563);
    WRITE(S3_0_C5_C3_1, 1);
    MMIO64(CORE0, 8) = 0x200000001ULL;
    check("MMIO control visible through sysreg", READ(S3_0_C5_C4_1),
          0x200000001ULL);
    MMIO32(CORE0, 12) = 0;
    check("high word clear preserves low word", READ(S3_0_C5_C4_1), 1);
    MMIO32(CORE0, 12) = 2;
    check("high word set preserves low word", READ(S3_0_C5_C4_1),
          0x200000001ULL);
    WRITE(S3_0_C5_C4_1, 0x101);
    check("sysreg control visible through MMIO", MMIO64(CORE0, 8), 0x101);
    check("core1 control independent", MMIO64(CORE1, 8), 0);
    MMIO64(DSU, 8) = 0x101;
    WRITE(scr_el3, READ(scr_el3) | (1ULL << 10) | (1ULL << 21));
    WRITE(hcr_el2, 1ULL << 31);
    check("CPU_ON succeeds", cpu_on(), 0);
    for (timeout = 0; timeout < 1000000 && !secondary[0]; timeout++) {
        asm volatile("yield" : : : "memory");
    }
    check("secondary completed", secondary[0], 1);
    check("secondary starts at EL2", secondary[1], 8);
    check("secondary reset preserves DSU", secondary[2], 0x101);
    check("NS utility bus reads zero", secondary[3], 0);
    check("shared DSU and NS write ignored", MMIO64(DSU, 8), 9);
    check("secondary has independent core", MMIO64(CORE1, 8), 4);
    check("secondary leaves primary selector", READ(S3_0_C5_C3_1), 1);
    check("secondary leaves primary control", READ(S3_0_C5_C4_1), 0x101);

    WRITE(S3_0_C15_C10_0, 0x12345678);
    WRITE(S3_0_C15_C10_4, 1);
    WRITE(S3_0_C5_C4_1, 1);
    WRITE(S3_0_C5_C5_0, 0x0200810000000001ULL);
    WRITE(S3_0_C5_C4_6, 5000);
    WRITE(S3_0_C5_C4_5, 0x80001040);
    asm volatile("nop" : : : "memory"); /* RAS_MIGRATION_CHECKPOINT */
    check("CLL survives checkpoint", READ(S3_0_C15_C10_0), 0x12345678);
    check("CLL control survives checkpoint", READ(S3_0_C15_C10_4), 1);
    check("core control survives checkpoint", MMIO64(CORE0, 8), 1);
    check("DSU control survives checkpoint", MMIO64(DSU, 8), 9);
    check("core1 control survives checkpoint", MMIO64(CORE1, 8), 4);
    asm volatile(".rept 16384; nop; .endr" : : : "memory");
    check("pending CE delivered", MMIO64(CORE0, 0x10), 0x46000012);
    check("CE increments repeat counter", MMIO64(CORE0, 0x20),
          0x0200810100000001ULL);
    check("core GSR reports valid record", MMIO64(CORE0, 0xe00), 1);
    check("DSU GSR remains clear", MMIO64(DSU, 0xe00), 0);
    check("countdown reload value retained", MMIO64(CORE0, 0x810), 5000);
    asm volatile(".rept 16384; nop; .endr" : : : "memory");
    check("pending fault fires once", MMIO64(CORE0, 0x20),
          0x0200810100000001ULL);
    MMIO64(CORE0, 0x10) = 1ULL << 30;
    check("V-only clear retains valid corrected error",
          READ(S3_0_C5_C4_2), 0x46000012);
    MMIO64(CORE0, 0x10) = UINT32_MAX;
    check("MMIO W1C visible through sysreg",
          READ(S3_0_C5_C4_2) & (1ULL << 30), 0);
    check("GSR clears with V", MMIO64(CORE0, 0xe00), 0);
    dsu_pfg_checks();
    ml_printf("A720AE_RAS_MMIO_RESULT=%s checks=%u failures=%u\n",
              failures ? "FAIL" : "PASS", checks, failures);
    return failures != 0;
}
