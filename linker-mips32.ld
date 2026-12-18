OUTPUT_ARCH(mips)
OUTPUT_FORMAT(elf32-tradlittlemips)
ENTRY(_start)

SECTIONS
{
    . = 0x80100000;
    PROVIDE(__image_phys_base = 0x00100000);

    .text : ALIGN(4096) {
        __text_start = .;
        *(.text.boot)
        *(.text .text.*)
        __text_end = .;
    }

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(4096) {
        *(.data .data.*)
    }

    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
        . = ALIGN(4096);
        __cpu_stack_slots_start = .;
        __cpu_stacks_start = .;
        . += 0x4000;
        __stack_top = .;
        . = ALIGN(4096);
        __end = .;
    }

    /DISCARD/ : {
        *(.MIPS.abiflags)
        *(.reginfo)
        *(.comment)
        *(.note.*)
        *(.eh_frame*)
    }
}
