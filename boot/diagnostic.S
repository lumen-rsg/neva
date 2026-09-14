.section .text.boot, "ax"
.global _start
_start:
    b       .L_entry
    .long   0
    .quad   0                       // text_offset from a 2 MiB aligned RAM base
    .quad   __image_size            // Includes BSS and both private stacks
    .quad   8                       // Little endian, page size unspecified, movable
    .quad   0, 0, 0
    .long   0x644d5241              // ARM64 Image magic for U-Boot booti
    .long   0

.L_entry:
    msr     daifset, #15            // No interrupts before controller ownership
    mov     x22, #0                 // Primary entry clears BSS
    msr     tpidr_el1, xzr          // Logical boot CPU 0
    mov     x19, x0                 // Preserve firmware DTB
    mrs     x20, CurrentEL          // Preserve entry exception level for the log
    adr     x21, _start             // Runtime load address, no absolute literals
    msr     spsel, #1               // Use the current exception level's stack
    adrp    x0, __diagnostic_stack_top
    add     x0, x0, :lo12:__diagnostic_stack_top
    mov     sp, x0
.L_setup_el:
    adr     x0, diagnostic_vectors
    cmp     x20, #8
    b.eq    .L_from_el2
    cmp     x20, #4
    b.ne    .L_park                 // The boot protocol permits only EL1 or EL2
    msr     vbar_el1, x0
    isb
    b       .L_el1

.L_from_el2:
    msr     vbar_el2, x0
    isb
    mov     x0, #(1 << 31)          // HCR.RW: EL1 executes AArch64, no stage 2
    msr     hcr_el2, x0
    mov     x0, #3                  // EL1 access to physical timer and counter
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr
    mov     x0, #0x33ff             // CPTR_EL2 RES1; no FP/SIMD trap
    msr     cptr_el2, x0
    mov     x0, #15                // Enable EL1 GICv3 system register access
    msr     ICC_SRE_EL2, x0
    isb
    msr     ICH_HCR_EL2, xzr        // No virtual interrupt interface
    mov     x0, #0x0800
    movk    x0, #0x30d0, lsl #16    // SCTLR_EL1 RES1, MMU and caches disabled
    msr     sctlr_el1, x0
    mov     x0, sp
    msr     sp_el1, x0
    adr     x0, diagnostic_vectors
    msr     vbar_el1, x0
    adr     x0, .L_el1
    msr     elr_el2, x0
    mov     x0, #0x3c5              // Mask DAIF; return to EL1h
    msr     spsr_el2, x0
    isb
    eret

.L_el1:
    isb
    cbnz    x22, .L_secondary_c
    adrp    x0, __bss_start
    add     x0, x0, :lo12:__bss_start
    adrp    x1, __bss_end
    add     x1, x1, :lo12:__bss_end
.L_clear_bss:
    cmp     x0, x1
    b.hs    .L_c_entry
    str     xzr, [x0], #8
    b       .L_clear_bss
.L_c_entry:
    mov     x0, x19
    lsr     x1, x20, #2
    mov     x2, x21
    bl      bringup_main
.L_park:
    wfe
    b       .L_park

// PSCI CPU_ON passes the validated logical CPU id in x0. Private stacks and
// the immutable table arena have been cleaned to PoC by the primary CPU.
.global diagnostic_secondary_entry
diagnostic_secondary_entry:
    msr     daifset, #15
    cbz     x0, .L_park
    cmp     x0, #8
    b.hs    .L_park
    mov     x19, x0
    mov     x22, #1
    mrs     x20, CurrentEL
    adr     x21, _start
    msr     spsel, #1
    adrp    x1, __diagnostic_secondary_stacks
    add     x1, x1, :lo12:__diagnostic_secondary_stacks
    sub     x2, x19, #1
    add     x1, x1, x2, lsl #15     // 32 KiB slot, private guards and exception stack
    add     x1, x1, #0x5000
    mov     sp, x1
    msr     tpidr_el1, x19
    b       .L_setup_el
.L_secondary_c:
    mov     x0, x19
    bl      bringup_secondary
    b       .L_park

