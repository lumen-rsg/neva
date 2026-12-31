ENTRY(_start)

/*
 * Let the linker synthesize PT_LOAD segments from non-empty sections so
 * text-only images (zero .data/.bss) never emit an empty misaligned RW PT_LOAD.
 */
SECTIONS
{
    .text 0x10000 : {
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : ALIGN(8) {
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    .data : ALIGN(8) {
        *(.data .data.*)
    }

    .bss : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.comment)
        *(.ARM.attributes)
        *(.note.*)
    }
}
