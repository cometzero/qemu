/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Four loads on two lines, L1D and shared DSU, including wrap and disable. */
.text
.global main
main:
    mrs     x0, pmceid0_el0
    tbz     x0, #3, fail
    tbz     x0, #4, fail
    mov     x0, #(1 << 17)
    msr     mdcr_el3, x0
    mrs     x0, scr_el3
    orr     x0, x0, #1
    msr     scr_el3, x0
    isb
    mov     x0, #6
    msr     mdcr_el2, x0
    mov     x0, #4
    msr     pmevtyper0_el0, x0
    mov     x0, #3
    msr     pmevtyper1_el0, x0
    mov     x1, #-2
    msr     pmevcntr0_el0, x1
    msr     pmevcntr1_el0, xzr
    msr     pmcntenset_el0, x0

    msr     s3_0_c15_c5_5, xzr      /* CLUSTERPMSELR */
    isb
    mov     x2, #0x2b
    msr     s3_0_c15_c6_1, x2       /* CLUSTERPMXEVTYPER */
    msr     s3_0_c15_c6_2, x1       /* CLUSTERPMXEVCNTR */
    mov     x3, #1
    msr     s3_0_c15_c5_5, x3
    isb
    mov     x2, #0x2a
    msr     s3_0_c15_c6_1, x2
    msr     s3_0_c15_c6_2, xzr
    msr     s3_0_c15_c5_1, x0       /* CLUSTERPMCNTENSET */
    msr     s3_0_c15_c5_6, x3       /* CLUSTERPMINTENSET */
    msr     s3_0_c15_c5_0, x3       /* CLUSTERPMCR */
    msr     pmcr_el0, x3
    isb
    adr     x4, lines
    ldr     x5, [x4]
    ldr     x5, [x4, #8]
    ldr     x5, [x4, #64]
    ldr     x5, [x4]
    msr     pmcntenclr_el0, x0
    msr     s3_0_c15_c5_2, x0       /* CLUSTERPMCNTENCLR */
    isb
    ldr     x5, [x4, #128]

    mrs     x1, pmevcntr0_el0
    cmp     w1, #2
    b.ne    fail
    mrs     x1, pmevcntr1_el0
    cmp     w1, #2
    b.ne    fail
    mrs     x1, pmovsclr_el0
    tbz     x1, #0, fail
    mrs     x1, s3_0_c15_c6_2
    cmp     w1, #2
    b.ne    fail
    msr     s3_0_c15_c5_5, xzr
    isb
    mrs     x1, s3_0_c15_c6_2
    cbnz    w1, fail
    mrs     x1, s3_0_c15_c5_4       /* CLUSTERPMOVSCLR */
    tbz     x1, #0, fail
    msr     s3_0_c15_c5_4, x3
    isb
    mrs     x1, s3_0_c15_c5_4
    cbnz    x1, fail
    mov     x0, #0
    ret
fail:
    mov     x0, #1
    ret
.balign 64
lines:
    .space 192
