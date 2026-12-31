ENTRY(_start)
PHDRS
{
    boot PT_LOAD FLAGS(5);
    tables PT_LOAD FLAGS(6);
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    __image_phys_base = DEFINED(__platform_phys_base) ? __platform_phys_base : 0x40000000;
    __image_virt_base = 0xffff800000000000;
    . = __image_phys_base;
    .boot : { KEEP(*(.text.boot)) } :boot
    . = ALIGN(4096);
    .boot_tables (NOLOAD) : {
        __boot_tables_phys = .;
        . += 8 * 4096;
    } :tables
    ASSERT(. <= __image_phys_base + 0x10000, "physical trampoline exceeds 64 KiB")

    . = __image_virt_base + 0x10000;
    .text : AT(__image_phys_base + 0x10000) {
        __text_start = .;
        *(.text .text.*)
    } :text
    . = ALIGN(4096);
    __text_end = .;
    .rodata : AT(ADDR(.rodata) - __image_virt_base + __image_phys_base) {
        *(.rodata .rodata.*)
    } :rodata
    . = ALIGN(4096);
    __rodata_end = .;
    .data : AT(ADDR(.data) - __image_virt_base + __image_phys_base) {
        *(.data.stack_chk_guard)
        . = ALIGN(64);
        *(.data .data.*)
    } :data
    .bss (NOLOAD) : AT(ADDR(.bss) - __image_virt_base + __image_phys_base) {
        . = ALIGN(16);
        __bss_start = .;
        . = ALIGN(64);
        *(.bss.port_registry_lock)
        . = ALIGN(64);
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
        . = ALIGN(4096);
        __cpu_stack_slots_start = .;
        . += 4096;
        __cpu_stacks_start = .;
        . += 0x11000 * 8 - 4096;
        __cpu_stacks_end = .;
        _stack_top = __cpu_stacks_start + 0x10000;
        __end = .;
    } :data
    __bss_phys_start = __bss_start - __image_virt_base + __image_phys_base;
    __bss_phys_end = __bss_end - __image_virt_base + __image_phys_base;
    __end_phys = __end - __image_virt_base + __image_phys_base;
    __cpu_stacks_phys = __cpu_stacks_start - __image_virt_base + __image_phys_base;
    ASSERT(__end_phys <= __image_phys_base + 0x40000000, "Image exceeds bootstrap RAM view")
    __kernel_image_size = __end_phys - __image_phys_base;
    secondary_entry = __secondary_phys - __image_phys_base + __image_virt_base;
}
