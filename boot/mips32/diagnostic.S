    .section .text.boot, "ax", @progbits
    .set noreorder
    .set noat

    .global _start
    .type _start, @function
_start:
    /* Disable global interrupts (CP0 Status.IE = 0). */
    mfc0 $t0, $12
    addiu $t1, $zero, -2
    and $t0, $t0, $t1
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    /* Ensure cached KSEG0 execution. */
    la $t0, .L_kseg0_entry
    jr $t0
    nop
.L_kseg0_entry:

    la $sp, __diagnostic_stack_top
    la $t0, __bss_start
    la $t1, __bss_end
1:
    beq $t0, $t1, 2f
    nop
    sb $zero, 0($t0)
    b 1b
    addiu $t0, $t0, 1
2:
    addiu $sp, $sp, -16
    jal mips32_diagnostic_main
    nop
3:
    wait
    b 3b
    nop

    .section .text, "ax", @progbits

/* Vector trampoline stubs (16 bytes max) copied to 0x80000000, 0x80000180, 0x80000200. */
    .align 4
mips32_stub_tlb_refill:
    la $k0, mips32_vec_tlb_refill
    jr $k0
    nop
    nop

    .align 4
mips32_stub_general:
    la $k0, mips32_vec_general
    jr $k0
    nop
    nop

    .global mips32_install_vectors
    .type mips32_install_vectors, @function
mips32_install_vectors:
    la $t0, mips32_stub_tlb_refill
    li $t1, 0x80000000
    lw $t2, 0($t0)
    lw $t3, 4($t0)
    lw $t4, 8($t0)
    lw $t5, 12($t0)
    sw $t2, 0($t1)
    sw $t3, 4($t1)
    sw $t4, 8($t1)
    sw $t5, 12($t1)

    la $t0, mips32_stub_general
    li $t1, 0x80000180
    lw $t2, 0($t0)
    lw $t3, 4($t0)
    lw $t4, 8($t0)
    lw $t5, 12($t0)
    sw $t2, 0($t1)
    sw $t3, 4($t1)
    sw $t4, 8($t1)
    sw $t5, 12($t1)

    li $t1, 0x80000200
    sw $t2, 0($t1)
    sw $t3, 4($t1)
    sw $t4, 8($t1)
    sw $t5, 12($t1)

    /* Flush D-cache & invalidate I-cache over 0x80000000..0x80000300 (64B lines). */
    li $t0, 0x80000000
    li $t1, 0x80000300
4:
    cache 0x15, 0($t0)
    addiu $t0, $t0, 64
    bne $t0, $t1, 4b
    nop
    sync

    li $t0, 0x80000000
5:
    cache 0x10, 0($t0)
    addiu $t0, $t0, 64
    bne $t0, $t1, 5b
    nop
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    /* Clear CP0 Cause.IV (bit 23) and CP0 Status.BEV (bit 22). */
    mfc0 $t0, $13
    li $t1, ~(1 << 23)
    and $t0, $t0, $t1
    mtc0 $t0, $13
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    mfc0 $t0, $12
    li $t1, ~(1 << 22)
    and $t0, $t0, $t1
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    jr $ra
    nop

.macro SAVE_TRAPFRAME
    mfc0 $k1, $12
    andi $k1, $k1, 0x18
    beqz $k1, 10f
    nop
    la $k0, __diagnostic_exception_stack_top
    addiu $k0, $k0, -160
    b 11f
    nop
10:
    addiu $k0, $sp, -160
11:
    sw $zero, 0($k0)
    sw $1, 4($k0)
    sw $2, 8($k0)
    sw $3, 12($k0)
    sw $4, 16($k0)
    sw $5, 20($k0)
    sw $6, 24($k0)
    sw $7, 28($k0)
    sw $8, 32($k0)
    sw $9, 36($k0)
    sw $10, 40($k0)
    sw $11, 44($k0)
    sw $12, 48($k0)
    sw $13, 52($k0)
    sw $14, 56($k0)
    sw $15, 60($k0)
    sw $16, 64($k0)
    sw $17, 68($k0)
    sw $18, 72($k0)
    sw $19, 76($k0)
    sw $20, 80($k0)
    sw $21, 84($k0)
    sw $22, 88($k0)
    sw $23, 92($k0)
    sw $24, 96($k0)
    sw $25, 100($k0)
    sw $28, 112($k0)
    sw $sp, 116($k0)
    sw $fp, 120($k0)
    sw $ra, 124($k0)

    mfhi $t0
    mflo $t1
    sw $t0, 128($k0)
    sw $t1, 132($k0)

    mfc0 $t0, $12
    mfc0 $t1, $14
    mfc0 $t2, $13
    mfc0 $t3, $8
    sw $t0, 136($k0)
    sw $t1, 140($k0)
    sw $t2, 144($k0)
    sw $t3, 148($k0)

    move $sp, $k0
.endm