// Fatal diagnostic vectors use a separate stack; there is no trap return.
.balign 2048
.global diagnostic_vectors
diagnostic_vectors:
.set vector_slot, 0
.rept 16
    .if vector_slot == 4
    b       .L_sync_entry
    .elseif vector_slot == 5
    b       .L_irq_entry
    .else
    mov     x0, #vector_slot
    b       .L_exception
    .endif
    .balign 128
    .set vector_slot, vector_slot + 1
.endr
.L_exception:
    msr     daifset, #15
    adrp    x4, __diagnostic_exception_stack_top
    add     x4, x4, :lo12:__diagnostic_exception_stack_top
    mrs     x5, tpidr_el1
    cbz     x5, .L_fatal_stack_ready
    cmp     x5, #8
    b.hs    .L_park
    adrp    x4, __diagnostic_secondary_stacks
    add     x4, x4, :lo12:__diagnostic_secondary_stacks
    add     x4, x4, x5, lsl #15     // Exception top is the end of each slot
.L_fatal_stack_ready:
    mov     sp, x4
    mrs     x4, CurrentEL
    cmp     x4, #8
    b.eq    .L_exception_el2
    mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, far_el1
    b       .L_exception_report
.L_exception_el2:
    mrs     x1, esr_el2
    mrs     x2, elr_el2
    mrs     x3, far_el2
.L_exception_report:
    bl      bringup_exception
    b       .L_park

// Same 272-byte general-register TrapFrame as the full kernel. No FP is used.
.macro diagnostic_save
    sub sp, sp, #272
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    mrs x0, sp_el0
    mrs x1, elr_el1
    mrs x2, spsr_el1
    stp x0, x1, [sp, #248]
    str x2, [sp, #264]
.endm

.macro diagnostic_restore
    ldp x0, x1, [sp, #248]
    ldr x2, [sp, #264]
    msr sp_el0, x0
    msr elr_el1, x1
    msr spsr_el1, x2
    ldr x30, [sp, #240]
    ldp x28, x29, [sp, #224]
    ldp x26, x27, [sp, #208]
    ldp x24, x25, [sp, #192]
    ldp x22, x23, [sp, #176]
    ldp x20, x21, [sp, #160]
    ldp x18, x19, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8, x9, [sp, #64]
    ldp x6, x7, [sp, #48]
    ldp x4, x5, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp, #0]
    add sp, sp, #272
.endm

.L_sync_entry:
    // EL2 boot failures still use fatal diagnostics, never the EL1 return path.
    stp x0, x1, [sp, #-16]!
    mrs x0, CurrentEL
    cmp x0, #8
    ldp x0, x1, [sp], #16
    b.eq .L_sync_el2
    diagnostic_save
    mov x0, sp
    bl bringup_sync
    diagnostic_restore
    eret
.L_sync_el2:
    mov x0, #4
    b .L_exception
.L_irq_entry:
    diagnostic_save
    bl boot_irq_dispatch
    diagnostic_restore
    eret

// Exact fault PCs and resumes are checked in C; no arbitrary exception fixups.
.global diagnostic_probe_load, diagnostic_load_fault, diagnostic_load_resume
diagnostic_probe_load:
diagnostic_load_fault:
    ldr x1, [x0]
    mov x0, #0
    ret
diagnostic_load_resume:
    mov x0, #-1
    ret

.global diagnostic_probe_store, diagnostic_store_fault, diagnostic_store_resume
diagnostic_probe_store:
    ldr x1, [x0]                    // Preserve contents if a protection test fails
diagnostic_store_fault:
    str x1, [x0]
    mov x0, #0
    ret
diagnostic_store_resume:
    mov x0, #-1
    ret

.global diagnostic_probe_exec, diagnostic_exec_resume
diagnostic_probe_exec:
    mov x9, x30                    // Saved across exception context restoration
    blr x0
    mov x30, x9
    mov x0, #0
    ret
diagnostic_exec_resume:
    mov x30, x9
    mov x0, #-1
    ret
