/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Cortex-A720AE core RAM UC pseudo-fault delivery to EL3. */
.macro inject_uc
    mov     x0, #32
    msr     S3_0_C5_C4_6, x0       /* ERXPFGCDN_EL1 */
    mov     x0, #0x80000000
    orr     x0, x0, #2             /* CDNEN | UC */
    msr     S3_0_C5_C4_5, x0       /* ERXPFGCTL_EL1 */
    isb
    mov     x1, #4096
1:  subs    x1, x1, #1
    b.ne    1b
.endm

.text
.global main
main:
    adr     x0, vectors
    msr     vbar_el3, x0
    mrs     x0, scr_el3
    orr     x0, x0, #8              /* SCR_EL3.EA */
    msr     scr_el3, x0
    isb
    mov     x0, #1
    msr     S3_0_C5_C3_1, x0       /* ERRSELR_EL1 */
    isb
    msr     daifset, #4
    mov     x3, #0
    inject_uc
    hint    #16                     /* ESB */
    mrs     x1, S3_0_C12_C1_1       /* DISR_EL1 */
    ldr     x2, =0x80000211
    cmp     x1, x2
    b.ne    fail
    mrs     x0, S3_0_C5_C4_2
    msr     S3_0_C5_C4_2, x0
    msr     daifclr, #4
    isb
    mov     x3, #1
    inject_uc
fail:
    mov     x0, #1
    ret

.balign 2048
vectors:
    .irp slot, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .if \slot == 7                  /* SError, current ELh */
    b       serror
    .else
    b       fail
    .endif
    .balign 128
    .endr

serror:
    cbz     x3, fail
    mrs     x1, esr_el3
    ldr     x2, =0xbe000211
    cmp     x1, x2
    b.ne    fail
    mrs     x1, S3_0_C5_C4_2       /* ERXSTATUS_EL1 */
    and     x1, x1, #0x60000000
    mov     x2, #0x60000000
    cmp     x1, x2
    cset    x0, ne
    ret
