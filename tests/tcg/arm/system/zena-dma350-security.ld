/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
PHDRS {
    secure PT_LOAD FLAGS(5);
    nonsecure PT_LOAD FLAGS(5);
    veneer PT_LOAD FLAGS(5);
}
SECTIONS {
    .vectors 0x31000000 : { KEEP(*(.vectors)) } :secure
    .text : { *(.text*) *(.rodata*) } :secure
    .ns_vectors 0x21040000 : { KEEP(*(.ns_vectors)) } :nonsecure
    .ns_text : { *(.ns_text*) } :nonsecure
    .nsc 0x3103e000 : { KEEP(*(.nsc)) } :veneer
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment*) }
}
