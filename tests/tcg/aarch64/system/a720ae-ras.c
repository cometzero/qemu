/*
 * Cortex-A720AE RAS register banks, without generating faults.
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

static unsigned int checks;
static unsigned int failures;

static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        ml_printf("FAIL: %s actual=%lx expected=%lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
        failures++;
    }
}

#ifndef RAS_COMPAT
static uint64_t trap_esr[2] __attribute__((used));
static char probe_stack[512] __attribute__((aligned(16), used));

/* Record a trapped MRS, skip it, and return to EL3 through SMC. */
asm(".pushsection .text\n"
    ".balign 2048\n"
    "ras_vectors_el2:\n"
    ".rept 8\n b ras_bad_trap\n .balign 128\n .endr\n"
    "b ras_trap_el2\n .balign 128\n"
    ".rept 7\n b ras_bad_trap\n .balign 128\n .endr\n"
    ".balign 2048\n"
    "ras_vectors_el3:\n"
    ".rept 8\n b ras_bad_trap\n .balign 128\n .endr\n"
    "b ras_trap_el3\n .balign 128\n"
    ".rept 7\n b ras_bad_trap\n .balign 128\n .endr\n"
    "ras_probe_asm:\n"
    "stp x19, x20, [sp, #-32]!\n"
    "stp x29, x30, [sp, #16]\n"
    "mrs x19, vbar_el3\n mrs x20, vbar_el2\n"
    "adr x9, ras_vectors_el3\n msr vbar_el3, x9\n"
    "adr x9, ras_vectors_el2\n msr vbar_el2, x9\n"
    "adrp x9, probe_stack\n"
    "add x9, x9, :lo12:probe_stack\n add x9, x9, #512\n"
    "msr sp_el1, x9\n"
    "mov x9, #0x3c5\n msr spsr_el3, x9\n"
    "adr x9, ras_probe_el1\n msr elr_el3, x9\n isb\n eret\n"
    "ras_probe_el1:\n"
    "cbnz x0, 1f\n mrs x0, S3_0_C5_C3_0\n b 3f\n"
    "1: cmp x0, #1\n b.ne 2f\n mrs x0, S3_0_C5_C4_0\n b 3f\n"
    "2: mrs x0, S3_0_C5_C4_4\n"
    "3: smc #0\n"
    "ras_trap_el2:\n"
    "mrs x9, esr_el2\n lsr x10, x9, #26\n"
    "cmp x10, #0x18\n b.ne ras_bad_trap\n"
    "adrp x10, trap_esr\n add x10, x10, :lo12:trap_esr\n"
    "str x9, [x10]\n"
    "mrs x9, elr_el2\n add x9, x9, #4\n msr elr_el2, x9\n eret\n"
    "ras_trap_el3:\n"
    "mrs x9, esr_el3\n lsr x10, x9, #26\n"
    "cmp x10, #0x17\n b.eq ras_probe_return\n"
    "cmp x10, #0x18\n b.ne ras_bad_trap\n"
    "adrp x10, trap_esr\n add x10, x10, :lo12:trap_esr\n"
    "str x9, [x10, #8]\n"
    "mrs x9, elr_el3\n add x9, x9, #4\n msr elr_el3, x9\n eret\n"
    "ras_bad_trap:\n add x0, x19, #0x400\n br x0\n"
    "ras_probe_return:\n"
    "msr vbar_el3, x19\n msr vbar_el2, x20\n isb\n"
    "ldp x29, x30, [sp, #16]\n ldp x19, x20, [sp], #32\n ret\n"
    ".popsection\n");

static void ras_probe(unsigned int reg)
{
    register uint64_t arg asm("x0") = reg;

    asm volatile("bl ras_probe_asm" : "+r"(arg) :
                 : "x9", "x10", "x30", "cc", "memory");
}

static void access_case(const char *name, unsigned int reg, uint64_t scr,
                        uint64_t hcr, uint64_t fgt, unsigned int trap_el)
{
    trap_esr[0] = trap_esr[1] = 0;
    WRITE_SYSREG(scr_el3, scr);
    WRITE_SYSREG(hcr_el2, hcr);
    WRITE_SYSREG(S3_4_C1_C1_4, fgt); /* HFGRTR_EL2 */
    ras_probe(reg);
    check(name, trap_esr[0] >> 26, trap_el == 2 ? 0x18 : 0);
    check(name, trap_esr[1] >> 26, trap_el == 3 ? 0x18 : 0);
}

