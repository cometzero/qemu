/* GICv4.1 command, delivery and migration checks. */
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <minilib.h>
#include <stdint.h>

/* Preserve device access width and observe DMA updates in guest RAM. */
#define M32(a) (*(volatile uint32_t *)(uintptr_t)(a))
/* A 64-bit MMIO write must not be split into two word accesses. */
#define M64(a) (*(volatile uint64_t *)(uintptr_t)(a))
#define READ(r) ({ uint64_t v; asm volatile("mrs %0, " #r : "=r"(v)); v; })
#define WRITE(r, x) do { uint64_t v = (x); \
    asm volatile("msr " #r ", %0; isb" :: "r"(v) : "memory"); \
} while (0)
#ifdef ZENA_FULL
#define D 0x20000000
#define ITS 0x20840000
#define R 0x20880000
#define R1 0x208c0000
#else
#define D 0x08000000
#define ITS 0x08080000
#define R 0x080c0000
#define R1 0x08100000
#endif
#define V (R + 0x20000)
#define VALID (1ULL << 63)
#define PAGE_ALIGNED __attribute__((aligned(65536)))
static uint8_t prop[65536] PAGE_ALIGNED;
static volatile uint8_t pend[65536] PAGE_ALIGNED;
static volatile uint8_t pend1[65536] PAGE_ALIGNED;
static uint8_t vprop[65536] PAGE_ALIGNED;
static uint8_t vpend[65536] PAGE_ALIGNED;
static uint8_t vpct[65536] PAGE_ALIGNED;
static uint8_t devices[65536] PAGE_ALIGNED;
static uint8_t collections[65536] PAGE_ALIGNED;
#ifndef GIC720AE
static uint8_t vpes[65536] PAGE_ALIGNED;
#endif
static uint64_t itt[32] __attribute__((aligned(256)));
static uint64_t queue[512] __attribute__((aligned(4096)));
static unsigned writer, checks, failures;
/* Written asynchronously by the guest interrupt handler. */
static volatile uint64_t irq_count, irq_id, operation;
/* Written asynchronously by the physical doorbell interrupt handler. */
static volatile uint64_t physical_count, physical_id;
static uint8_t guest_stack[1024] __attribute__((aligned(16), used));

asm(".pushsection .text\n .balign 2048\n virtual_vectors:\n"
    ".set slot,0\n .rept 16\n .if (slot % 4)==1\n"
    "b virtual_irq\n .else\n b .\n .endif\n"
    ".balign 128\n .set slot,slot+1\n .endr\n"
    "virtual_irq:\n stp x0,x1,[sp,#-32]!\n"
    "stp x2,x3,[sp,#16]\n mrs x3,nzcv\n"
    "mrs x1,S3_0_C12_C12_0\n"
    "adrp x0,irq_id\n add x0,x0,:lo12:irq_id\n str x1,[x0]\n"
    "adrp x0,irq_count\n add x0,x0,:lo12:irq_count\n"
    "ldr x2,[x0]\n add x2,x2,#1\n str x2,[x0]\n"
    "adrp x0,operation\n add x0,x0,:lo12:operation\n ldr x0,[x0]\n"
    "cmp x0,#1\n b.eq 1f\n msr S3_0_C12_C12_1,x1\n"
    "1: msr nzcv,x3\n ldp x2,x3,[sp,#16]\n"
    "ldp x0,x1,[sp],#32\n eret\n"
    ".balign 2048\n monitor_vectors:\n"
    ".set slot,0\n .rept 16\n .if slot==8\n b guest_return\n"
    ".elseif ((slot % 4)==1)||((slot % 4)==2)\n"
    "b physical_irq\n .else\n b .\n"
    ".endif\n .balign 128\n .set slot,slot+1\n .endr\n"
    "physical_irq:\n stp x0,x1,[sp,#-32]!\n"
    "stp x2,x3,[sp,#16]\n mrs x3,nzcv\n"
    "mrs x1,S3_0_C12_C12_0\n"
    "adrp x0,physical_id\n add x0,x0,:lo12:physical_id\n str x1,[x0]\n"
    "adrp x0,physical_count\n add x0,x0,:lo12:physical_count\n"
    "ldr x2,[x0]\n add x2,x2,#1\n str x2,[x0]\n"
    "msr S3_0_C12_C12_1,x1\n msr nzcv,x3\n"
    "ldp x2,x3,[sp,#16]\n ldp x0,x1,[sp],#32\n eret\n"
    "guest_probe:\n stp x19,x30,[sp,#-16]!\n"
    "mrs x19,vbar_el3\n adr x9,monitor_vectors\n msr vbar_el3,x9\n"
    "adr x9,virtual_vectors\n msr vbar_el1,x9\n"
    "adrp x9,guest_stack\n add x9,x9,:lo12:guest_stack\n"
    "add x9,x9,#1024\n msr sp_el1,x9\n"
    "mov x9,#0x3c5\n msr spsr_el3,x9\n"
    "adr x9,guest_el1\n msr elr_el3,x9\n eret\n"
    "guest_el1:\n"
    "adrp x9,operation\n add x9,x9,:lo12:operation\n ldr x9,[x9]\n"
    "cmp x9,#2\n b.ne 2f\n mov x0,#3\n msr S3_0_C12_C12_1,x0\n"
    "2: cmp x9,#3\n b.ne 3f\n mov x0,#4\n"
    "msr S3_0_C12_C12_1,x0\n b 5f\n"
    "3: cmp x9,#4\n b.ne 4f\n mov x0,#4\n"
    "msr S3_0_C12_C11_1,x0\n b 5f\n"
    "4: msr daifclr,#2\n mov x9,#1000\n"
    "1: subs x9,x9,#1\n b.ne 1b\n msr daifset,#2\n"
    "5: mov x0,#0\n smc #1\n b .\n"
    "guest_return:\n msr vbar_el3,x19\n isb\n"
    "ldp x19,x30,[sp],#16\n ret\n .popsection\n");

