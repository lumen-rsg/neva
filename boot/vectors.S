.global vector_table
.global load_vectors

// Helper macro to define an exception entry point
.macro ventry label
    .align 7
    b \label
.endm

// The vector table must be aligned to 2048 bytes (0x800)
.align 11
vector_table:
    // 1. Current EL with SP0 (Kernel thread using EL0 stack - unused mostly)
    ventry unhandled_trap  // Synchronous
    ventry unhandled_trap  // IRQ
    ventry unhandled_trap  // FIQ
    ventry unhandled_trap  // SError

    // 2. Current EL with SPx (Kernel thread using Kernel stack)
    ventry el1_sync_trap_handler // Synchronous (kernel data abort / SVC)
    ventry el1_irq_handler       // IRQ (during kernel execution or unmasked syscall)
    ventry unhandled_trap        // FIQ
    ventry unhandled_trap        // SError

    // 3. Lower EL using AArch64 (Userspace 64-bit to Kernel)
    ventry sync_trap_handler     // Synchronous (EL0 SVC / EL0 faults)
    ventry irq_handler           // IRQ (Timer/device preemption of EL0)
    ventry unhandled_trap        // FIQ
    ventry unhandled_trap        // SError

    // 4. Lower EL using AArch32 (Unused in Neva)
    ventry unhandled_trap
    ventry unhandled_trap
    ventry unhandled_trap
    ventry unhandled_trap

// Function to tell the CPU where our table is
load_vectors:
    adr x0, vector_table
    msr vbar_el1, x0
    ret

.global sync_trap_handler
.extern handle_sync_trap
.extern handle_el0_sync_trap
.extern handle_unhandled_trap
.extern signal_prepare_user_return
.extern scheduler_complete_handoff

.macro save_context
    sub sp, sp, #272
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13,[sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21,[sp, #160]
    stp x22, x23,[sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30,[sp, #240]

    // Save EL0 state
    mrs x21, sp_el0
    mrs x22, elr_el1
    mrs x23, spsr_el1
    stp x21, x22, [sp, #248]
    str x23,[sp, #264]
.endm

.macro restore_context
    ldr x23, [sp, #264]
    ldp x21, x22,[sp, #248]
    msr spsr_el1, x23
    msr elr_el1, x22
    msr sp_el0, x21

    ldr x30, [sp, #240]
    ldp x28, x29,[sp, #224]
    ldp x26, x27,[sp, #208]
    ldp x24, x25, [sp, #192]
    ldp x22, x23, [sp, #176]
    ldp x20, x21, [sp, #160]
    ldp x18, x19, [sp, #144]
    ldp x16, x17,[sp, #128]
    ldp x14, x15,[sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8, x9,  [sp, #64]
    ldp x6, x7,[sp, #48]
    ldp x4, x5,  [sp, #32]
    ldp x2, x3,  [sp, #16]
    ldp x0, x1,  [sp, #0]
    add sp, sp, #272
.endm

.macro prepare_user_return
    mov x0, sp
    bl signal_prepare_user_return
    mov sp, x0
    // Fast inline handoff check: CpuLocal.retired_thread is at offset 16
    // (compile-time verified by static_assert in core/cpulocal.c).
    mrs x1, tpidr_el1
    cbz x1, 1f
    ldr x2, [x1, #16]
    cbz x2, 1f
    bl scheduler_complete_handoff
1:
.endm

unhandled_trap:
    save_context
    mov x0, sp
    bl handle_unhandled_trap
1:  wfe
    b 1b

// EL1 synchronous trap (kernel data-abort fixup recovery or kernel SVC).
el1_sync_trap_handler:
    save_context
    mov x19, sp
    mov x0, sp
    bl handle_sync_trap
    cmp x0, x19
    b.eq .L_fast_el1_return
    mov sp, x0
    prepare_user_return
    restore_context
    eret

// EL0 synchronous trap (syscalls and user faults).
// handle_el0_sync_trap always returns with IRQs masked.
sync_trap_handler:
    save_context
    mov x0, sp
    bl handle_el0_sync_trap
    mov sp, x0
    prepare_user_return
    restore_context
    eret

// Entry point for starting the scheduler
.global restore_context_and_eret
restore_context_and_eret:
    mov sp, x0
    prepare_user_return
    restore_context
    eret

// Abandon a stopped thread's exception stack and resume on the CPU's durable
// boot/idle stack. x0 is the saved idle stack pointer.
.global scheduler_enter_idle_stack
scheduler_enter_idle_stack:
    mov sp, x0
    // The scheduler keeps IRQs masked until this durable stack is installed.
    msr daifclr, #2
    b scheduler_idle

// ============================================================================
// IRQ Handlers — Timer/device interrupts and preemptive context switching
// ============================================================================
.global irq_handler
.extern handle_irq

// EL1 IRQ (idle loop or Wave-3 IRQ-unmasked syscall): when no context switch
// occurred (x0 == saved sp), skip user signal/handoff checks completely.
el1_irq_handler:
    save_context
    mov x19, sp
    mov x0, sp
    bl handle_irq
    cmp x0, x19
    b.eq .L_fast_el1_return
    mov sp, x0
    prepare_user_return
.L_fast_el1_return:
    restore_context
    eret

// EL0 IRQ: always runs prepare_user_return before returning to EL0.
irq_handler:
    save_context
    mov x0, sp
    bl handle_irq
    mov sp, x0
    prepare_user_return
    restore_context
    eret

// ============================================================================
// EL0 Thread Exit Trampoline
// When a user-space thread's entry function returns (ret), lr points here.
// This triggers the EXIT syscall to cleanly terminate the thread.
// ============================================================================
.global el0_exit
el0_exit:
    mov x8, #4          // Syscall 4: EXIT
    svc #0
    // scheduler_kill_current() never returns, but just in case:
    b el0_exit