static void test_access(void)
{
    uint64_t saved_scr = READ_SYSREG(scr_el3);
    uint64_t saved_hcr = READ_SYSREG(hcr_el2);
    uint64_t saved_fgt = READ_SYSREG(S3_4_C1_C1_4);
    uint64_t scr = (saved_scr | (1ULL << 10) | (1ULL << 21) |
                    (1ULL << 27)) & ~((1ULL << 15) | 1);
    uint64_t hcr = (1ULL << 31) | (1ULL << 47);

    access_case("Secure EL1 ERXFR allowed", 1, scr, hcr, 0, 0);
    access_case("SCR TERR traps ERRIDR", 0, scr | (1ULL << 15), hcr, 0, 3);
    access_case("SCR TERR traps ERXFR", 1, scr | (1ULL << 15), hcr, 0, 3);
    access_case("SCR TERR does not trap PFG", 2, scr | (1ULL << 15),
                hcr, 0, 0);
    access_case("SCR FIEN clear traps PFG", 2, scr & ~(1ULL << 21),
                hcr, 0, 3);
    access_case("SCR FIEN clear permits ERXFR", 1, scr & ~(1ULL << 21),
                hcr, 0, 0);
    scr |= 1;
    access_case("Nonsecure EL1 ERXFR allowed", 1, scr, hcr, 0, 0);
    access_case("HCR TERR traps ERRIDR", 0, scr, hcr | (1ULL << 36), 0, 2);
    access_case("HCR TERR traps ERXFR", 1, scr, hcr | (1ULL << 36), 0, 2);
    access_case("HCR TERR does not trap PFG", 2, scr,
                hcr | (1ULL << 36), 0, 0);
    access_case("HCR FIEN clear traps PFG", 2, scr,
                hcr & ~(1ULL << 47), 0, 2);
    access_case("HCR FIEN clear permits ERXFR", 1, scr,
                hcr & ~(1ULL << 47), 0, 0);
    access_case("FGT traps ERXFR read", 1, scr, hcr, 1ULL << 42, 2);
    WRITE_SYSREG(S3_4_C1_C1_4, saved_fgt);
    WRITE_SYSREG(hcr_el2, saved_hcr);
    WRITE_SYSREG(scr_el3, saved_scr);
}

static void test_registers(void)
{
    /* Raw encodings allow compilation with pre-RAS assemblers. */
    WRITE_SYSREG(S3_0_C5_C3_1, 0); /* ERRSELR_EL1 */
    check("DSU ERXFR", READ_SYSREG(S3_0_C5_C4_0), 0x90a9a6);
    check("DSU ERXCTLR reset", READ_SYSREG(S3_0_C5_C4_1), 1);
    check("DSU ERXPFGF", READ_SYSREG(S3_0_C5_C4_4), 0x60001563);
    WRITE_SYSREG(S3_0_C5_C4_1, 0);
    check("DSU ED is RES1", READ_SYSREG(S3_0_C5_C4_1), 1);

    WRITE_SYSREG(S3_0_C5_C3_1, UINT64_MAX);
    check("ERRSELR keeps low bit", READ_SYSREG(S3_0_C5_C3_1), 1);
    check("core ERXFR", READ_SYSREG(S3_0_C5_C4_0), 0x10a9a2);
    check("core ERXCTLR reset", READ_SYSREG(S3_0_C5_C4_1), 0);
    check("core ERXSTATUS reset", READ_SYSREG(S3_0_C5_C4_2), 0);
    check("core ERXADDR reset", READ_SYSREG(S3_0_C5_C4_3), 0);
    check("core ERXPFGF", READ_SYSREG(S3_0_C5_C4_4), 0x40000062);
    check("core ERXPFGCTL reset", READ_SYSREG(S3_0_C5_C4_5), 0x1000);
    check("core ERXPFGCDN reset", READ_SYSREG(S3_0_C5_C4_6), 0);
    check("core ERXMISC0 reset", READ_SYSREG(S3_0_C5_C5_0), 0);
    check("core ERXMISC1 reset", READ_SYSREG(S3_0_C5_C5_1), 0);

    WRITE_SYSREG(S3_0_C5_C4_1, UINT64_MAX);
    check("core ERXCTLR writable mask", READ_SYSREG(S3_0_C5_C4_1),
          0x20000010dULL);
    WRITE_SYSREG(S3_0_C5_C5_2, UINT64_MAX);
    WRITE_SYSREG(S3_0_C5_C5_3, UINT64_MAX);
    check("core ERXMISC2 RES0", READ_SYSREG(S3_0_C5_C5_2), 0);
    check("core ERXMISC3 RES0", READ_SYSREG(S3_0_C5_C5_3), 0);

    /* PFG generation stays disabled: CDEN and CDN remain zero. */
    WRITE_SYSREG(S3_0_C5_C4_5, 0xff);
    check("core disabled PFGCTL readback", READ_SYSREG(S3_0_C5_C4_5),
          0x10e2);
    check("disabled injection leaves STATUS clear",
          READ_SYSREG(S3_0_C5_C4_2), 0);
    check("core ERXFR unchanged", READ_SYSREG(S3_0_C5_C4_0), 0x10a9a2);
    check("core ERXPFGF unchanged", READ_SYSREG(S3_0_C5_C4_4), 0x40000062);

    WRITE_SYSREG(S3_0_C5_C3_1, UINT64_MAX - 1);
    check("ERRSELR even value selects DSU", READ_SYSREG(S3_0_C5_C3_1), 0);
    check("core writes leave DSU control independent",
          READ_SYSREG(S3_0_C5_C4_1), 1);
    WRITE_SYSREG(S3_0_C5_C4_1, 0);
    WRITE_SYSREG(S3_0_C5_C3_1, 1);
    check("DSU writes leave core control independent",
          READ_SYSREG(S3_0_C5_C4_1), 0x20000010dULL);
    WRITE_SYSREG(S3_0_C5_C4_1, 0);
    WRITE_SYSREG(S3_0_C5_C4_5, 0);
}
#endif

int main(void)
{
    uint64_t records = READ_SYSREG(S3_0_C5_C3_0); /* ERRIDR_EL1 */

    check("booted at EL3", READ_SYSREG(CurrentEL), 12);
#ifdef RAS_COMPAT
    check("other CPU retains no error records", records, 0);
#else
    check("A720AE has two error records", records, 2);
    /* Fail safely on a baseline with no selected-record registers. */
    if (!failures) {
        test_registers();
        test_access();
    }
#endif
    ml_printf("A720AE RAS: checks=%u failures=%u\n", checks, failures);
    return failures != 0;
}
