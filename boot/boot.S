.section .text.boot
.global _start

_start:
    /* Save DTB pointer from QEMU (passed in x0) before we clobber it.
     * Note: QEMU's -kernel boot path on aarch64 virt may not pass the DTB
     * address in x0. The kernel falls back to hardcoded addresses if DTB
     * parsing fails. When booting via UEFI/pflash, x0 will contain the
     * DTB address and parsing will work automatically. */
    mov     x19, x0

    /* 1. Only run on primary CPU (Core 0) */
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFF
    cbz     x0, .L_primary_cpu

    /* Secondary CPU entry — compute cpu_id from MPIDR Aff0 */
    mov     x20, x0                  // x20 = cpu_id (MPIDR Aff0)

    /* Compute stack pointer: __cpu_stacks_start + (cpu_id * 64KB) + 64KB */
    ldr     x1, =__cpu_stacks_start
    mov     x2, #0x10000             // 64KB per CPU
    mul     x2, x20, x2             // cpu_id * 64KB
    add     x1, x1, x2
    add     x1, x1, #0x10000        // + 64KB (stack grows down, top = base + size)
    mov     sp, x1

    /* Load &g_cpu_locals[cpu_id] and set TPIDR_EL1 */
    ldr     x1, =g_cpu_locals
    mov     x2, #40                  // sizeof(CpuLocal), guarded by C static assert
    mul     x2, x20, x2
    add     x1, x1, x2
    msr     tpidr_el1, x1

    /* Spin-wait until the primary CPU signals readiness.
     * g_cpu_locals[cpu_id].online is set by the primary via smp_boot_secondaries. */
.L_secondary_wait:
    ldr     w0, [x1, #4]            // Load g_cpu_locals[cpu_id].online (offset 4)
    cbnz    w0, .L_secondary_go
    wfe
    b       .L_secondary_wait

.L_secondary_go:
    /* Jump to secondary CPU C entry point */
    mov     x0, x20                  // Pass cpu_id as argument
    bl      kmain_secondary

    /* Should not return, but hang if it does */
.L_secondary_hang:
    wfe
    b       .L_secondary_hang

.L_primary_cpu:
    mrs     x0, cpacr_el1
    orr     x0, x0, #(3 << 20)
    msr     cpacr_el1, x0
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
