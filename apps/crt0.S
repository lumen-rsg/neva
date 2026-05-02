//
// crt0.S — User-space C runtime entry point for Neva OS
//
// The kernel sets sp_el0 to the top of the user stack before entering EL0.
// This stub calls main() and exits via syscall.
//

.global _start
.extern main

.text
_start:
    // x0 = argc, x1 = argv (set by kernel in TrapFrame)
    bl      main
    // main() returned — exit cleanly
    mov     x8, #4          // SYS_EXIT
    svc     #0
