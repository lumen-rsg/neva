.set noreorder
.text

.global load_vectors
.global restore_context_and_eret
.global scheduler_enter_idle_stack

.extern g_mips32_kernel_sp_top
.extern g_mips32_active_pgd
.extern g_mips32_tlb_scratch
.extern mips32_handle_exception
.extern mips32_complete_trap_return
.extern signal_prepare_user_return
.extern scheduler_complete_handoff
.extern scheduler_idle

/* Install 4-word jump stub at $a0 targeting $a1. */
install_vector_stub:
    lui $t0, 0x3c1a                 /* lui $k0, ... */
    srl $t1, $a1, 16
    andi $t1, $t1, 0xffff
    or $t0, $t0, $t1
    sw $t0, 0($a0)

    lui $t0, 0x375a                 /* ori $k0, $k0, ... */
    andi $t1, $a1, 0xffff
    or $t0, $t0, $t1
    sw $t0, 4($a0)

    lui $t0, 0x0340                 /* jr $k0 */
    ori $t0, $t0, 0x0008
    sw $t0, 8($a0)
    sw $zero, 12($a0)               /* nop */
    jr $ra
    nop

load_vectors:
    addiu $sp, $sp, -24
    sw $ra, 20($sp)

    la $a1, mips32_tlb_refill_entry
    li $a0, 0x80000000              /* Fast assembly TLB Refill */
    jal install_vector_stub
    nop
    la $a1, mips32_exception_entry
    li $a0, 0x80000180              /* General */
    jal install_vector_stub
    nop
    li $a0, 0x80000200              /* Special Interrupt */
    jal install_vector_stub
    nop

    /* Probe L1 D-cache and I-cache line sizes from CP0 Config1 ($16, sel 1)
     * and sync 0x80000000..0x80000400 using the actual hardware line sizes. */
    mfc0 $t2, $16, 1                /* Config1 */

    srl $t3, $t2, 10                /* DL = Config1[12:10] */
    andi $t3, $t3, 7
    beqz $t3, 2f                    /* DL == 0 -> no D-cache */
    nop
    li $t4, 2
    sllv $t4, $t4, $t3              /* dline = 2 << DL */
    li $t0, 0x80000000
    li $t1, 0x80000400
1:
    cache 0x15, 0($t0)              /* Hit_Writeback_Inv_D */
    addu $t0, $t0, $t4
    sltu $t5, $t0, $t1
    bnez $t5, 1b
    nop
2:
    sync

    srl $t3, $t2, 19                /* IL = Config1[21:19] */
    andi $t3, $t3, 7
    beqz $t3, 4f                    /* IL == 0 -> no I-cache */
    nop
    li $t4, 2
    sllv $t4, $t4, $t3              /* iline = 2 << IL */
    li $t0, 0x80000000
    li $t1, 0x80000400
3:
    cache 0x10, 0($t0)              /* Hit_Invalidate_I */
    addu $t0, $t0, $t4
    sltu $t5, $t0, $t1
    bnez $t5, 3b
    nop
4:
    sync
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    /* Clear Cause.IV (bit 23), Status.BEV (bit 22), and Status.CU1 (bit 29). */
    mfc0 $t0, $13
    li $t1, ~(1 << 23)
    and $t0, $t0, $t1
    mtc0 $t0, $13
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    mfc0 $t0, $12
    li $t1, ~((1 << 22) | (1 << 29))
    and $t0, $t0, $t1
    mtc0 $t0, $12

    /* Enable EL0 rdhwr $29 (CP0 UserLocal) via HWREna bit 29. */
    li $t0, (1 << 29)
    mtc0 $t0, $7, 0
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    lw $ra, 20($sp)
    addiu $sp, $sp, 24
    jr $ra
    nop

/* ============================================================================
 * Fast Assembly MIPS32r1 TLB Refill Vector (0x80000000)
 *
 * Handles resident KUSEG TLB misses in ~45 instructions without saving a 272B
 * TrapFrame or calling C, while preserving full software W^X and even/odd
 * sibling isolation. Any missing/COW/NX/permission/delay-slot/kernel miss
 * restores $t0-$t3 and falls back to mips32_exception_entry.
 * ============================================================================ */
