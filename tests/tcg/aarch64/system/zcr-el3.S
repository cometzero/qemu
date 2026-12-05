/*
 * ZCR_EL3 checks CPTR_EL3.EZ independently of CPTR_EL3.TFP.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
    .text
    .global main
    .type main, %function
main:
    mrs     x4, vbar_el3
    mrs     x5, cptr_el3
    adr     x6, vectors
    msr     vbar_el3, x6
    mov     x6, #(1 << 8)
    orr     x6, x6, #(1 << 10)
    msr     cptr_el3, x6
    isb

    /* With EZ=1 and TFP=1 both ZCR accesses must succeed. */
    mov     x7, #0
    mov     x1, #1
    msr     zcr_el3, x1
    isb
    mrs     x2, zcr_el3
    cmp     x2, x1
    b.ne    fail

    /*
     * Each probe must trap at the indicated instruction and return the
     * expected ESR_EL3.EC. An unexpected trap takes the failure path.
     */
    .macro expect_trap ec, op:vararg
    adr     x7, 1f
    mov     x8, #-1
1:  \op
    cmp     x8, #\ec
    b.ne    fail
    .endm

    expect_trap 0x07, fmov d0, xzr
    expect_trap 0x07, ptrue p0.b

    /* With EZ=0 the SVE trap takes precedence over the FP trap. */
    mov     x6, #(1 << 10)
    msr     cptr_el3, x6
    isb
    expect_trap 0x19, mrs x2, zcr_el3
    expect_trap 0x19, msr zcr_el3, x1
    expect_trap 0x19, ptrue p0.b

    mov     x0, #0
restore:
    msr     cptr_el3, x5
    msr     vbar_el3, x4
    isb
    ret
fail:
    mov     x0, #1
    b       restore

    .balign 2048
vectors:
    .rept   16
    .balign 128
    b       exception
    .endr
exception:
    mrs     x9, elr_el3
    cmp     x9, x7
    b.ne    fail
    mrs     x8, esr_el3
    lsr     x8, x8, #26
    add     x9, x9, #4
    msr     elr_el3, x9
    eret
