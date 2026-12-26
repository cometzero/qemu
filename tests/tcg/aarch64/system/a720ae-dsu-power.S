/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CPU0 owns the cluster PMU. Power it off and back on from CPU1. */
.text
.global main
main:
    msr     s3_0_c15_c5_5, xzr      /* CLUSTERPMSELR */
    isb
    mov     x5, #0x2a
    msr     s3_0_c15_c6_1, x5       /* CLUSTERPMXEVTYPER */
    mov     x5, #0x1234
    msr     s3_0_c15_c6_2, x5       /* CLUSTERPMXEVCNTR */
    isb
    mov     x1, #1
    adr     x2, secondary
    mov     x3, #0
    mov     x0, #3
    movk    x0, #0xc400, lsl #16    /* PSCI CPU_ON */
    hvc     #0
    cbnz    x0, fail
    mov     x0, #2
    movk    x0, #0x8400, lsl #16    /* PSCI CPU_OFF */
    hvc     #0
    b       fail

secondary:
    mov     x1, #0
    adr     x2, resume
    mov     x3, #0
    mov     x4, #0x100000
1:  mov     x0, #3
    movk    x0, #0xc400, lsl #16
    hvc     #0
    cbz     x0, 2f
    cmn     w0, #4                  /* PSCI_ALREADY_ON */
    b.ne    fail
    subs    x4, x4, #1
    b.ne    1b
    b       fail
2:  wfi
    b       2b

resume:
    msr     s3_0_c15_c5_5, xzr
    isb
    mrs     x4, s3_0_c15_c6_2
    mrs     x5, s3_0_c15_c6_1
    mov     x6, #0x1234
    cmp     x4, x6
    b.ne    fail
    cmp     x5, #0x2a
    b.ne    fail
    mov     x3, #0
    b       done
fail:
    mov     x3, #1
done:
    mov     x0, #0x18               /* SYS_EXIT */
    adr     x1, status
    mov     x2, #0x26
    movk    x2, #2, lsl #16
    stp     x2, x3, [x1]
    hlt     #0xf000
.balign 16
status:
    .space 16