mips32_tlb_refill_entry:
    .set noat
    /* Fast-path only EL0 misses (Status.KSU != 0). */
    mfc0 $k0, $12
    andi $k0, $k0, 0x18
    beqz $k0, mips32_exception_entry
    nop

    /* Require KUSEG BadVAddr (< 0x80000000). */
    mfc0 $k0, $8
    bltz $k0, mips32_exception_entry
    nop

    /* Require an active user PGD. */
    la $k1, g_mips32_active_pgd
    lw $k1, 0($k1)
    beqz $k1, mips32_exception_entry
    nop

    /* Save $t0..$t3 in KSEG0 scratch (EXL=1 masks IRQs; KSEG0 never faults). */
    la $k0, g_mips32_tlb_scratch
    sw $t0, 0($k0)
    sw $t1, 4($k0)
    sw $t2, 8($k0)
    sw $t3, 12($k0)

    /* Walk 2-level KUSEG page table: pgd[badvaddr >> 21] -> l2_pa. */
    mfc0 $t0, $8                    /* $t0 = badvaddr */
    srl $t1, $t0, 21
    sll $t1, $t1, 2
    addu $t1, $k1, $t1
    lw $t1, 0($t1)                  /* l2 physical address */
    beqz $t1, .L_tlb_slow
    lui $t2, 0x8000                 /* KSEG0 base */
    or $t1, $t1, $t2                /* $t1 = l2 KSEG0 pointer */

    /* Locate even/odd 64-bit PTE pair at l2[(badvaddr >> 12) & 0x1FE]. */
    srl $t2, $t0, 12
    andi $t2, $t2, 0x1fe
    sll $t2, $t2, 3
    addu $k1, $t1, $t2              /* $k1 = &l2[even_idx] */

    /* Defer branch-delay misses (Cause.BD=1) to C for EPC+4 exec check. */
    mfc0 $t1, $13
    bltz $t1, .L_tlb_slow
    srl $t1, $t1, 2
    andi $t1, $t1, 0x1f             /* $t1 = ExcCode */

    /* Load target 64-bit PTE (even or odd half). */
    andi $t2, $t0, 0x1000
    beqz $t2, .L_tlb_target_even
    nop
    lw $t2, 8($k1)                  /* odd_lo */
    b .L_tlb_check_target
    lw $t3, 12($k1)                 /* odd_hi */
.L_tlb_target_even:
    lw $t2, 0($k1)                  /* even_lo */
    lw $t3, 4($k1)                  /* even_hi */

.L_tlb_check_target:
    /* Target must be valid and user-accessible: (lo & 3) == 3. */
    andi $k0, $t2, 3
    addiu $k0, $k0, -3
    bnez $k0, .L_tlb_slow
    nop

    /* Check TLBS (3) vs TLBL (2). */
    addiu $k0, $t1, -3
    bnez $k0, .L_tlb_check_tlbl
    nop

    /* Store miss: writable (PTE_RO=0), non-exec (PTE_UXN=1), non-COW (hi bit 23=0). */
    andi $k0, $t2, 0x24
    addiu $k0, $k0, -0x20
    bnez $k0, .L_tlb_slow
    lui $k0, 0x0080                 /* PTE_COW in high32 */
    and $k0, $t3, $k0
    bnez $k0, .L_tlb_slow
    nop
    b .L_tlb_encode_pair
    move $t1, $zero                 /* $t1 = is_exec = 0 */

.L_tlb_check_tlbl:
    addiu $k0, $t1, -2
    bnez $k0, .L_tlb_slow
    mfc0 $k0, $14                   /* CP0 EPC */
    xor $k0, $k0, $t0
    srl $k0, $k0, 2
    bnez $k0, .L_tlb_encode_pair
    move $t1, $zero                 /* $t1 = is_exec = 0 */

    /* Instruction fetch miss: enforce pte_allows_exec ((lo & 0x27) == 0x07). */
    andi $k0, $t2, 0x27
    addiu $k0, $k0, -0x07
    bnez $k0, .L_tlb_slow
    li $t1, 1                       /* $t1 = is_exec = 1 */

