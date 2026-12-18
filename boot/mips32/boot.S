.set noreorder
.section .text.boot, "ax"

.global _start
.global secondary_entry
.extern kmain
.extern __bss_start
.extern __bss_end
.extern __stack_top

_start:
    /* Keep IE=0, BEV=1 until vectors are installed. */
    li $t0, 0x00400000
    mtc0 $t0, $12
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1
    sll $zero, $zero, 1

    la $t0, __bss_start
    la $t1, __bss_end
1:
    beq $t0, $t1, 2f
    nop
    sw $zero, 0($t0)
    addiu $t0, $t0, 4
    b 1b
    nop
2:
    la $sp, __stack_top
    move $fp, $zero
    addiu $sp, $sp, -16
    jal kmain
    move $a0, $zero

3:
    sll $zero, $zero, 1
    b 3b
    nop

secondary_entry:
4:
    sll $zero, $zero, 1
    b 4b
    nop
