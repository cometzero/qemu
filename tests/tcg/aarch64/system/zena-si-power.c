/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Local EL2 SI power experiment; controller and victims use separate ELFs. */
#include <stdbool.h>
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define CLUSTER 0x28810000u
#define CORE 0x28840000u
#define KEY 0x28880060u
struct slot {
    uint32_t epoch, count, command, stage, returned, resetreg;
    uint32_t context, idle_config;
    uint64_t idle_tick;
};
#define SLOT(n) ((volatile struct slot *)(uintptr_t)(0x40002000u + (n) * 0x100))
#ifdef CONTROLLER
static void power(uint32_t base, uint32_t value)
{
    REG(KEY) = 0xba;
    REG(base) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void finish(unsigned code);
static void wait_at(volatile uint32_t *p, uint32_t value, bool equal, unsigned line)
{
    for (unsigned i = 0; i < 2000000; i++) {
        if ((*p == value) == equal) { return; }
        __asm__ volatile("yield");
    }
    finish(line);
}
#define wait_value(p,v) wait_at(p,v,true,__LINE__)
#define wait_change(p,v) wait_at(p,v,false,__LINE__)
static void finish(unsigned code)
{
    uint64_t args[] = { 0x20026, code };
    register uint64_t x0 __asm__("x0") = 0x20;
    register void *x1 __asm__("x1") = args;
    __asm__ volatile("hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
    for (;;) {}
}
#define CHECK(x) do { if (!(x)) { finish(__LINE__); } } while (0)
static void delay(void) { for (volatile unsigned i=0; i<100000; i++) {} }
static void say(const char *text)
{
    REG(0x2a400030) = 0x301;
    while (*text) { REG(0x2a400000) = *text++; }
}
void main(void)
{
    volatile struct slot *v = SLOT(0), *sibling = SLOT(1);
    REG(0x2a6b0300) = 1u << 8;
    power(CORE, 8);
    CHECK((REG(CORE + 8) & 15) == 0);
    power(CLUSTER, 0x70008);
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 8);
    delay();
    CHECK(v->epoch == 0); /* Powered ON, but first fetch is still held. */
    REG(0x2a6b0300) = 0;
    power(CORE + 0x100000, 8);
    wait_value(&v->epoch, 1);
    wait_value(&sibling->epoch, 1);
    CHECK(v->resetreg == 0);
    REG(0x2a6b0300) = 1u << 8;
    uint32_t hold_count = v->count;
    wait_change(&v->count, hold_count);
    CHECK(v->epoch == 1);
    REG(0x2a6b0300) = 0;
    delay();
    CHECK(v->epoch == 1); /* Clearing again cannot restart a live core. */
    /* Key is required for each PPU write. */
    REG(CORE) = 0;
    CHECK(REG(CORE) == 8);
    power(CORE, 0);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    uint32_t before = v->count;
    wait_change(&v->count, before);
    v->command = 1;
    wait_value(&v->stage, 1);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    CHECK(REG(CORE + 0x10) == 0x100);
    /* Actual GIC pending interrupt wakes ordinary WFI (DAIF masked). */
    REG(0x30070200) = 1u << 30;
    wait_value(&v->returned, 1);
    REG(0x30070280) = 1u << 30;
    v->command = 2;
    wait_value(&v->stage, 2);
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0);
    before = v->count;
    uint32_t other = sibling->count;
    wait_change(&sibling->count, other);
    CHECK(v->count == before);
    CHECK(v->returned == 1);
    /* Parent cannot switch OFF while the sibling core remains ON. */
    REG(0x40000038) = 1;
    power(CLUSTER, 0x70000);
    CHECK(REG(0x40000038) == 0 && REG(0x4000003c) == 1);
    CHECK((REG(0x40000040) >> 26) == 0x25);
    CHECK((REG(0x40000040) & 0x7f) == 0x50);
    CHECK((REG(CLUSTER + 8) & 15) == 8);
    v->command = 0;
    power(CORE, 8);
    wait_value(&v->epoch, 2);
    CHECK(v->resetreg == 0);
    /* Powerdown WFI alone remains ON, ignoring pending GIC wake. */
    v->command = 2;
    wait_value(&v->stage, 2);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    REG(0x30070200) = 1u << 30;
    delay();
    CHECK(v->returned == 1 && v->epoch == 2);
    REG(0x30070280) = 1u << 30;
    power(CORE, 0x1100);
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x1100);
    power(CORE, 8);
    CHECK(REG(CORE + 8) == 0x1100);
    power(CORE + 0x1c, 1);
    v->command = 0;
    power(CORE, 8);
    wait_value(&v->epoch, 3);
    CHECK(sibling->epoch == 1);
    /* Pending IRQ before PWRDN WFI cannot turn the instruction into a NOP. */
    REG(0x30070200) = 1u << 30;
    v->command = 2;
    wait_value(&v->stage, 2);
    delay();
    CHECK(v->returned == 1);
    REG(0x30070280) = 1u << 30;
    /* Both writes execute before the queued OFF callback can run. */
    power(CORE, 0);
    power(CORE, 8);
    wait_value(&v->epoch, 4);
    CHECK(v->resetreg == 0 && v->returned == 1);
    /* Last-core OFF permits parent OFF; restart leaves RAM intact. */
    v->command = 2;
    sibling->command = 2;
    wait_value(&v->stage, 2);
    wait_value(&sibling->stage, 2);
    power(CORE, 0);
    power(CORE + 0x100000, 0);
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0);
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 0x100008), 0);
    power(CLUSTER, 0x70000);
    CHECK((REG(CLUSTER + 8) & 15) == 0);
    power(CORE, 8);
    CHECK((REG(CORE + 8) & 15) == 0);
    power(CLUSTER, 0x70008);
    wait_value(&v->epoch, 5);
    CHECK(sibling->epoch == 1);
    /* Interrupt-controller-driven OFF/ON, including the last-core parent. */
    power(CLUSTER, 0x01000100);
    power(CORE, 0x100);
    v->command = 3;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x100);
    wait_value((volatile uint32_t *)(uintptr_t)(CLUSTER + 8), 0x01000100);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->epoch, 6);
    CHECK((REG(CLUSTER + 8) & 15) == 8);
    CHECK((REG(CORE + 8) & 15) == 8);
    REG(0x30070280) = 1u << 30;
    /* LOCKED OFF keeps a sticky level wake pending until unlock. */
    power(CORE, 0x1100);
    v->command = 3;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x1100);
    REG(0x30070200) = 1u << 30;
    delay();
    CHECK(v->epoch == 6 && REG(CORE + 8) == 0x1100);
    power(CORE + 0x1c, 1);
    wait_value(&v->epoch, 7);
    REG(0x30070280) = 1u << 30;
    /* Static ON demand also wakes a dynamic OFF parent without an IRQ edge. */
    power(CORE, 0x100);
    v->command = 3;
    wait_value((volatile uint32_t *)(uintptr_t)(CLUSTER + 8), 0x01000100);
    power(CORE, 8);
    wait_value(&v->epoch, 8);
    CHECK(sibling->epoch == 1);
    /* FULL_RET preserves CPU context and uses architectural counter ticks. */
    power(CORE, 0x105);
    v->idle_config = 7 << 4;
    v->command = 4;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x105);
    CHECK(REG(CORE + 0x10) == 0x20);
    CHECK((REG(CLUSTER + 8) & 15) == 8);
    uint64_t tick;
    __asm__ volatile("mrs %0,cntpct_el0" : "=r"(tick));
    CHECK(tick - v->idle_tick >= 512);
    CHECK(v->epoch == 8 && v->context == 0);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->context, 7);
    CHECK(v->epoch == 8 && (REG(CORE + 8) & 15) == 8);
    REG(0x30070280) = 1u << 30;
    /* Disabled WFIRET leaves ordinary WFI powered ON. */
    v->context = 0;
    v->idle_config = 0;
    v->command = 4;
    wait_value(&v->stage, 4);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->context, 7);
    REG(0x30070280) = 1u << 30;
    /* Policy change while retained cannot leave executing CPU in status5. */
    v->context = 0;
    v->idle_config = 1 << 4;
    v->command = 4;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x105);
    power(CORE, 0);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->context, 7);
    CHECK((REG(CORE + 8) & 15) == 8 && v->epoch == 8);
    REG(0x30070280) = 1u << 30;
    /* WFE retention wakes on SEV, preserving the same architectural context. */
    power(CORE, 0x105);
    v->context = 0;
    v->idle_config = 2 << 7;
    v->command = 5;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x105);
    __asm__ volatile("sev" ::: "memory");
    wait_value(&v->context, 7);
    CHECK((REG(CORE + 8) & 15) == 8 && v->epoch == 8);
    /* Wake asserted before PWRDN WFI completes OFF then resets exactly once. */
    power(CORE, 0x100);
    REG(0x30070200) = 1u << 30;
    v->command = 3;
    wait_value(&v->epoch, 9);
    delay();
    CHECK(v->epoch == 9);
    REG(0x30070280) = 1u << 30;
    /* A GIC WakeRequest already high before ordinary WFI must not be lost. */
    power(CORE, 0x105);
    REG(0x30060014) = 2;
    REG(0x30070200) = 1u << 30;
    v->context = 0;
    v->idle_config = 7 << 4;
    v->command = 4;
    wait_value(&v->context, 7);
    CHECK(v->epoch == 9 && (REG(CORE + 8) & 15) == 8);
    REG(0x30070280) = 1u << 30;
    REG(0x30060014) = 0;
    /* Shared peripheral interrupt wake uses the SI view/affinity route. */
    REG(0x30006138) = 0x10000;
    REG(0x3000613c) = 0;
    REG(0x30000104) = 1u << 7;
    power(CORE, 0x100);
    v->command = 3;
    wait_value((volatile uint32_t *)(uintptr_t)(CLUSTER + 8), 0x01000100);
    REG(0x30000204) = 1u << 7;
    wait_value(&v->epoch, 10);
    REG(0x30000284) = 1u << 7;
    /* Two simultaneous wake requests start each core once after parent ON. */
    power(CORE + 0x100000, 8);
    wait_value(&sibling->epoch, 2);
    power(CORE + 0x100000, 0x100);
    for (unsigned pass = 0; pass < 2; pass++) {
        v->command = 3;
        sibling->command = 3;
        wait_value((volatile uint32_t *)(uintptr_t)(CLUSTER + 8), 0x01000100);
        REG(0x30070200) = 1u << 30;
        REG(0x30090200) = 1u << 30;
        wait_value(&v->epoch, 11 + pass);
        wait_value(&sibling->epoch, 3 + pass);
        REG(0x30070280) = 1u << 30;
        REG(0x30090280) = 1u << 30;
    }
    /* Dynamic minimum FULL_RET brings an OFF core back to powered ON. */
    v->command = 3;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x100);
    power(CORE, 0x105);
    wait_value(&v->epoch, 13);
    CHECK(REG(CORE + 0xfb0) & (1u << 26));
    /* A retention deadline remains pending while its counter is stopped. */
    power(CORE, 0x105);
    say("SI_COUNTER_STOP_READY\n");
    uint64_t previous;
    do {
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(previous));
        delay();
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(tick));
    } while (tick != previous);
    v->context = 0;
    v->idle_config = 7 << 4;
    v->command = 4;
    wait_value(&v->stage, 4);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    say("SI_COUNTER_STOPPED_PASS\n");
    while (tick == previous) {
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(tick));
    }
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x105);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->context, 7);
    CHECK(v->epoch == 13);
    REG(0x30070280) = 1u << 30;
    /* An IRQ cancels the unreachable deadline; restart cannot re-retain. */
    say("SI_COUNTER_CANCEL_READY\n");
    do {
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(previous));
        delay();
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(tick));
    } while (tick != previous);
    v->context = 0;
    v->command = 4;
    wait_value(&v->stage, 4);
    delay();
    CHECK((REG(CORE + 8) & 15) == 8);
    REG(0x30070200) = 1u << 30;
    wait_value(&v->context, 7);
    REG(0x30070280) = 1u << 30;
    say("SI_COUNTER_CANCELLED_PASS\n");
    while (tick == previous) {
        __asm__ volatile("mrs %0,cntpct_el0" : "=r"(tick));
    }
    delay();
    CHECK((REG(CORE + 8) & 15) == 8 && v->epoch == 13);
    /* Rewriting policy cannot discard a queued level-wake resume. */
    v->context = 0;
    v->command = 4;
    wait_value((volatile uint32_t *)(uintptr_t)(CORE + 8), 0x105);
    REG(0x30060014) = 2;
    REG(0x30070200) = 1u << 30;
    power(CORE, 0x105);
    wait_value(&v->context, 7);
    CHECK(v->epoch == 13 && (REG(CORE + 8) & 15) == 8);
    REG(0x30070280) = 1u << 30;
    REG(0x30060014) = 0;
    CHECK(REG(0x40000020) == 0);
    say("SI_POWER_PASS\n");
    finish(0);
}
__asm__(".global _start\n_start:\nldr x2,=vector_base\nmsr vbar_el2,x2\nldr x0, =0x12007f000\nmov sp,x0\nb main");
#else
void main(void)
{
    uint64_t affinity, reg;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    unsigned core = (affinity >> 8) & 255;
    volatile struct slot *v = SLOT(core);
    __asm__ volatile("mrs %0, S3_0_C15_C2_7" : "=r"(reg));
    v->resetreg = reg;
    v->stage = 0;
    v->epoch++;
    __asm__ volatile("msr daifset, #15\nmov x0,#15\nmsr icc_sre_el2,x0\n"
                     "mov x0,#255\nmsr icc_pmr_el1,x0\nmov x0,#1\n"
                     "msr icc_igrpen0_el1,x0\nisb" ::: "x0", "memory");
    REG(0x30200000) = 3;
    REG(0x30260014 + core * 0x20000) = 0;
    REG(0x30270100 + core * 0x20000) = 1u << 30;
    for (;;) {
        v->count++;
        if (v->command == 1) {
            v->command = 0;
            v->stage = 1;
            __asm__ volatile("dsb sy\nwfi" ::: "memory");
            v->returned++;
        } else if (v->command == 4 || v->command == 5) {
            uint64_t gpr, fp, system;
            unsigned event = v->command == 5;
            if (event) {
                __asm__ volatile("sevl\nwfe" ::: "memory");
            }
            v->command = 0;
            v->stage = 4;
            __asm__ volatile("msr S3_0_C15_C2_7,%0\nmsr cptr_el2,xzr\nisb"
                             :: "r"((uint64_t)v->idle_config) : "memory");
            __asm__ volatile("mrs %0,cntpct_el0" : "=r"(reg));
            v->idle_tick = reg;
            __asm__ volatile(".arch_extension fp\nmov x19,#0x1234\nfmov d0,x19\nmsr tpidr_el2,x19\n"
                             "dsb sy\ncbnz %w3,1f\nwfi\nb 2f\n1:wfe\n2:mov %0,x19\nfmov %1,d0\nmrs %2,tpidr_el2"
                             : "=r"(gpr), "=r"(fp), "=r"(system) : "r"(event) : "x19", "v0", "memory");
            v->context = (gpr == 0x1234) | ((fp == 0x1234) << 1) |
                         ((system == 0x1234) << 2);
            v->stage = 0;
        } else if (v->command == 3) {
            v->command = 0;
            REG(0x30260014 + core * 0x20000) = 2;
            v->stage = 3;
            __asm__ volatile("mov x0,#1\nmsr S3_0_C15_C2_7,x0\nisb\nwfi" ::: "x0", "memory");
            v->returned = 0xbad;
        } else if (v->command == 2) {
            v->command = 0;
            v->stage = 2;
            __asm__ volatile("mov x0,#1\nmsr S3_0_C15_C2_7,x0\nisb\nwfi" ::: "x0", "memory");
            v->returned = 0xbad;
        }
    }
}
__asm__(".global _start\n_start:\nldr x2,=vector_base\nmsr vbar_el2,x2\nldr x0,=0x14007f000\nmrs x1,mpidr_el1\nubfx x1,x1,#8,#8\nlsl x1,x1,#12\nsub x0,x0,x1\nmov sp,x0\nb main");
#endif
__asm__(".balign 2048\nvector_base:\n.rept 16\nb fault\n.space 124\n.endr\n"
        "fault:\nstp x0,x1,[sp,#-16]!\nmov x0,#0x40000000\nldr w1,[x0,#56]\ncbz w1,2f\n"
        "mrs x1,esr_el2\nstr x1,[x0,#64]\nstr wzr,[x0,#56]\nldr w1,[x0,#60]\nadd w1,w1,#1\nstr w1,[x0,#60]\n"
        "mrs x1,elr_el2\nadd x1,x1,#4\nmsr elr_el2,x1\nldp x0,x1,[sp],#16\neret\n"
        "2:mrs x1,esr_el2\nstr x1,[x0,#32]\n"
        "mrs x1,elr_el2\nstr x1,[x0,#40]\n1:wfi\nb 1b");
