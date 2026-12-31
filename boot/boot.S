// Physical QEMU entry; no high C pointers are used before TTBR1 is installed.
.section .text.boot, "ax"
.global _start
_start:
    b .L_primary_entry
    .long 0
    .quad 0
    .quad __kernel_image_size
    .quad 8
    .quad 0, 0, 0
    .long 0x644d5241
    .long 0
.L_primary_entry:
    msr daifset, #15
    mov x19, x0                    // Firmware DTB PA, or zero for the QEMU helper
    mov x20, #0
    b .L_normalize

.global __secondary_phys
__secondary_phys:
    msr daifset, #15
    cbz x0, .L_hang
    cmp x0, #8
    b.hs .L_hang
    mov x20, x0                    // PSCI context is the logical CPU index
    mov x19, xzr
.L_normalize:
    msr spsel, #1
    ldr x1, =__cpu_stacks_phys
    mov x2, #0x11
    lsl x2, x2, #12
    madd x1, x20, x2, x1
    add x1, x1, #0x10000
    mov sp, x1
    mrs x0, CurrentEL
    cmp x0, #4
    b.eq .L_el1
    cmp x0, #8
    b.ne .L_hang
    mov x0, #(1 << 31)
    msr hcr_el2, x0
    mov x0, #3
    msr cnthctl_el2, x0
    msr cntvoff_el2, xzr
    mov x0, #0x33ff
    msr cptr_el2, x0
    mov x0, #15
    msr ICC_SRE_EL2, x0
    isb
    msr ICH_HCR_EL2, xzr
    mov x0, #0x0800
    movk x0, #0x30d0, lsl #16
    msr sctlr_el1, x0
    mov x0, sp
    msr sp_el1, x0
    adr x0, .L_el1
    msr elr_el2, x0
    mov x0, #0x3c5
    msr spsr_el2, x0
    isb
    eret
.L_el1:
    mrs x0, sctlr_el1
    tbnz x0, #0, .L_hang           // Require the physical-entry MMU-off contract
    cbnz x20, .L_enable
    ldr x0, =__bss_phys_start
    ldr x1, =__bss_phys_end
.L_bss:
    cmp x0, x1
    b.hs .L_tables
    stp xzr, xzr, [x0], #16
    b .L_bss
.L_tables:
    ldr x0, =__boot_tables_phys
    mov x1, #0x8000
