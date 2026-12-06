/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test ZCR_ELn accesses independently of FP/SIMD traps at EL3. */

.arch_extension sve

/* Verify that exactly this instruction traps with the requested ESR_EL3.EC. */
.macro expect_trap ec, insn:vararg
    mov     x10, #\ec
    adr     x9, 1f
1:  \insn
    cbnz    x9, fail
.endm

.macro check_zcr reg
    mov     x1, #1
    msr     \reg, x1
    isb
    mrs     x2, \reg
    cmp     x2, x1
    b.ne    fail
.endm

.text
.global main
main:
    mrs     x6, cptr_el3
    mrs     x7, vbar_el3
    adr     x0, vectors
    msr     vbar_el3, x0
    mov     x9, xzr

    /* Permit SVE while trapping FP. ZCR registers are still accessible. */
    orr     x0, x6, #(1 << 8)          /* EZ */
    orr     x0, x0, #(1 << 10)         /* TFP */
    msr     cptr_el3, x0
    isb
    check_zcr zcr_el1
    check_zcr zcr_el2
    check_zcr zcr_el3
    expect_trap 0x07, fadd d0, d0, d0

    /* Trap SVE, permit FP: both reads and writes of ZCR must now trap. */
    bic     x0, x0, #(1 << 8)
    bic     x0, x0, #(1 << 10)
    msr     cptr_el3, x0
    isb
    fadd    d0, d0, d0
    expect_trap 0x19, mrs x2, zcr_el3
    expect_trap 0x19, msr zcr_el3, x1
    /* With both traps active the exception class still identifies the access. */
    orr     x0, x0, #(1 << 10)
    msr     cptr_el3, x0
    isb
    expect_trap 0x19, mrs x2, zcr_el3
    expect_trap 0x19, msr zcr_el3, x1
    expect_trap 0x07, fadd d0, d0, d0

    mov     x0, #0
    b       done
fail:
    mov     x0, #1
done:
    msr     cptr_el3, x6
    msr     vbar_el3, x7
    isb
    ret

.balign 2048
vectors:
    .irp slot, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .if \slot == 4                     /* Synchronous exception, current ELh. */
    b       sync
    .else
    b       unexpected
    .endif
    .balign 128
    .endr

sync:
    mrs     x11, elr_el3
    cmp     x11, x9
    b.ne    unexpected
    mrs     x12, esr_el3
    lsr     x12, x12, #26
    cmp     x12, x10
    b.ne    unexpected
    add     x11, x11, #4
    msr     elr_el3, x11
    mov     x9, xzr
    eret
unexpected:
    adr     x11, fail
    msr     elr_el3, x11
    eret
