/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FULL_RET diagnostic: actual timer wake and retained register/RAM state. */
#ifndef TIMER_CTL
#define TIMER_CTL cntp_ctl_el0
#define TIMER_CVAL cntp_cval_el0
#endif
.arch armv8.7-a
.global _start
_start:
    msr daifset, #15
    mrs x0, mpidr_el1
    ubfx x1, x0, #16, #8
    ubfx x2, x0, #8, #8
    add x19, x2, x1, lsl #2
    ldr x20, =0x80004000
    add x20, x20, x19, lsl #8
    str x0, [x20, #64]
    mrs x0, CurrentEL
    str w0, [x20, #72]
    ldr w0, [x20]
    add w0, w0, #1
    str w0, [x20]
    msr TIMER_CTL, xzr
    msr S3_0_C15_C2_7, xzr
    mov x24, #0xcafe
    str x24, [x20, #96]
    mov x1, #15
    msr ICC_SRE_EL3, x1
    isb
    ldr x21, =0x20080000
    add x21, x21, x19, lsl #18
    str wzr, [x21, #20]
1:  ldr w1, [x21, #20]
    tbnz w1, #2, 1b
    mov x1, #255
    msr ICC_PMR_EL1, x1
    mov x1, #1
    msr ICC_IGRPEN0_EL1, x1
    isb
    str w1, [x20, #4]
command:
    ldr w22, [x20, #8]
    cbz w22, command
    str wzr, [x20, #8]
    cmp w22, #6
    b.eq send_event
    cmp w22, #5
    b.eq wait_event
    cmp w22, #2
    b.eq unmask
    cmp w22, #4
    b.eq disabled
    ldr x0, [x20, #88]
    msr S3_0_C15_C2_7, x0
    isb
    /* Program a 100ms future deadline from the actual counter frequency. */
    mrs x1, cntfrq_el0
    str w1, [x20, #84]
    mov x2, #10
    udiv x1, x1, x2
    mrs x2, cntpct_el0
    add x23, x2, x1
    str x23, [x20, #40]
    msr TIMER_CVAL, x23
    mov x1, #3 /* ENABLE | IMASK */
    cmp w22, #1
    b.eq masked
    mov x1, #1
    msr TIMER_CTL, x1
    isb
    /* No pending interrupt may precede the future expiration. */
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #20]
    mrs x1, cntpct_el0
    str x1, [x20, #32]
    mov w1, #13
    str w1, [x20, #28] /* About to enter ordinary WFI. */
    dsb sy
    isb
#ifdef WAIT_WFE
    sevl
    wfe
    wfe
#else
    wfi
#endif
    str x24, [x20, #104]
    mrs x0, S3_0_C15_C2_7
    str x0, [x20, #112]
    mrs x1, cntpct_el0
    str x1, [x20, #48]
    b acknowledge
masked:
    msr TIMER_CTL, x1
    isb
    mov w1, #11
    str w1, [x20, #28]
2:  mrs x1, TIMER_CTL
    str w1, [x20, #24]
    mrs x2, cntpct_el0
    str x2, [x20, #48]
    tbz x1, #2, 2b
    str w1, [x20, #24]
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #20]
    b complete
unmask:
    mov x1, #1
    msr TIMER_CTL, x1
    isb
    wfi
acknowledge:
    mrs x1, ICC_IAR0_EL1
    str w1, [x20, #16]
    msr TIMER_CTL, xzr
    isb
    msr ICC_EOIR0_EL1, x1
    isb
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #80]
    b complete
disabled:
    msr TIMER_CTL, xzr
    mrs x1, cntpct_el0
    sub x1, x1, #1
    msr TIMER_CVAL, x1 /* Expired CVAL must not assert when disabled. */
    isb
    mrs x1, TIMER_CTL
    str w1, [x20, #24]
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #20]
send_event:
    sev
    b complete
wait_event:
    ldr x0, [x20, #88]
    msr S3_0_C15_C2_7, x0
    isb
    mov w1, #15
    str w1, [x20, #28]
    dsb sy
    sevl
    wfe
    wfe
    str x24, [x20, #104]
    b complete
complete:
    str w22, [x20, #12]
    b command
