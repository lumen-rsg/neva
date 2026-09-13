ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    /* PC-relative image: U-Boot may place it at any usable 2 MiB aligned base. */
    . = 0;
    .text : { KEEP(*(.text.boot)) *(.text .text.*) } :text
    . = ALIGN(4096);
    __diagnostic_text_end = .;
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    __diagnostic_rodata_end = .;
    .data : { *(.data .data.*) } :data
    .bss (NOLOAD) : {
        . = ALIGN(16);
        __bss_start = .;
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(4096);
        __bss_end = .;
        __diagnostic_rw_end = .;
        . += 0x1000;
        __diagnostic_stack_bottom = .;
        . += 0x10000;
        __diagnostic_stack_top = .;
        . += 0x1000;
        __diagnostic_exception_stack_bottom = .;
        . += 0x4000;
        __diagnostic_exception_stack_top = .;
        __diagnostic_secondary_stacks = .;
        . += 7 * 0x8000;
        __diagnostic_image_end = .;
    } :data
    __image_size = .;
    .forbidden : { *(.got .got.* .rela.* .rel.* .plt .plt.*) } :data
    ASSERT(SIZEOF(.forbidden) == 0, "diagnostic Image must not need runtime relocations")
    /DISCARD/ : { *(.comment .note.* .eh_frame*) }
}