.L_clear:
    stp xzr, xzr, [x0], #16
    subs x1, x1, #16
    b.ne .L_clear
    ldr x0, =__boot_tables_phys
    add x1, x0, #0x1000
    orr x1, x1, #3
    str x1, [x0]                  // Low PGD -> temporary identity PUD
    ldr x2, =__image_phys_base
    lsr x3, x2, #30
    lsl x2, x3, #30
    ldr x4, =0x705
    orr x2, x2, x4
    add x4, x0, #0x1000
    str x2, [x4, x3, lsl #3]         // Identity PA 0x40000000 for physical transition
    add x1, x0, #0x3000
    orr x1, x1, #3
    str x1, [x0, #0x2000]         // High PGD[0] -> RAM direct view
    add x1, x0, #0x4000
    orr x1, x1, #3
    str x1, [x0, #0x2800]         // High PGD[256] -> Image
    add x1, x0, #0x5000
    orr x1, x1, #3
    str x1, [x0, #0x2900]         // High PGD[288] -> device view
    ldr x2, =0x0060000000000705
    add x1, x0, #0x3000
    mov x3, #32
    mov x4, #0x40000000
.L_direct_blocks:
    str x2, [x1], #8
    add x2, x2, x4
    subs x3, x3, #1
    b.ne .L_direct_blocks          // Bounded 32 GiB temporary RAM view; final map is sparse
    add x1, x0, #0x6000
    orr x1, x1, #3
    str x1, [x0, #0x4000]         // Image PUD -> 2 MiB leaves
    ldr x2, =0x0060000000000401
    add x1, x0, #0x5000
    mov x3, #4
    mov x4, #0x40000000
.L_device_blocks:
    str x2, [x1], #8
    add x2, x2, x4
    subs x3, x3, #1
    b.ne .L_device_blocks          // Device view covers the board's low 4 GiB MMIO
    add x1, x0, #0x6000
    ldr x2, =__image_phys_base
    ldr x3, =0x0040000000000705
    orr x2, x2, x3                // Temporary Image, UXN; final tables enforce W^X
    ldr x3, =__end_phys
    ldr x4, =__image_phys_base
.L_image_blocks:
    str x2, [x1], #8
    add x2, x2, #0x200000
    add x4, x4, #0x200000
    cmp x4, x3
    b.lo .L_image_blocks
.L_enable:
    ldr x0, =__boot_tables_phys
    ldr x1, =0x00000000ff44ff00     // Same MAIR indices as the full kernel
    msr mair_el1, x1
    mrs x1, id_aa64mmfr0_el1
    ubfx x2, x1, #28, #4
    cmp x2, #15
    b.eq .L_hang
    and x1, x1, #15
    mov x2, #5
    cmp x1, x2
    csel x1, x1, x2, lo
    lsl x1, x1, #32
    ldr x2, =0xb5103510            // 48-bit VA, both 4 KiB, inner-shareable WB walks
    orr x1, x1, x2
    dsb sy
    msr tcr_el1, x1
    msr ttbr0_el1, x0
    add x1, x0, #0x2000
    msr ttbr1_el1, x1
    isb
    tlbi vmalle1
    dsb sy
    isb
    mrs x1, sctlr_el1
    bic x1, x1, #(1 << 19)        // Temporary Image permits execution before final W^X
    orr x1, x1, #1
    orr x1, x1, #(1 << 2)
    orr x1, x1, #(1 << 12)
    ic iallu
    dsb sy
    isb
    msr sctlr_el1, x1
    isb
    ldr x1, =.L_high_entry
    br x1
.L_hang:
    wfe
    b .L_hang
.ltorg

.section .text, "ax"
.L_high_entry:
    ldr x1, =__cpu_stacks_start
    mov x2, #0x11
    lsl x2, x2, #12
    madd x1, x20, x2, x1
    add x1, x1, #0x10000
    mov sp, x1
    add x0, x0, #0x7000
    msr ttbr0_el1, x0             // Empty low root before calling any high C code
    isb
    tlbi vmalle1
    dsb sy
    isb
    ldr x1, =g_cpu_locals
    mov x2, #128
    madd x1, x20, x2, x1
    str w20, [x1]                 // Seed CpuLocal.cpu_id (offset 0) before high C entry
    msr tpidr_el1, x1
    mrs x1, cpacr_el1
    orr x1, x1, #(3 << 20)
    msr cpacr_el1, x1
    isb
    eor v0.16b, v0.16b, v0.16b
    .irp reg,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov v\reg\().16b, v0.16b
    .endr
    mov x29, xzr
    mov x30, xzr
    cbnz x20, .L_secondary_c
    bl stack_protector_init_boot
    mov x0, x19
    bl kmain
.L_secondary_c:
    mov x0, x20
    bl kmain_secondary
.L_high_hang:
    wfe
    b .L_high_hang
.ltorg

.global switch_to_user_mode

switch_to_user_mode:
    // x0 = Userspace Entry Point
    // x1 = Userspace Stack Pointer

    // 1. Set SPSR_EL1 to EL0t (Execution state EL0, entirely unprivileged)
    mov x2, #0
    msr spsr_el1, x2

    // 2. Set ELR_EL1 (Exception Link Register) to the entry point
    msr elr_el1, x0

    // 3. Set the User Mode Stack Pointer
    msr sp_el0, x1

    // 4. Scrub general-purpose registers so no kernel pointers leak to EL0
    mov x0, xzr
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    mov x4, xzr
    mov x5, xzr
    mov x6, xzr
    mov x7, xzr
    mov x8, xzr
    mov x9, xzr
    mov x10, xzr
    mov x11, xzr
    mov x12, xzr
    mov x13, xzr
    mov x14, xzr
    mov x15, xzr
    mov x16, xzr
    mov x17, xzr
    mov x18, xzr
    mov x19, xzr
    mov x20, xzr
    mov x21, xzr
    mov x22, xzr
    mov x23, xzr
    mov x24, xzr
    mov x25, xzr
    mov x26, xzr
    mov x27, xzr
    mov x28, xzr
    mov x29, xzr
    mov x30, xzr

    // 5. ERET acts as a "return from exception", forcing the CPU into EL0!
    eret
