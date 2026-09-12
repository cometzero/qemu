/* Cortex-A720AE reset-time mode. SPDX-License-Identifier: GPL-2.0-or-later */
#include <minilib.h>
#include <stdint.h>

/* Secure virt with two physical cores and the SMC PSCI conduit. */
#define AE_BASE 0x0b100000UL

/* Volatile observes the secondary CPU's assembly store during polling. */
static volatile unsigned int secondary_ran __attribute__((used));
static unsigned int checks, failures;
static uint64_t write_esr __attribute__((used));
/* Entry points defined by the assembly below. */
void mode_secondary(void);
void mode_vectors(void);
int64_t mode_psci(uint64_t function, uint64_t arg1, uint64_t arg2,
                  uint64_t arg3);

asm(".pushsection .text\n"
    ".balign 4\nmode_secondary:\n"
    "adrp x1,secondary_ran\n"
    "add x1,x1,:lo12:secondary_ran\n"
    "mov w2,#1\n str w2,[x1]\n dsb sy\n"
    "1: wfi\n b 1b\n"
    ".balign 2048\nmode_psci_vectors:\n"
    ".rept 8\n b mode_psci_bad\n .balign 128\n .endr\n"
    "b mode_psci_return\n .balign 128\n"
    ".rept 7\n b mode_psci_bad\n .balign 128\n .endr\n"
    "mode_psci:\n"
    "stp x19,x20,[sp,#-32]!\n stp x29,x30,[sp,#16]\n"
    "mrs x19,vbar_el3\n mrs x20,scr_el3\n"
    "adr x9,mode_psci_vectors\n msr vbar_el3,x9\n"
    "mov x9,#0x8401\n orr x9,x20,x9\n msr scr_el3,x9\n"
    "mov x9,#0x3c9\n msr spsr_el3,x9\n"
    "adr x9,mode_psci_el2\n msr elr_el3,x9\n isb\n eret\n"
    "mode_psci_el2:\n smc #0\n"
    "mrs x9,S3_0_C5_C3_0\n b mode_psci_bad\n"
    "mode_psci_return:\n"
    "mrs x9,esr_el3\n lsr x9,x9,#26\n cmp x9,#0x18\n"
    "b.ne mode_psci_bad\n"
    "msr scr_el3,x20\n msr vbar_el3,x19\n isb\n"
    "ldp x29,x30,[sp,#16]\n ldp x19,x20,[sp],#32\n ret\n"
    "mode_psci_bad:\n b mode_psci_bad\n"
    ".balign 2048\nmode_vectors:\n"
    ".rept 16\n b mode_write_abort\n .balign 128\n .endr\n"
    "mode_write_abort:\n"
    "mrs x9,esr_el3\n"
    "adrp x10,write_esr\n add x10,x10,:lo12:write_esr\n"
    "str x9,[x10]\n"
    "mrs x9,elr_el3\n add x9,x9,#4\n msr elr_el3,x9\n eret\n"
    ".popsection\n");

static int64_t psci(uint64_t function, uint64_t arg1, uint64_t arg2)
{
    /* SCR.TERR provides a controlled return trap after NS EL2 PSCI. */
    return mode_psci(function, arg1, arg2, 0);
}

static uint64_t write_probe(unsigned int offset, uint64_t value)
{
    uint64_t old_vbar;

    write_esr = 0;
    asm volatile("mrs %0,vbar_el3" : "=r"(old_vbar));
    asm volatile("msr vbar_el3,%0; isb" :: "r"(mode_vectors) : "memory");
    asm volatile("str %0,[%1]" :: "r"(value), "r"(AE_BASE + offset)
                 : "x9", "x10", "memory");
    asm volatile("msr vbar_el3,%0; isb" :: "r"(old_vbar) : "memory");
    return write_esr;
}

static void key(void)
{
    /* Volatile is required for the device register write. */
    *(volatile uint64_t *)(AE_BASE + 0x60) = 0xba;
}

static uint64_t reg(unsigned int offset)
{
    /* Volatile is required for each device register read. */
    return *(volatile uint64_t *)(AE_BASE + offset);
}

static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        failures++;
        ml_printf("FAIL %s: %lx != %lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
    }
}

int main(void)
{
    uint64_t cluster_mode = reg(8);
    uint64_t core_mode = reg(0x30);
    unsigned int locked = core_mode != 0;
    unsigned int timeout;

    check("mixed cluster capability", reg(0), 5);
    check("mixed primary/redundant capability", reg(0x20), 0x75);
    check("cluster mode encoding", cluster_mode <= 1, 1);
    check("core mode encoding", core_mode == 0 || core_mode == 0x11, 1);
    check("lock requires cluster lock", locked && !cluster_mode, 0);
    check("write without key SEA", write_probe(8, !cluster_mode) & 0xfc00007f,
          0x94000050);
    /* Volatile forces the incorrect key onto the device bus. */
    *(volatile uint64_t *)(AE_BASE + 0x60) = 0xbb;
    check("wrong key SEA", write_probe(8, !cluster_mode) & 0xfc00007f,
          0x94000050);
    key();
    check("unlocked write succeeds", write_probe(8, !cluster_mode), 0);
    check("key consumed SEA", write_probe(0x30, ~core_mode) & 0xfc00007f,
          0x94000050);
    key();
    check("fresh key succeeds", write_probe(0x30, ~core_mode), 0);
    check("cluster mode read-only", reg(8), cluster_mode);
    check("core mode read-only", reg(0x30), core_mode);
    check("secondary initially off", psci(0xc4000004, 1, 0), 1);
    check("primary status", reg(0x40) & 0xf, locked ? 1 : 4);
    check("CPU_ON", psci(0xc4000003, 1, (uintptr_t)mode_secondary),
          locked ? (uint64_t)-3 : 0);
    for (timeout = 0; timeout < 10000000 && !secondary_ran; timeout++) {
        asm volatile("yield" : : : "memory");
    }
    check("secondary execution", secondary_ran, !locked);
    check("secondary affinity", psci(0xc4000004, 1, 0), locked ? 1 : 0);
    check("physical secondary status", (reg(0x40) >> 4) & 0xf, locked ? 3 : 4);
    ml_printf("A720AE_MODE_RESULT=%s checks=%u failures=%u\n",
              failures ? "FAIL" : "PASS", checks, failures);
    return failures != 0;
}
