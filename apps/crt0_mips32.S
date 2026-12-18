//
// crt0_mips32.S — User-space C runtime entry point for Neva OS (MIPS32)
//

.set noreorder
.global _start
.extern main

.text
_start:
    /* $a0 = argc, $a1 = argv (set by kernel in TrapFrame). */
    addiu $sp, $sp, -16
    jal main
    nop

    /* main() returned in $v0 — invoke SYS_EXIT (4) with exit code. */
    addiu $sp, $sp, -32
    sw $v0, 0($sp)
    sw $zero, 4($sp)
    li $v0, 4
    move $a0, $sp
    move $a1, $zero
1:
    syscall
    b 1b
    nop