static void check(const char *name, uint64_t got, uint64_t want)
{
    checks++;
    if (got != want) {
        failures++;
        ml_printf("FAIL %s: %lx != %lx\n", name,
                  (unsigned long)got, (unsigned long)want);
    }
}

static void cmd(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    queue[writer++] = a;
    queue[writer++] = b;
    queue[writer++] = c;
    queue[writer++] = d;
    asm volatile("dsb sy" : : : "memory");
    M64(ITS + 0x88) = writer * 8;
    check("command consumed", M64(ITS + 0x90), writer * 8);
}

static void probe(unsigned op, unsigned count, unsigned id)
{
    operation = op;
    asm volatile("bl guest_probe" : : : "x0", "x9", "x30", "cc", "memory");
    check("virtual IRQ handler count", irq_count, count);
    if (count) {
        check("virtual IAR INTID", irq_id, id);
    }
}

static void resident(uint64_t value)
{
    M64(V + 0x78) = value;
    asm volatile("dsb sy; isb" : : : "memory");
}

static unsigned pending_sgis(void)
{
    M32(V + 0x80) = 1;
    return M32(V + 0x88);
}

int main(void)
{
    uint64_t scr = READ(scr_el3);
    uint64_t vbar;
    unsigned n;

    check("EL3 entry", READ(CurrentEL), 12);
#ifdef ZENA_FULL
    /* Management assigns both redistributors before enabling view 1. */
    M32(D) = 0x30;
    M32(0x2008002c) = 1;
    M32(0x200c002c) = 1;
    M32(0x2010002c) = 2;
    M32(0x2014002c) = 3;
    M32(0x20080024) = 0;
    M32(0x200c0024) = 0;
    M32(0x20800000) = 0x33;
#endif
    check("GICR RVPEID", (M64(R + 8) >> 7) & 1, 1);
    check("GICR Dirty capability", (M64(R + 8) >> 2) & 1, 1);
#ifdef ZENA_FULL
    check("CPU1 Redistributor affinity", M64(R1 + 8) >> 32, 0x100);
#else
    check("CPU1 Redistributor affinity", M64(R1 + 8) >> 32, 1);
#endif
    check("ITS virtual LPIs", (M64(ITS + 8) >> 1) & 1, 1);
    check("ITS VMAPP", (M64(ITS + 8) >> 40) & 1, 1);
#ifdef GIC720AE
    check("GIC-720AE identity", M32(D + 8), 0x0702143b);
    check("GIC-720AE virtual PE ID width", M32(D + 0xc) & 31, 13);
    M32(R + 0x24) = 0;
    M32(R1 + 0x24) = 0;
#endif
    M32(R + 0x14) = 0;
    M32(R1 + 0x14) = 0;
    M32(D) = 0x33;
    prop[0] = prop[1] = 0xa3;
    vprop[0] = 0x83;
    M64(R + 0x70) = (uintptr_t)prop | 15;
    M64(R + 0x78) = (uintptr_t)pend | (1ULL << 62);
    M32(R) = 1;
    M64(R1 + 0x70) = (uintptr_t)prop | 15;
    M64(R1 + 0x78) = (uintptr_t)pend1 | (1ULL << 62);
    M32(R1) = 1;
    M64(V + 0x70) = VALID | (uintptr_t)vpct | (2ULL << 53);
    M64(R1 + 0x20070) = M64(V + 0x70);
    check("VPCT entry size", (M64(V + 0x70) >> 59) & 7, 3);
    M64(ITS + 0x100) = VALID | (uintptr_t)devices | (2 << 8);
    M64(ITS + 0x108) = VALID | (uintptr_t)collections | (2 << 8);
#ifdef GIC720AE
    /* SVPET=1 shares the redistributor's 32-byte vPE table. */
    M64(ITS + 0x110) = VALID | (uintptr_t)vpct | (2 << 8);
#else
    M64(ITS + 0x110) = VALID | (uintptr_t)vpes | (2 << 8);
#endif
    M64(ITS + 0x80) = VALID | (uintptr_t)queue;
    M32(ITS) = 1;
    cmd(8, 0, VALID | (uintptr_t)itt, 0);
    cmd(9, 0, VALID, 0);
    cmd(0x29 | (1 << 8) | (1 << 9) | (uintptr_t)vprop,
        (1ULL << 32) | 8192, VALID, (uintptr_t)vpend | 15);
    cmd(0x23 | (1 << 8) | (1 << 10) | (8 << 20) | (3ULL << 32),
        1ULL << 32, 0, 0);
#ifdef ZENA_FULL
    for (n = 2; n <= 3; n++) {
        uintptr_t denied = D + n * 0x800000 + 0x40000;
        uintptr_t ownrd = D + n * 0x800000 + 0x80000 + n * 0x40000;

        check("restricted ITS capabilities", M64(denied + 8), 0);
        M32(denied) = 0;
        check("restricted ITS disable ignored", M32(ITS) & 1, 1);
        M64(denied + 0x20020) = (1ULL << 32) | 3;
        check("restricted vSGI injection ignored", pending_sgis(), 0);
        check("restricted vSGI has no doorbell", pend[1024] & 1, 0);
        M64(D + n * 0x800000 + 0xa0070) = 0;
        check("restricted VPCT write ignored",
              M64(V + 0x70), M64(R1 + 0x20070));
        M64(ownrd + 0x20070) = VALID | (uintptr_t)vpct;
        check("restricted owned VPCT write ignored",
              M64(ownrd + 0x20070), 0);
        check("restricted owned RD virtual features hidden",
              M64(ownrd + 8) & ((1ULL << 26) | 0xcf), 0);
        check("restricted foreign VLPI page hidden",
              M64(D + n * 0x800000 + 0xa0070), 0);
    }
    /* Management and OS apertures share the same vSGI frame. */
    M64(D + 0x60020) = (1ULL << 32) | 3;
    check("management vSGI frame forwarded", pending_sgis(), 8);
    cmd(0x23 | (1 << 9) | (3ULL << 32), 1ULL << 32, 0, 0);
#endif
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    check("unresident vSGI pending query", pending_sgis(), 8);
    check("default doorbell pending", pend[1024] & 1, 1);
    resident(VALID | (1ULL << 58) | 1);
    check("residency clears doorbell", pend[1024] & 1, 0);
    WRITE(S3_6_C12_C12_5, 15);
    WRITE(scr_el3, (scr | 1 | (1ULL << 10)) & ~6ULL);
    WRITE(S3_4_C12_C9_5, 15);
    WRITE(S3_0_C12_C12_5, 1);
    WRITE(hcr_el2, (1ULL << 31) | (1 << 4) | (1 << 3));
    WRITE(S3_4_C12_C11_7, (0xffULL << 24) | 2);
    WRITE(S3_4_C12_C11_0, 1);
    ml_printf("GICV4.1: virtual interrupt delivery\n");
    probe(0, 1, 3);
    check("IAR consumes vSGI pending", pending_sgis(), 0);
    resident(1ULL << 62);
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    check("doorbell rearms after deschedule", pend[1024] & 1, 1);
    asm volatile("adr %0,monitor_vectors" : "=r"(vbar));
    WRITE(vbar_el3, vbar);
    WRITE(scr_el3, READ(scr_el3) | 6);
    WRITE(S3_6_C12_C12_7, 1);
    WRITE(S3_0_C4_C6_0, 0xff);
    asm volatile("msr daifclr,#3" : : : "memory");
    for (n = 0; n < 10000 && !physical_count; n++) {
        asm volatile("nop" : : : "memory");
    }
    asm volatile("msr daifset,#3" : : : "memory");
    check("default doorbell reaches physical IRQ handler", physical_count, 1);
    check("physical IAR reports default doorbell", physical_id, 8192);
    WRITE(scr_el3, READ(scr_el3) & ~6ULL);
    WRITE(S3_6_C12_C12_7, 0);
    resident(VALID | (1ULL << 58) | 1);
    probe(0, 2, 3);
    cmd(0x2a, 1ULL << 32, 8192ULL | (1023ULL << 32), 0);
    M32(ITS + 0x10040) = 0;
    probe(0, 3, 8192);
    vprop[0] = 0x82;
    asm volatile("dsb sy" : : : "memory");
    M64(R + 0xa0) = VALID | (1ULL << 32) | 8192;
    M32(ITS + 0x10040) = 0;
    probe(0, 3, 8192);
    vprop[0] = 0x83;
    asm volatile("dsb sy" : : : "memory");
    M64(R + 0xb0) = VALID | (1ULL << 32);
    probe(0, 4, 8192);
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    probe(1, 5, 3);
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    check("active vSGI can become pending", pending_sgis(), 8);
    ml_printf("GICV4.1: active-priority and pending checkpoint\n");
    asm volatile("nop" : : : "memory"); /* GICV41_MIGRATION_CHECKPOINT */
    check("pending vSGI survives checkpoint", pending_sgis(), 8);
    probe(2, 6, 3);
    check("active-pending vSGI redelivered after EOI", pending_sgis(), 0);
    resident(1ULL << 62);
    /* Physical pending state is authoritative, not an injection-cache flag. */
#ifdef GIC720AE
    /* Direct LPI injection is absent: use a mapped physical ITS event. */
    cmd(10, (8192ULL << 32) | 1, 0, 0);
    cmd(3, 1, 0, 0);
#else
    M64(R + 0x40) = 8192;
#endif
    check("independent physical event pends old doorbell", pend[1024] & 1, 1);
    cmd(0x22, 1ULL << 32, VALID | (1ULL << 16), 8193);
    check("VMOVP clears source doorbell", pend[1024] & 1, 0);
    check("VMOVP transfers actual pending doorbell", pend1[1024] & 2, 2);
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    M32(R1 + 0x20080) = 1;
    check("VMOVP preserves shared vSGI state", M32(R1 + 0x20088), 8);
    cmd(0x22, 1ULL << 32, VALID, 8192);
    check("VMOVP back clears second RD doorbell", pend1[1024] & 2, 0);
    resident(VALID | (1ULL << 58) | 1);
    probe(0, 7, 3);
    /* A disabled higher-priority group must not hide enabled Group 1. */
    resident(0);
    resident(VALID | (1ULL << 59) | (1ULL << 58) | 1);
    cmd(0x23 | (1 << 8) | (2 << 20) | (4ULL << 32),
        1ULL << 32, 0, 0);
    M64(ITS + 0x20020) = (1ULL << 32) | 4;
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    probe(0, 8, 3);
    check("disabled Group 0 remains pending", pending_sgis(), 16);
    cmd(0x23 | (1 << 9) | (4ULL << 32), 1ULL << 32, 0, 0);
    check("VSGI clear removes pending Group 0", pending_sgis(), 0);
    ml_printf("GICV4.1: EOICount suppression\n");
    WRITE(S3_4_C12_C11_0, 1);
    WRITE(S3_4_C12_C9_0, 1);
    probe(3, 8, 3);
    check("unmatched SGI EOIR increments EOICount",
          READ(S3_4_C12_C11_0) >> 27, 1);
    WRITE(S3_4_C12_C11_0, 1 | (1 << 8));
    WRITE(S3_4_C12_C9_0, 1);
    probe(3, 8, 3);
    check("vSGIEOICount suppresses SGI EOIR", READ(S3_4_C12_C11_0) >> 27, 0);
    WRITE(S3_4_C12_C11_7, (0xffULL << 24) | (1 << 9) | 2);
    WRITE(S3_4_C12_C11_0, 1);
    probe(4, 8, 3);
    check("unmatched SGI DIR increments EOICount",
          READ(S3_4_C12_C11_0) >> 27, 1);
    WRITE(S3_4_C12_C11_0, 1 | (1 << 8));
    probe(4, 8, 3);
    check("vSGIEOICount suppresses SGI DIR", READ(S3_4_C12_C11_0) >> 27, 0);
    /* Deschedule and invalidate the vPE before attempting stale injections. */
    resident(0);
    cmd(0x29 | (1 << 8), 1ULL << 32, 0, 0);
    check("invalid vPE has no pending SGIs", pending_sgis(), 0);
    M64(ITS + 0x20020) = (1ULL << 32) | 3;
    check("SGIR cannot resurrect invalid vPE", pending_sgis(), 0);
    check("invalid vPE injection has no doorbell", pend[1024] & 1, 0);
    WRITE(scr_el3, scr);
    ml_printf("GICV4.1: checks=%u failures=%u\n", checks, failures);
    return failures != 0;
}
