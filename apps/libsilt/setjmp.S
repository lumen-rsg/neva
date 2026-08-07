//
// libsilt — AArch64 setjmp/longjmp
//
// jmp_buf layout (13 x uint64_t):
//   [0-1]  x19, x20
//   [2-3]  x21, x22
//   [4-5]  x23, x24
//   [6-7]  x25, x26
//   [8-9]  x27, x28
//   [10]   x29 (FP)
//   [11]   x30 (LR)
//   [12]   SP
//

    .text
    .globl setjmp
    .type  setjmp, @function
setjmp:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    str x29, [x0, #80]          // FP
    str x30, [x0, #88]          // LR
    mov x2, sp
    str x2, [x0, #96]           // SP
    mov x0, #0                  // Return 0 on direct call
    ret

    .globl longjmp
    .type  longjmp, @function
longjmp:
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldr x29, [x0, #80]
    ldr x30, [x0, #88]
    ldr x2, [x0, #96]
    mov sp, x2
    // longjmp must not return 0
    cmp x1, #0
    cinc x0, x1, eq             // If val == 0, return 1
    ret                          // Returns to the setjmp call site