.macro RESTORE_TRAPFRAME_AND_ERET
    lw $t0, 128($sp)
    lw $t1, 132($sp)
    mthi $t0
    mtlo $t1

    lw $t0, 136($sp)
    lw $t1, 140($sp)
    ori $t0, $t0, 0x02      /* Ensure EXL=1 so eret atomically clears EXL */
    mtc0 $t0, $12
    mtc0 $t1, $14
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    lw $1, 4($sp)
    lw $2, 8($sp)
    lw $3, 12($sp)
    lw $4, 16($sp)
    lw $5, 20($sp)
    lw $6, 24($sp)
    lw $7, 28($sp)
    lw $8, 32($sp)
    lw $9, 36($sp)
    lw $10, 40($sp)
    lw $11, 44($sp)
    lw $12, 48($sp)
    lw $13, 52($sp)
    lw $14, 56($sp)
    lw $15, 60($sp)
    lw $16, 64($sp)
    lw $17, 68($sp)
    lw $18, 72($sp)
    lw $19, 76($sp)
    lw $20, 80($sp)
    lw $21, 84($sp)
    lw $22, 88($sp)
    lw $23, 92($sp)
    lw $24, 96($sp)
    lw $25, 100($sp)
    lw $28, 112($sp)
    lw $fp, 120($sp)
    lw $ra, 124($sp)
    lw $sp, 116($sp)
    eret
    nop
.endm

mips32_vec_tlb_refill:
    SAVE_TRAPFRAME
    move $a0, $sp
    li $a1, 1
    addiu $sp, $sp, -16
    jal mips32_trap_dispatch
    nop
    addiu $sp, $sp, 16
    RESTORE_TRAPFRAME_AND_ERET

mips32_vec_general:
    SAVE_TRAPFRAME
    move $a0, $sp
    move $a1, $zero
    addiu $sp, $sp, -16
    jal mips32_trap_dispatch
    nop
    addiu $sp, $sp, 16
    RESTORE_TRAPFRAME_AND_ERET

/* int mips32_safe_mmio_read32(uint32_t kseg1_addr, uint32_t* out_val) */
    .global mips32_safe_mmio_read32
    .type mips32_safe_mmio_read32, @function
mips32_safe_mmio_read32:
    la $t2, g_mips32_mmio_faulted
    sw $zero, 0($t2)
    la $t2, g_mips32_mmio_resume_pc
    la $t3, .L_mmio_fault_resume
    sw $t3, 0($t2)
    la $t2, g_mips32_mmio_guard_active
    li $t3, 1
    sw $t3, 0($t2)
    sync

    lw $t0, 0($a0)
    addu $t1, $t0, $zero
    sync
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    sw $zero, 0($t2)
    sw $t0, 0($a1)
    jr $ra
    move $v0, $zero

.L_mmio_fault_resume:
    la $t2, g_mips32_mmio_guard_active
    sw $zero, 0($t2)
    jr $ra
    li $v0, -1

/* int mips32_probe_load_u32(uintptr_t addr) -> 0 if loaded, -1 if expected fault */
    .global mips32_probe_load_u32
    .type mips32_probe_load_u32, @function
mips32_probe_load_u32:
    la $t0, g_expected_fault_resume_pc
    la $t1, .L_probe_fault_resume
    sw $t1, 0($t0)
    la $t0, g_expected_fault_active
    li $t1, 1
    sw $t1, 0($t0)
    sync
    lw $t2, 0($a0)
    sync
    sw $zero, 0($t0)
    jr $ra
    move $v0, $zero

/* int mips32_probe_store_u32(uintptr_t addr, uint32_t val) -> 0 if stored, -1 if expected fault */
    .global mips32_probe_store_u32
    .type mips32_probe_store_u32, @function
mips32_probe_store_u32:
    la $t0, g_expected_fault_resume_pc
    la $t1, .L_probe_fault_resume
    sw $t1, 0($t0)
    la $t0, g_expected_fault_active
    li $t1, 1
    sw $t1, 0($t0)
    sync
    sw $a1, 0($a0)
    sync
    sw $zero, 0($t0)
    jr $ra
    move $v0, $zero

.L_probe_fault_resume:
    la $t0, g_expected_fault_active
    sw $zero, 0($t0)
    jr $ra
    li $v0, -1

/* uint32_t mips32_enter_user(uintptr_t entry, uintptr_t user_sp) */
    .global mips32_enter_user
    .type mips32_enter_user, @function
mips32_enter_user:
    la $t0, g_mips32_user_return_ctx
    sw $s0, 0($t0)
    sw $s1, 4($t0)
    sw $s2, 8($t0)
    sw $s3, 12($t0)
    sw $s4, 16($t0)
    sw $s5, 20($t0)
    sw $s6, 24($t0)
    sw $s7, 28($t0)
    sw $fp, 32($t0)
    sw $ra, 36($t0)
    sw $sp, 40($t0)

    mtc0 $a0, $14           /* CP0 EPC = user entry */
    mfc0 $t1, $12
    li $t2, ~0x1f
    and $t1, $t1, $t2
    ori $t1, $t1, 0x12      /* KSU=2 (User), EXL=1, IE=0 */
    mtc0 $t1, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    move $sp, $a1
    move $v0, $zero
    move $v1, $zero
    move $a0, $zero
    move $a1, $zero
    move $a2, $zero
    move $a3, $zero
    eret
    nop

    .global mips32_resume_kernel_from_user
    .type mips32_resume_kernel_from_user, @function
mips32_resume_kernel_from_user:
    la $t0, g_mips32_user_return_ctx
    lw $s0, 0($t0)
    lw $s1, 4($t0)
    lw $s2, 8($t0)
    lw $s3, 12($t0)
    lw $s4, 16($t0)
    lw $s5, 20($t0)
    lw $s6, 24($t0)
    lw $s7, 28($t0)
    lw $fp, 32($t0)
    lw $ra, 36($t0)
    lw $sp, 40($t0)
    jr $ra
    move $v0, $a0
