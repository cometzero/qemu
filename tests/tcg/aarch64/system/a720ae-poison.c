/*
 * Functional RAM poison consumption, driven by test_a720ae_poison.py.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

#define READ(reg) ({ uint64_t v; \
    asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE(reg, value) do { uint64_t v = (value); \
    asm volatile("msr " #reg ", %0; isb" :: "r"(v) : "memory"); \
} while (0)

/* Volatile forces each individual repair store and post-repair RAM read. */
volatile uint8_t poison_page[4096] __attribute__((aligned(4096)));
/* Written by the assembly exception handler, observed by ordinary C code. */
static volatile uint64_t fault_esr, fault_far, fault_count;
static unsigned checks, failures;

asm(".pushsection .text\n .balign 2048\n"
    "poison_vectors:\n"
    ".rept 16\n b poison_exception\n .balign 128\n .endr\n"
    "poison_exception:\n"
    "stp x9, x10, [sp, #-16]!\n"
    "adrp x9, fault_esr\n add x9, x9, :lo12:fault_esr\n"
    "mrs x10, esr_el3\n str x10, [x9]\n"
    "adrp x9, fault_far\n add x9, x9, :lo12:fault_far\n"
    "mrs x10, far_el3\n str x10, [x9]\n"
    "adrp x9, fault_count\n add x9, x9, :lo12:fault_count\n"
    "ldr x10, [x9]\n add x10, x10, #1\n str x10, [x9]\n"
    "mrs x9, elr_el3\n add x9, x9, #4\n msr elr_el3, x9\n"
    "ldp x9, x10, [sp], #16\n eret\n .popsection\n");

void __attribute__((noinline)) poison_ready(void)
{
    asm volatile("" : : : "memory");
}

void __attribute__((noinline)) poison_done(void)
{
    asm volatile("" : : : "memory");
}

void __attribute__((noinline)) poison_partial(void)
{
    asm volatile("" : : : "memory");
}

static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        ml_printf("FAIL: %s actual=%lx expected=%lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
        failures++;
    }
}

static void load_poison(void)
{
    asm volatile("ldr x0, [%0]" :: "r"(&poison_page[64]) : "x0", "memory");
}

int main(void)
{
    uint64_t saved_vbar = READ(vbar_el3);
    uint64_t vectors;

    check("EL3", READ(CurrentEL), 12);
    if (failures) {
        return 1;
    }
    for (unsigned i = 0; i < sizeof(poison_page); i++) {
        poison_page[i] = 0xa5;
    }
    asm volatile("adr %0, poison_vectors" : "=r"(vectors));
    WRITE(vbar_el3, vectors);
    WRITE(S3_0_C5_C3_1, 0); /* DSU record */
    poison_ready();
    check("DSU poison status", READ(S3_0_C5_C4_2),
          (1ULL << 31) | (1ULL << 30) | (1ULL << 23) | 2);
    check("DSU poison address", READ(S3_0_C5_C4_3),
          (uintptr_t)&poison_page[64]);
    check("active overlay page start", poison_page[0], 0xa5);
    check("active overlay previous byte", poison_page[63], 0xa5);
    check("active overlay next byte", poison_page[128], 0xa5);
    check("active overlay page end", poison_page[4095], 0xa5);
    load_poison();
    check("load entered handler", fault_count, 1);
    check("same EL data abort", fault_esr >> 26, 0x25);
    check("synchronous external abort", fault_esr & 0x3f, 0x10);
    check("read abort", (fault_esr >> 6) & 1, 0);
    check("FAR", fault_far, (uintptr_t)&poison_page[64]);
    for (unsigned i = 64; i < 72; i++) {
        poison_page[i] = 0x5a;
    }
    poison_partial();
    load_poison();
    check("partial repair still aborts", fault_count, 2);
    check("partial repair SEA", fault_esr & 0x3f, 0x10);
    for (unsigned i = 72; i < 128; i++) {
        poison_page[i] = 0x5a;
    }
    load_poison();
    check("full repair stops aborts", fault_count, 2);
    for (unsigned i = 0; i < sizeof(poison_page); i++) {
        check("RAM data and neighbors", poison_page[i],
              i >= 64 && i < 128 ? 0x5a : 0xa5);
    }
    poison_done();
    WRITE(vbar_el3, saved_vbar);
    ml_printf("A720AE POISON: checks=%u failures=%u\n", checks, failures);
    return failures != 0;
}
