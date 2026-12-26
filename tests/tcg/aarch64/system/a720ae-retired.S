/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Non-icount A64 PMUv3: direct branches, overflow and disable. */
.text
.global main
main:
    mrs     x0, pmceid0_el0
    tbz     x0, #8, fail
    mov     x0, #(1 << 17)
    msr     mdcr_el3, x0             /* SPME */
    mrs     x0, scr_el3
    orr     x0, x0, #1
    msr     scr_el3, x0
    isb
    mov     x0, #6
    msr     mdcr_el2, x0             /* HPMN */
    mov     x0, #8
    msr     pmevtyper0_el0, x0
    mov     x0, #-128
    msr     pmevcntr0_el0, x0
    mov     x0, #1
    msr     pmcntenset_el0, x0
    msr     pmcr_el0, x0
    isb
    mrs     x1, pmevcntr0_el0
    mov     x2, #256
1:  subs    x2, x2, #1
    b.ne    1b
    mrs     x3, pmevcntr0_el0
    msr     pmcntenclr_el0, x0
    isb
    sub     w3, w3, w1
    cmp     w3, #514                 /* mrs, mov, 256 * (subs, b.ne) */
    b.ne    fail
    mrs     x1, pmovsclr_el0
    tbz     x1, #0, fail
    mrs     x1, pmevcntr0_el0
    nop
    mrs     x2, pmevcntr0_el0
    cmp     x1, x2
    cset    x0, ne
    ret
fail:
    mov     x0, #1
    ret
