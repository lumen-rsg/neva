.section .text, "ax"
.global high_boot_enter
high_boot_enter:
    // x0=physical Image base, x1=empty TTBR0 root PA, x2=logical CPU.
    mov     x3, #0xffff800000000000
    sub     x3, x3, x0             // Relocation delta applies only to Image pointers
    adr     x4, .L_high
    add     x4, x4, x3
    mov     x5, sp
    add     x5, x5, x3
    adr     x6, diagnostic_vectors
    add     x6, x6, x3
    br      x4
.L_high:
    mov     sp, x5
    msr     vbar_el1, x6
    isb
    msr     ttbr0_el1, x1          // Retire the temporary identity view on this CPU
    isb
    tlbi    vmalle1
    dsb     sy
    isb
    mov     x29, xzr               // Never unwind into a physical C frame
    mov     x30, xzr
    mov     x0, x2
    b       high_main
