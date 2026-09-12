/*
 * Cortex-A720AE CLL programming state.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

#define READ(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE(reg, value) do { uint64_t v = (value); \
    asm volatile("msr " #reg ", %0; isb" :: "r"(v) : "memory"); \
} while (0)

static unsigned int checks, failures;
static uint64_t traps[2] __attribute__((used));
static char stack[512] __attribute__((aligned(16), used));

static void check(const char *name, uint64_t value, uint64_t expected)
{
    checks++;
    if (value != expected) {
        failures++;
        ml_printf("FAIL %s: %lx != %lx\n", name,
                  (unsigned long)value, (unsigned long)expected);
    }
}

asm(".pushsection .text\n"
    ".balign 2048\ncll_el2_vectors:\n"
    ".rept 8\n b cll_bad\n .balign 128\n .endr\n"
    "b cll_el2_trap\n .balign 128\n"
    ".rept 7\n b cll_bad\n .balign 128\n .endr\n"
    ".balign 2048\ncll_el3_vectors:\n"
    ".rept 8\n b cll_bad\n .balign 128\n .endr\n"
    "b cll_el3_trap\n .balign 128\n"
    ".rept 7\n b cll_bad\n .balign 128\n .endr\n"
    "cll_probe:\n"
    "stp x19,x20,[sp,#-32]!\n stp x29,x30,[sp,#16]\n"
    "mrs x19,vbar_el3\n mrs x20,vbar_el2\n"
    "adr x9,cll_el3_vectors\n msr vbar_el3,x9\n"
    "adr x9,cll_el2_vectors\n msr vbar_el2,x9\n"
    "adrp x9,stack\n add x9,x9,:lo12:stack\n add x9,x9,#512\n"
    "msr sp_el1,x9\n mov x9,#0x3c5\n msr spsr_el3,x9\n"
    "adr x9,cll_el1\n msr elr_el3,x9\n isb\n eret\n"
    "cll_el1:\n cbnz x0,1f\n mrs x0,S3_0_C15_C10_0\n b 2f\n"
    "1: msr S3_0_C15_C10_0,xzr\n 2: smc #0\n"
    "cll_el2_trap:\n mrs x9,esr_el2\n lsr x10,x9,#26\n"
    "cmp x10,#0x18\n b.ne cll_bad\n"
    "adrp x10,traps\n add x10,x10,:lo12:traps\n str x9,[x10]\n"
    "mrs x9,elr_el2\n add x9,x9,#4\n msr elr_el2,x9\n eret\n"
    "cll_el3_trap:\n mrs x9,esr_el3\n lsr x10,x9,#26\n"
    "cmp x10,#0x17\n b.eq cll_return\n"
    "cmp x10,#0x18\n b.ne cll_bad\n"
    "adrp x10,traps\n add x10,x10,:lo12:traps\n str x9,[x10,#8]\n"
    "mrs x9,elr_el3\n add x9,x9,#4\n msr elr_el3,x9\n eret\n"
    "cll_bad:\n add x0,x19,#0x400\n br x0\n"
    "cll_return:\n msr vbar_el3,x19\n msr vbar_el2,x20\n isb\n"
    "ldp x29,x30,[sp,#16]\n ldp x19,x20,[sp],#32\n ret\n"
    ".popsection\n");

static void access_case(unsigned int write, unsigned int el)
{
    register uint64_t arg asm("x0") = write;

    traps[0] = traps[1] = 0;
    asm volatile("bl cll_probe" : "+r"(arg) ::
                 "x9", "x10", "x30", "cc", "memory");
    check("EL2 trap", traps[0] >> 26, el == 2 ? 0x18 : 0);
    check("EL3 trap", traps[1] >> 26, el == 3 ? 0x18 : 0);
}

int main(void)
{
    uint64_t scr = READ(scr_el3), hcr = READ(hcr_el2);

    check("CLL0 reset", READ(S3_0_C15_C10_0), 0);
    check("CLL1 reset", READ(S3_0_C15_C10_1), 0);
    check("CLL2 reset", READ(S3_0_C15_C10_2), 0);
    check("CLL3 reset", READ(S3_0_C15_C10_3), 0);
    check("CTLR reset", READ(S3_0_C15_C10_4), 0);
    WRITE(S3_0_C15_C10_0, UINT64_MAX);
    WRITE(S3_0_C15_C10_1, UINT64_MAX);
    WRITE(S3_0_C15_C10_2, UINT64_MAX);
    WRITE(S3_0_C15_C10_3, UINT64_MAX);
    check("CLL0 mask", READ(S3_0_C15_C10_0), UINT32_MAX);
    check("CLL1 mask", READ(S3_0_C15_C10_1), UINT32_MAX);
    check("CLL2 mask", READ(S3_0_C15_C10_2), UINT32_MAX);
    check("CLL3 mask", READ(S3_0_C15_C10_3), UINT32_MAX);
    WRITE(S3_0_C15_C10_4, UINT64_MAX);
    check("CTLR mask", READ(S3_0_C15_C10_4), 15);
    /* Register semantics only: software must not unlock active cache lines. */
    WRITE(S3_0_C15_C10_4, 0);
    check("CTLR RW", READ(S3_0_C15_C10_4), 0);
    WRITE(scr_el3, (scr | (1ULL << 10) | 1) & ~(1ULL << 7));
    WRITE(hcr_el2, 1ULL << 31);
    WRITE(actlr_el3, 0);
    WRITE(actlr_el2, 0);
    access_case(0, 0);
    access_case(1, 2);
    WRITE(actlr_el2, 1U << 6);
    access_case(1, 3);
    WRITE(actlr_el3, 1U << 6);
    access_case(1, 0);
    WRITE(hcr_el2, (1ULL << 31) | (1ULL << 20));
    access_case(0, 2);
    access_case(1, 2);
    WRITE(hcr_el2, hcr);
    WRITE(scr_el3, scr);
    ml_printf("CLL: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
