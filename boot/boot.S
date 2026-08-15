.section .text.boot
.global _start

_start:
    /* The arm64 boot protocol enters only the boot CPU here and passes the DTB
     * address in x0. Secondary CPUs use secondary_entry through PSCI CPU_ON. */
    mov     x19, x0

    mrs     x0, cpacr_el1
    orr     x0, x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb
    /* 2. Set up stack pointer */
    ldr     x0, =_stack_top
    mov     sp, x0

    /* 3. Clear BSS */
    ldr     x0, =__bss_start
    ldr     x1, =__bss_end
.L_bss_loop:
    cmp     x0, x1
    b.ge    .L_bss_done
    str     xzr, [x0], #8
    b       .L_bss_loop

.L_bss_done:
    /* 4. Jump to Kernel, passing DTB address in x0 (or 0 if not available) */
    mov     x0, x19
    bl      kmain

    /* Safety hang */
.L_hang:
    wfe
    b       .L_hang

.global secondary_entry
.type secondary_entry, %function
secondary_entry:
    /* PSCI preserves the CPU_ON context ID in x0. It is Neva's bounded logical
     * CPU index, independent of MPIDR affinity numbering. */
    cmp     x0, #8
    b.hs    .L_secondary_hang
    mov     x20, x0

    ldr     x1, =__cpu_stacks_start
    mov     x2, #0x10000
    mul     x2, x20, x2
    add     x1, x1, x2
    add     x1, x1, #0x10000
    mov     sp, x1

    ldr     x1, =g_cpu_locals
    mov     x2, #72                  // sizeof(CpuLocal), guarded by static_assert
    mul     x2, x20, x2
    add     x1, x1, x2
    msr     tpidr_el1, x1

    mrs     x1, cpacr_el1
    orr     x1, x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb

    // Never inherit firmware FP/SIMD register contents into the first thread.
    eor     v0.16b, v0.16b, v0.16b
    .irp reg,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov     v\reg\().16b, v0.16b
    .endr

    mov     x0, x20
    bl      kmain_secondary

.L_secondary_hang:
    wfe
    b       .L_secondary_hang
.size secondary_entry, . - secondary_entry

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

    // 4. ERET acts as a "return from exception", forcing the CPU into EL0!
    eret
