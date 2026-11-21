/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual Secure EL3 and Non-secure EL1 accesses to AP GIC view banks. */
.arch armv8-a
.global _start
_start:
    msr daifset, #15
    ldr x20, =0x80004000
    ldr w0, [x20, #248] /* Host selects an epoch, never touches the GIC. */
    cbnz w0, lifecycle
    mrs x0, CurrentEL
    str w0, [x20]
    ldr x21, =0x20000000
    mov w0, #6
    str w0, [x21, #0x24] /* Only management owns GICD_SAC. */
    mov x22, #0
1:
    add x23, x21, x22, lsl #23
    cbz x22, 2f
    str wzr, [x23, #0x24] /* OS-view writes must not clear management. */
2:
    ldr w0, [x23, #0x24]
    add x24, x20, #4
    str w0, [x24, x22, lsl #2]
    ldr w0, [x23, #0xc] /* TYPER2 exists only in views 0/1. */
    add x24, x20, #20
    str w0, [x24, x22, lsl #2]
    adr x24, enables
    ldr w0, [x24, x22, lsl #2]
    orr w0, w0, #0x40 /* DS is a read-only reset strap, not writable. */
    str w0, [x23]
    ldr w0, [x23]
    add x24, x20, #36
    str w0, [x24, x22, lsl #2]
    add x22, x22, #1
    cmp x22, #4
    b.ne 1b
    adr x0, vectors
    msr VBAR_EL3, x0
    mov x0, #0x501 /* NS, HCE and AArch64 lower EL. */
    msr SCR_EL3, x0
    mov x0, #(1 << 31)
    msr HCR_EL2, x0
    mov x0, #0x3c5 /* Mask exceptions, EL1h. */
    msr SPSR_EL3, x0
    adr x0, nonsecure
    msr ELR_EL3, x0
    isb
    eret
nonsecure:
    mrs x0, CurrentEL
    str w0, [x20, #52]
    mov x22, #0
3:
    add x23, x21, x22, lsl #23
    ldr w0, [x23]
    add x24, x20, #56
    str w0, [x24, x22, lsl #2]
    mov w0, #5 /* NS may clear bit 1, but cannot set G0/G1S. */
    str w0, [x23]
    ldr w0, [x23]
    add x24, x20, #72
    str w0, [x24, x22, lsl #2]
    ldr w0, [x23, #0x24]
    add x24, x20, #88
    str w0, [x24, x22, lsl #2]
    add x22, x22, #1
    cmp x22, #4
    b.ne 3b
    smc #0
    b .
secure_finish:
    mrs x0, CurrentEL
    str w0, [x20, #104]
    mov x22, #0
4:
    add x23, x21, x22, lsl #23
    ldr w0, [x23]
    add x24, x20, #108
    str w0, [x24, x22, lsl #2]
    add x22, x22, #1
    cmp x22, #4
    b.ne 4b
    ldr w0, [x21, #0x24]
    str w0, [x20, #124]
    mov w0, #0xcafe
    str w0, [x20, #252]
    dsb sy
    b .
enables:
    .word 1, 2, 4, 7

/* Epoch 1 leaves SPI64 active and SPI65 pending across a full reset. */
lifecycle:
    ldr x21, =0x20000000
    ldr x22, =0x21000000 /* CPU0 and SPI64 belong to view2. */
    ldr x23, =0x21800000 /* SPI65 belongs to view3. */
    ldr x24, =0x20080000
    ldr x25, =0x2000f610
    cmp w0, #2
    b.ne setup_irq
    mrs x0, CurrentEL
    str w0, [x20]
    ldr w0, [x21]
    str w0, [x20, #4]
    ldr w0, [x22]
    str w0, [x20, #8]
    ldr w0, [x23]
    str w0, [x20, #12]
    ldr w0, [x24, #0x2c]
    str w0, [x20, #16]
    ldr w0, [x25]
    str w0, [x20, #20]
    ldr w0, [x21, #0x108]
    str w0, [x20, #24]
    ldr w0, [x21, #0x208]
    str w0, [x20, #28]
    ldr w0, [x21, #0x308]
    str w0, [x20, #32]
setup_irq:
    mov w0, #2
    str w0, [x24, #0x2c]
    /* SPI66 stays disabled: its NS ownership-write rejection cannot be
     * attributed to the separate enabled-SPI reassignment restriction.
     */
    mov w0, #46 /* SPI64=view2, SPI65=view3, SPI66=view2. */
    str w0, [x25]
    mov w0, #3
    str w0, [x21, #0x88] /* Group1NS. */
    mov w0, #10
    str w0, [x21, #0xc10] /* Both SPIs edge-triggered. */
    mov w0, #0xa0a0
    str w0, [x21, #0x440]
    str xzr, [x21, #0x6200]
    str xzr, [x21, #0x6208]
    mov w0, #3
    str w0, [x21, #0x108]
    mov w0, #2
    str w0, [x21]
    str w0, [x22]
    str w0, [x23]
    str wzr, [x24, #0x24] /* Power up the redistributor (GICR_PWRR). */
    str wzr, [x24, #0x14]
5:
    ldr w0, [x24, #0x14]
    tbnz w0, #2, 5b
    mov x0, #15
    msr ICC_SRE_EL3, x0
    isb
    /* Open the Secure priority mask before entering Non-secure EL1. */
    mov x0, #255
    msr ICC_PMR_EL1, x0
    adr x0, vectors
    msr VBAR_EL3, x0
    mov x0, #0x501
    msr SCR_EL3, x0
    isb
    mov x0, #15
    msr ICC_SRE_EL2, x0
    mov x0, #(1 << 31)
    msr HCR_EL2, x0
    mov x0, #0x3c5
    msr SPSR_EL3, x0
    adr x0, irq_nonsecure
    msr ELR_EL3, x0
    isb
    eret
irq_nonsecure:
    mov x0, #7
    msr ICC_SRE_EL1, x0
    isb
    msr ICC_CTLR_EL1, xzr /* EOImode0: EOI also deactivates. */
    mov x0, #255
    msr ICC_PMR_EL1, x0
    mov x0, #1
    msr ICC_IGRPEN1_EL1, x0
    isb
    mrs x0, ICC_PMR_EL1
    str w0, [x20, #128]
    mrs x0, ICC_IGRPEN1_EL1
    str w0, [x20, #132]
    ldr w0, [x22]
    str w0, [x20, #136]
    ldr w0, [x22, #0x108]
    str w0, [x20, #140]
    ldr w0, [x22, #0x88]
    str w0, [x20, #144]
    ldr w0, [x22, #0x440]
    str w0, [x20, #148]
    ldr w0, [x20, #248]
    cmp w0, #2
    b.eq reset_irq
    mrs x0, CurrentEL
    str w0, [x20]
    mov w0, #1
    str w0, [x22, #0x208]
    mov w0, #2
    str w0, [x23, #0x208]
    dsb sy
    ldr w0, [x22, #0x208]
    str w0, [x20, #4]
    ldr w0, [x23, #0x208]
    str w0, [x20, #8]
    /* Each view attempts to clear the other view's pending interrupt. */
    mov w0, #2
    str w0, [x22, #0x288]
    mov w0, #1
    str w0, [x23, #0x288]
    dsb sy
    ldr w0, [x22, #0x208]
    str w0, [x20, #12]
    ldr w0, [x23, #0x208]
    str w0, [x20, #16]
    mrs x0, ICC_IAR1_EL1
    str w0, [x20, #20]
    dsb sy
    ldr w0, [x22, #0x308]
    str w0, [x20, #24]
    ldr w0, [x23, #0x308]
    str w0, [x20, #28]
    mov w0, #1
    str w0, [x23, #0x388] /* Wrong-view deactivation must be ignored. */
    str wzr, [x25] /* NS cannot rewrite management ownership. */
    str wzr, [x24, #0x2c]
    dsb sy
    ldr w0, [x22, #0x308]
    str w0, [x20, #32]
    mov x0, #64
    msr ICC_EOIR1_EL1, x0
    isb
    dsb sy
    ldr w0, [x22, #0x308]
    str w0, [x20, #36]
    mrs x0, ICC_IAR1_EL1
    str w0, [x20, #40] /* Foreign pending SPI65 cannot reach CPU0. */
    mov w0, #1
    str w0, [x22, #0x208]
    dsb sy
    mrs x0, ICC_IAR1_EL1
    str w0, [x20, #44]
    ldr w0, [x22, #0x308]
    str w0, [x20, #48]
    ldr w0, [x23, #0x208]
    str w0, [x20, #52]
    smc #0
    b .
reset_irq:
    mrs x0, CurrentEL
    str w0, [x20, #36]
    mrs x0, ICC_IAR1_EL1
    str w0, [x20, #40]
    b lifecycle_done
lifecycle_return:
    ldr w0, [x25]
    str w0, [x20, #56]
    ldr w0, [x24, #0x2c]
    str w0, [x20, #60]
lifecycle_done:
    mov w0, #0xcafe
    str w0, [x20, #252]
    dsb sy
    b .
sync_entry:
    ldr w0, [x20, #248]
    cbnz w0, lifecycle_return
    b secure_finish
.balign 2048
vectors:
    .rept 8
    b .
    .balign 128
    .endr
    b sync_entry /* Lower AArch64 synchronous exception (SMC). */
    .balign 128
    .rept 7
    b .
    .balign 128
    .endr
