#include "arch_user_syscall.h"

uint64_t neva_arch_syscall0(uint64_t nr) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall1(uint64_t nr, uint64_t a0) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall2(uint64_t nr, uint64_t a0, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

uint64_t neva_arch_syscall7(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x8)
        : "memory");
    return x0;
}

uint64_t neva_arch_syscall8(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                            uint64_t a7) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x7 __asm__("x7") = a7;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7),
          "r"(x8)
        : "memory");
    return x0;
}

void __attribute__((noreturn)) neva_arch_syscall1_noreturn(uint64_t nr,
                                                           uint64_t a0) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}

NevaArchSyscallRet2 neva_arch_syscall_ret2_4(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaArchSyscallRet2){ .r0 = x0, .r1 = x1 };
}

NevaArchSyscallRet2 neva_arch_syscall_ret2_8(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6,
                                             uint64_t a7) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x7 __asm__("x7") = a7;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7), "r"(x8)
        : "memory");
    return (NevaArchSyscallRet2){ .r0 = x0, .r1 = x1 };
}

void neva_arch_syscall_ret3(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, NevaArchSyscallRet3* out) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1), "+r"(x2)
        : "r"(x8) : "memory");
    if (out) {
        out->r0 = x0;
        out->r1 = x1;
        out->r2 = x2;
    }
}

void neva_arch_syscall_ret5(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4,
                            NevaArchSyscallRet5* out) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
        : "r"(x8) : "memory");
    if (out) {
        out->r0 = x0;
        out->r1 = x1;
        out->r2 = x2;
        out->r3 = x3;
        out->r4 = x4;
    }
}

void neva_arch_syscall_ret6(uint64_t nr, NevaArchSyscallRet6* out) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    register uint64_t x3 __asm__("x3");
    register uint64_t x4 __asm__("x4");
    register uint64_t x5 __asm__("x5");
    register uint64_t x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x4), "=r"(x5)
        : "r"(x8) : "memory");
    if (out) {
        out->r0 = x0;
        out->r1 = x1;
        out->r2 = x2;
        out->r3 = x3;
        out->r4 = x4;
        out->r5 = x5;
    }
}

void neva_arch_syscall_ret12(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet12* out) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    register uint64_t x8 __asm__("x8") = nr;
    register uint64_t x9 __asm__("x9") = 0;
    register uint64_t x10 __asm__("x10") = 0;
    register uint64_t x11 __asm__("x11") = 0;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
          "+r"(x5), "+r"(x6), "+r"(x7), "+r"(x8), "+r"(x9),
          "+r"(x10), "+r"(x11)
        : : "memory");
    if (out) {
        out->r[0] = x0;
        out->r[1] = x1;
        out->r[2] = x2;
        out->r[3] = x3;
        out->r[4] = x4;
        out->r[5] = x5;
        out->r[6] = x6;
        out->r[7] = x7;
        out->r[8] = x8;
        out->r[9] = x9;
        out->r[10] = x10;
        out->r[11] = x11;
    }
}

void neva_arch_syscall_ret13(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet13* out) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    register uint64_t x8 __asm__("x8") = nr;
    register uint64_t x9 __asm__("x9") = 0;
    register uint64_t x10 __asm__("x10") = 0;
    register uint64_t x11 __asm__("x11") = 0;
    register uint64_t x12 __asm__("x12") = 0;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
          "+r"(x5), "+r"(x6), "+r"(x7), "+r"(x8), "+r"(x9),
          "+r"(x10), "+r"(x11), "+r"(x12)
        : : "memory");
    if (out) {
        out->r[0] = x0;
        out->r[1] = x1;
        out->r[2] = x2;
        out->r[3] = x3;
        out->r[4] = x4;
        out->r[5] = x5;
        out->r[6] = x6;
        out->r[7] = x7;
        out->r[8] = x8;
        out->r[9] = x9;
        out->r[10] = x10;
        out->r[11] = x11;
        out->r[12] = x12;
    }
}