.L_tlb_encode_pair:
    /* $t3 = target_uxn (0x20 or 0), $t0 = is_odd (0 or 0x1000). */
    andi $t3, $t2, 0x20
    andi $t0, $t0, 0x1000

    /* ---- EntryLo0 (even page: 0($k1), 4($k1)) ---- */
    beqz $t0, .L_tlb_do_even
    lw $t2, 0($k1)
    /* Even is sibling (target is odd): enforce W^X sibling isolation. */
    beqz $t1, .L_tlb_even_sib_data
    nop
    andi $k0, $t2, 0x27
    addiu $k0, $k0, -0x07
    bnez $k0, .L_tlb_even_zero
    nop
    b .L_tlb_do_even
    nop
.L_tlb_even_sib_data:
    andi $k0, $t2, 0x23             /* PTE_UXN | PTE_USER | PTE_VALID */
    ori $t2, $t3, 0x03
    bne $k0, $t2, .L_tlb_even_zero
    lw $t2, 0($k1)
.L_tlb_do_even:
    lw $k0, 4($k1)                  /* even_hi */
    srl $k0, $k0, 21                /* PTE_COW -> bit 2 */
    or $k0, $k0, $t2                /* bit 2 = RO | COW */
    andi $k0, $k0, 0x04
    xori $k0, $k0, 0x1e             /* CACHED_WB(0x18) | VALID(0x02) | RW?DIRTY(0x04) */
    andi $t2, $t2, 0x40             /* PTE_ATTR_DEVICE? */
    beqz $t2, 1f
    lw $t2, 0($k1)                  /* reload even_lo in delay slot */
    xori $k0, $k0, 0x08             /* CACHED_WB -> UNCACHED (0x10) */
1:
    srl $t2, $t2, 12
    sll $t2, $t2, 6
    or $t2, $t2, $k0
    b .L_tlb_write_lo0
    nop
.L_tlb_even_zero:
    move $t2, $zero
.L_tlb_write_lo0:
    mtc0 $t2, $2                    /* EntryLo0 */

    /* ---- EntryLo1 (odd page: 8($k1), 12($k1)) ---- */
    bnez $t0, .L_tlb_do_odd
    lw $t2, 8($k1)
    /* Odd is sibling (target is even): enforce W^X sibling isolation. */
    beqz $t1, .L_tlb_odd_sib_data
    nop
    andi $k0, $t2, 0x27
    addiu $k0, $k0, -0x07
    bnez $k0, .L_tlb_odd_zero
    nop
    b .L_tlb_do_odd
    nop
.L_tlb_odd_sib_data:
    andi $k0, $t2, 0x23
    ori $t2, $t3, 0x03
    bne $k0, $t2, .L_tlb_odd_zero
    lw $t2, 8($k1)
.L_tlb_do_odd:
    lw $k0, 12($k1)                 /* odd_hi */
    srl $k0, $k0, 21
    or $k0, $k0, $t2
    andi $k0, $k0, 0x04
    xori $k0, $k0, 0x1e
    andi $t2, $t2, 0x40
    beqz $t2, 2f
    lw $t2, 8($k1)                  /* reload odd_lo in delay slot */
    xori $k0, $k0, 0x08
2:
    srl $t2, $t2, 12
    sll $t2, $t2, 6
    or $t2, $t2, $k0
    b .L_tlb_write_lo1
    nop
.L_tlb_odd_zero:
    move $t2, $zero
.L_tlb_write_lo1:
    mtc0 $t2, $3                    /* EntryLo1 */
    mtc0 $zero, $5                  /* PageMask = 0 (4 KiB) */
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    tlbwr
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    la $k0, g_mips32_tlb_scratch
    lw $t0, 0($k0)
    lw $t1, 4($k0)
    lw $t2, 8($k0)
    lw $t3, 12($k0)
    eret
    nop

.L_tlb_slow:
    la $k0, g_mips32_tlb_scratch
    lw $t0, 0($k0)
    lw $t1, 4($k0)
    lw $t2, 8($k0)
    lw $t3, 12($k0)
    /* Fall through to full C exception entry */
    .set at

mips32_exception_entry:
    mfc0 $k0, $12
    andi $k0, $k0, 0x18             /* KSU != 0 -> EL0 */
    beqz $k0, 1f
    nop
    la $k1, g_mips32_kernel_sp_top
    lw $k1, 0($k1)
    b 2f
    nop
