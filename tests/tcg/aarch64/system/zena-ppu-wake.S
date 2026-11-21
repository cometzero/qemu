/* SPDX-License-Identifier: GPL-2.0-or-later */
/* EL3 probe: power-down WFI must restart at RVBAR on a GIC wake_request. */
.arch armv8.7-a
.global _start
_start:
    msr daifset, #15
    ldr x20, =0x80004000
    ldr x21, =0x20080014 /* Secure management GICR_WAKER0. */
    ldr w0, [x20]
    add w0, w0, #1
    str w0, [x20]
    ldr w1, [x21]
    str w1, [x20, #28] /* ProcessorSleep survives CPU-only reset. */
    mov x1, #15
    msr ICC_SRE_EL3, x1
    isb
    mrs x1, ICC_IGRPEN0_EL1
    str w1, [x20, #32] /* The CPU interface is reset, not retained. */
    str wzr, [x21]
awake:
    ldr w1, [x21]
    tbnz w1, #2, awake
    mov x1, #255
    msr ICC_PMR_EL1, x1
    mov x1, #1
    msr ICC_IGRPEN0_EL1, x1
    isb
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #16]
    str w0, [x20, #4] /* Initialization complete for this boot count. */
command:
    mrs x1, ICC_HPPIR0_EL1
    str w1, [x20, #24]
    ldr w1, [x20, #8]
    cbz w1, command
    str wzr, [x20, #8]
    cmp w1, #2
    b.eq ordinary_wfi
    msr ICC_IGRPEN0_EL1, xzr
    isb
    mov w1, #2
    str w1, [x21]
asleep:
    ldr w1, [x21]
    tbz w1, #2, asleep
    str w1, [x20, #36]
    mrs x1, ICC_IGRPEN0_EL1
    str w1, [x20, #40]
    ldr w1, [x20, #44]
    msr S3_0_C15_C3_6, x1 /* IMP_CLUSTERPWRDN_EL1 advice. */
    mov x1, #1
    msr S3_0_C15_C2_7, x1 /* CPUPWRCTLR_EL1.CORE_PWRDN_EN */
    dsb sy
    isb
    wfi
    /* A real power loss cannot return to the instruction following WFI. */
    mov w1, #1
    str w1, [x20, #20]
unexpected:
    b unexpected

ordinary_wfi:
    msr S3_0_C15_C2_7, xzr
    mov w1, #1
    str w1, [x20, #48]
    dsb sy
    isb
    wfi
    mov w1, #1
    str w1, [x20, #52]
    b command

/* A second real core holds the cluster ON until commanded to power down. */
.balign 4096
secondary:
    msr daifset, #15
    ldr x20, =0x80004100
    mov w1, #1
    str w1, [x20, #4]
secondary_command:
    ldr w1, [x20, #8]
    cbz w1, secondary_command
    mov x1, #1
    msr S3_0_C15_C2_7, x1
    dsb sy
    isb
    wfi
    mov w1, #1
    str w1, [x20, #20]
    b unexpected
