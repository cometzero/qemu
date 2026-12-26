/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Check SPEv1.0 type filtering, instruction and data addresses, and FULL. */
.text
.global main
main:
    mrs     x1, id_aa64dfr0_el1
    ubfx    x1, x1, #32, #4
    cbz     x1, fail
    mrs     x1, S3_0_C9_C10_7         /* PMBIDR_EL1 */
    cmp     x1, #6
    b.ne    fail
    adrp    x2, buffer
    add     x3, x2, #4096
    sub     x4, x3, #192              /* Room for three records. */
    msr     S3_0_C9_C10_1, x4         /* PMBPTR_EL1 */
    orr     x5, x3, #1
    msr     S3_0_C9_C10_0, x5         /* PMBLIMITR_EL1 */
    mov     x5, #256
    msr     S3_0_C9_C9_3, x5          /* PMSIRR_EL1 */
    mov     x5, #1
    mov     x6, #2                    /* E1SPE */
    mov     x7, #0x20000
    orr     x7, x7, #2                /* FT, LD */
    msr     S3_0_C9_C9_4, x7
    msr     S3_0_C9_C9_2, x5          /* PMSICR_EL1 */
    msr     S3_0_C9_C9_0, x6          /* PMSCR_EL1 */
    str     x5, [x2]                  /* Filtered out. */
    msr     S3_0_C9_C9_2, x5
load:
    ldr     x8, [x2]
    msr     S3_0_C9_C9_4, xzr         /* Clear filter. */
    msr     S3_0_C9_C9_2, x5
    str     x8, [x2, #8]
    msr     S3_0_C9_C9_2, x5
    cbnz    x8, taken
    b       fail
taken:
    msr     S3_0_C9_C9_0, xzr
    isb
    mrs     x5, S3_0_C9_C10_1
    cmp     x5, x3
    b.ne    fail
    mrs     x5, S3_0_C9_C10_3         /* PMBSR_EL1 */
    ldr     x6, =0x20001              /* S, buffer full */
    cmp     x5, x6
    b.ne    fail
    msr     S3_0_C9_C10_3, xzr
    mrs     x5, S3_0_C9_C10_3
    cbnz    x5, fail
    ldr     x5, [x4, #1]
    adr     x6, load
    orr     x6, x6, #0x8000000000000000
    orr     x6, x6, #0x2000000000000000
    cmp     x5, x6
    b.ne    fail
    ldrh    w5, [x4, #9]
    cmp     w5, #0x49                 /* LD */
    b.ne    fail
    ldr     x5, [x4, #12]
    cmp     x5, x2
    b.ne    fail
    ldrh    w5, [x4, #73]
    cmp     w5, #0x149                /* ST */
    b.ne    fail
    ldr     x5, [x4, #76]
    add     x6, x2, #8
    cmp     x5, x6
    b.ne    fail
    ldrh    w5, [x4, #137]
    cmp     w5, #0x14a                /* Conditional branch */
    b.ne    fail
    ldr     x5, [x4, #140]
    and     x5, x5, #0x00ffffffffffffff
    adr     x6, taken
    cmp     x5, x6
    cset    x0, ne
    ret
fail:
    mov     x0, #1
    ret

.bss
.balign 4096
buffer:
    .space 4096