1:
    move $k1, $sp
2:
    addiu $k1, $k1, -272
    sw $zero, 0($k1)
    .set noat
    sw $1, 4($k1)
    .set at
    sw $2, 8($k1)
    sw $3, 12($k1)
    sw $4, 16($k1)
    sw $5, 20($k1)
    sw $6, 24($k1)
    sw $7, 28($k1)
    sw $8, 32($k1)
    sw $9, 36($k1)
    sw $10, 40($k1)
    sw $11, 44($k1)
    sw $12, 48($k1)
    sw $13, 52($k1)
    sw $14, 56($k1)
    sw $15, 60($k1)
    sw $16, 64($k1)
    sw $17, 68($k1)
    sw $18, 72($k1)
    sw $19, 76($k1)
    sw $20, 80($k1)
    sw $21, 84($k1)
    sw $22, 88($k1)
    sw $23, 92($k1)
    sw $24, 96($k1)
    sw $25, 100($k1)
    sw $28, 112($k1)
    sw $sp, 116($k1)
    sw $30, 120($k1)
    sw $31, 124($k1)

    move $sp, $k1

    mfhi $t0
    mflo $t1
    sw $t0, 128($sp)
    sw $t1, 132($sp)

    mfc0 $t0, $12
    mfc0 $t1, $14
    mfc0 $t2, $13
    mfc0 $t3, $8
    sw $t0, 136($sp)
    sw $t1, 140($sp)
    sw $t2, 144($sp)
    sw $t3, 148($sp)
    sw $zero, 152($sp)
    sw $zero, 156($sp)

    /* Clear EXL, ERL, KSU, IE so kernel mode is active with IRQs masked. */
    li $t1, ~0x1f
    and $t0, $t0, $t1
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    move $a0, $sp
    addiu $sp, $sp, -16
    jal mips32_handle_exception
    nop

    move $a0, $v0
    /* Fall through to restore_context_and_eret */

restore_context_and_eret:
    move $s0, $a0
    addiu $sp, $s0, -16
    jal signal_prepare_user_return
    move $a0, $s0

    move $s0, $v0
    addiu $sp, $s0, -16
    jal scheduler_complete_handoff
    nop

    jal mips32_complete_trap_return
    move $a0, $s0

    /* Disable IE and set EXL=1 before using $k0 for final eret restore. */
    mfc0 $t0, $12
    li $t1, ~1
    and $t0, $t0, $t1
    ori $t0, $t0, 0x2
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    move $k0, $s0

    lw $t0, 136($k0)
    lw $t1, 140($k0)
    li $t2, ~(1 << 29)              /* Keep Status.CU1 = 0 (no FPU save yet) */
    and $t0, $t0, $t2
    ori $t0, $t0, 0x2               /* Keep EXL=1 until eret clears it */
    mtc0 $t0, $12
    mtc0 $t1, $14
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    lw $t0, 128($k0)
    lw $t1, 132($k0)
    mthi $t0
    mtlo $t1

    .set noat
    lw $1, 4($k0)
    .set at
    lw $2, 8($k0)
    lw $3, 12($k0)
    lw $4, 16($k0)
    lw $5, 20($k0)
    lw $6, 24($k0)
    lw $7, 28($k0)
    lw $8, 32($k0)
    lw $9, 36($k0)
    lw $10, 40($k0)
    lw $11, 44($k0)
    lw $12, 48($k0)
    lw $13, 52($k0)
    lw $14, 56($k0)
    lw $15, 60($k0)
    lw $16, 64($k0)
    lw $17, 68($k0)
    lw $18, 72($k0)
    lw $19, 76($k0)
    lw $20, 80($k0)
    lw $21, 84($k0)
    lw $22, 88($k0)
    lw $23, 92($k0)
    lw $24, 96($k0)
    lw $25, 100($k0)
    lw $28, 112($k0)
    lw $30, 120($k0)
    lw $31, 124($k0)
    lw $sp, 116($k0)
    eret
    nop

scheduler_enter_idle_stack:
    move $sp, $a0
    mfc0 $t0, $12
    ori $t0, $t0, 1                 /* Enable IE */
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    j scheduler_idle
    nop
