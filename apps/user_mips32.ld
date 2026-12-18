OUTPUT_ARCH(mips)
OUTPUT_FORMAT(elf32-tradlittlemips)
ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);   /* PF_R | PF_X */
    data PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

SECTIONS
{
    .text 0x10000 : {
        *(.text .text.*)
    } :text

    . = ALIGN(4096);
    .rodata : {
        . = ALIGN(8);
        *(.rodata .rodata.*)
    } :text

    . = ALIGN(4096);
    .data : {
        . = ALIGN(8);
        *(.data .data.*)
    } :data

    .bss (NOLOAD) : {
        . = ALIGN(16);
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } :data

    /DISCARD/ : {
        *(.MIPS.abiflags)
        *(.reginfo)
        *(.comment)
        *(.note.*)
    }
}
