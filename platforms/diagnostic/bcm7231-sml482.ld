OUTPUT_ARCH(mips)
ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}

MEMORY
{
    RAM (rwx) : ORIGIN = 0x80200000, LENGTH = 2M
}

SECTIONS
{
    . = ORIGIN(RAM);
    .text : ALIGN(16)
    {
        KEEP(*(.text.boot))
        *(.text .text.*)
    } > RAM :text
    . = ALIGN(4096);
    __diagnostic_text_end = .;

    .rodata : ALIGN(16)
    {
        *(.rodata .rodata.*)
    } > RAM :rodata
    . = ALIGN(4096);
    __diagnostic_rodata_end = .;

    .data : ALIGN(16)
    {
        *(.data .data.*)
        *(.got .got.*)
    } > RAM :data

    .bss (NOLOAD) : ALIGN(16)
    {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4096);
        __bss_end = .;
        __diagnostic_rw_end = .;
        . += 0x1000;
        __diagnostic_stack_bottom = .;
        . += 0x8000;
        __diagnostic_stack_top = .;
        . += 0x1000;
        __diagnostic_exception_stack_bottom = .;
        . += 0x4000;
        __diagnostic_exception_stack_top = .;
        __diagnostic_image_end = .;
    } > RAM :data

    /DISCARD/ :
    {
        *(.comment .note* .eh_frame* .MIPS.abiflags .reginfo .pdr .gnu.attributes .mdebug*)
    }
}
