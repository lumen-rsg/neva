ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);    /* PF_R | PF_X */
    rodata PT_LOAD FLAGS(4);  /* PF_R */
    data PT_LOAD FLAGS(6);    /* PF_R | PF_W */
}

SECTIONS
{
    /* QEMU virt starts at 0x40000000 */
    . = 0x40000000;

    .text : {
        __text_start = .;
        KEEP(*(.text.boot))
        *(.text .text.*)
    } :text
    . = ALIGN(4096);
    __text_end = .;

    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    __rodata_end = .;

    .data : { *(.data .data.*) } :data

    .bss (NOLOAD) : {
        . = ALIGN(16);
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } :data

    /* Reserve per-CPU stacks: 64KB each for up to MAX_CPUS CPUs */
    . = ALIGN(4096);
    __cpu_stacks_start = .;
    . += 0x10000 * 8;           /* 8 CPUs * 64KB = 512KB */
    __cpu_stacks_end = .;
    _stack_top = __cpu_stacks_start + 0x10000;  /* CPU 0 stack top */

    __end = .;
}
