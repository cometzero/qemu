/* SPDX-License-Identifier: GPL-2.0-or-later */
/* AP16 EL3 probe: index = Aff2 * 4 + Aff1 (Aff0 is always zero). */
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
    ldr x21, =0x20080000
    add x21, x21, x19, lsl #18
    ldr w22, [x20]
    add w22, w22, #1
    str w22, [x20]
    ldr w1, [x21, #20]
    str w1, [x20, #28]
    mov x1, #15
    msr ICC_SRE_EL3, x1
    isb
    mrs x1, ICC_IGRPEN0_EL1
    str w1, [x20, #32]
    mov x1, #0x407
    msr scr_el3, x1
    str wzr, [x21, #20]
1:  ldr w1, [x21, #20]
    tbnz w1, #2, 1b
    mov x1, #255
    msr ICC_PMR_EL1, x1
    mov x1, #1
    msr ICC_IGRPEN0_EL1, x1
    msr ICC_IGRPEN1_EL3, x1
    isb
    mrs x1, ICC_IAR0_EL1
    str w1, [x20, #16]
    msr ICC_EOIR0_EL1, x1
    mrs x1, ICC_IAR1_EL1
    str w1, [x20, #24]
    msr ICC_EOIR1_EL1, x1
    str w22, [x20, #4]
command:
    ldr w1, [x20, #8]
    cbz w1, command
    str wzr, [x20, #8]
    cmp w1, #2
    b.eq send_sgi
    msr ICC_IGRPEN0_EL1, xzr
    msr ICC_IGRPEN1_EL3, xzr
    isb
    mov w1, #2
    str w1, [x21, #20]
2:  ldr w1, [x21, #20]
    tbz w1, #2, 2b
    msr S3_0_C15_C3_6, xzr
    mov x1, #1
    msr S3_0_C15_C2_7, x1
    dsb sy
    isb
    wfi
    mov w1, #1
    str w1, [x20, #20]
3:  b 3b
send_sgi:
    ldr x1, [x20, #48]
    msr ICC_SGI0R_EL1, x1
    isb
    ldr w1, [x20, #56]
    add w1, w1, #1
    str w1, [x20, #56]
    b command
