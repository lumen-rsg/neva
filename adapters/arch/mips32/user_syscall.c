#include "arch_user_syscall.h"
#include <stddef.h>

static inline uint64_t mips32_syscall_ret1(uint64_t nr, const uint64_t* args) {
    register uint32_t v0 __asm__("$2") = (uint32_t)nr;
    register uint32_t v1 __asm__("$3");
    register uint32_t a0 __asm__("$4") = (uint32_t)(uintptr_t)args;
    register uint32_t a1 __asm__("$5") = 1U;
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(v1)
                     : "r"(a0), "r"(a1)
                     : "$6", "$7", "memory");
    return (uint64_t)v0 | ((uint64_t)v1 << 32);
}

static inline NevaArchSyscallRet2 mips32_syscall_ret2(uint64_t nr,
                                                     const uint64_t* args) {
    register uint32_t v0 __asm__("$2") = (uint32_t)nr;
    register uint32_t v1 __asm__("$3");
    register uint32_t a0 __asm__("$4") = (uint32_t)(uintptr_t)args;
    register uint32_t a1 __asm__("$5") = 2U;
    register uint32_t a2 __asm__("$6");
    register uint32_t a3 __asm__("$7");
    __asm__ volatile("syscall"
                     : "+r"(v0), "=r"(v1), "=r"(a2), "=r"(a3)
                     : "r"(a0), "r"(a1)
                     : "memory");
    return (NevaArchSyscallRet2){
        .r0 = (uint64_t)v0 | ((uint64_t)v1 << 32),
        .r1 = (uint64_t)a2 | ((uint64_t)a3 << 32),
    };
}

static inline void mips32_syscall_retn(uint64_t nr, uint64_t* args,
                                       uint32_t ret_cnt) {
    register uint32_t v0 __asm__("$2") = (uint32_t)nr;
    register uint32_t a0 __asm__("$4") = (uint32_t)(uintptr_t)args;
    register uint32_t a1 __asm__("$5") = ret_cnt;
    __asm__ volatile("syscall"
                     : "+r"(v0)
                     : "r"(a0), "r"(a1)
                     : "$3", "$6", "$7", "memory");
}

uint64_t neva_arch_syscall0(uint64_t nr) {
    return mips32_syscall_ret1(nr, (const uint64_t*)0);
}

uint64_t neva_arch_syscall1(uint64_t nr, uint64_t a0) {
    uint64_t args[8] = { a0, 0, 0, 0, 0, 0, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall2(uint64_t nr, uint64_t a0, uint64_t a1) {
    uint64_t args[8] = { a0, a1, 0, 0, 0, 0, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2) {
    uint64_t args[8] = { a0, a1, a2, 0, 0, 0, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3) {
    uint64_t args[8] = { a0, a1, a2, a3, 0, 0, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4) {
    uint64_t args[8] = { a0, a1, a2, a3, a4, 0, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t args[8] = { a0, a1, a2, a3, a4, a5, 0, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall7(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6) {
    uint64_t args[8] = { a0, a1, a2, a3, a4, a5, a6, 0 };
    return mips32_syscall_ret1(nr, args);
}

uint64_t neva_arch_syscall8(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                            uint64_t a7) {
    uint64_t args[8] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    return mips32_syscall_ret1(nr, args);
}

void __attribute__((noreturn)) neva_arch_syscall1_noreturn(uint64_t nr,
                                                           uint64_t a0) {
    uint64_t args[8] = { a0, 0, 0, 0, 0, 0, 0, 0 };
    for (;;) {
        register uint32_t v0 __asm__("$2") = (uint32_t)nr;
        register uint32_t r_a0 __asm__("$4") = (uint32_t)(uintptr_t)args;
        register uint32_t r_a1 __asm__("$5") = 0U;
        __asm__ volatile("syscall" : "+r"(v0) : "r"(r_a0), "r"(r_a1) : "memory");
    }
}

NevaArchSyscallRet2 neva_arch_syscall_ret2_4(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3) {
    uint64_t args[8] = { a0, a1, a2, a3, 0, 0, 0, 0 };
    return mips32_syscall_ret2(nr, args);
}

NevaArchSyscallRet2 neva_arch_syscall_ret2_8(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6,
                                             uint64_t a7) {
    uint64_t args[8] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    return mips32_syscall_ret2(nr, args);
}

void neva_arch_syscall_ret3(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, NevaArchSyscallRet3* out) {
    uint64_t buf[13] = { a0, a1, a2 };
    mips32_syscall_retn(nr, buf, 3U);
    if (out) {
        out->r0 = buf[0];
        out->r1 = buf[1];
        out->r2 = buf[2];
    }
}

void neva_arch_syscall_ret5(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4,
                            NevaArchSyscallRet5* out) {
    uint64_t buf[13] = { a0, a1, a2, a3, a4 };
    mips32_syscall_retn(nr, buf, 5U);
    if (out) {
        out->r0 = buf[0];
        out->r1 = buf[1];
        out->r2 = buf[2];
        out->r3 = buf[3];
        out->r4 = buf[4];
    }
}

void neva_arch_syscall_ret6(uint64_t nr, NevaArchSyscallRet6* out) {
    uint64_t buf[13] = { 0 };
    mips32_syscall_retn(nr, buf, 6U);
    if (out) {
        out->r0 = buf[0];
        out->r1 = buf[1];
        out->r2 = buf[2];
        out->r3 = buf[3];
        out->r4 = buf[4];
        out->r5 = buf[5];
    }
}

void neva_arch_syscall_ret12(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet12* out) {
    uint64_t buf[13] = { a0, a1 };
    mips32_syscall_retn(nr, buf, 12U);
    if (out) {
        for (size_t i = 0; i < 12; i++) out->r[i] = buf[i];
    }
}

void neva_arch_syscall_ret13(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet13* out) {
    uint64_t buf[13] = { a0, a1 };
    mips32_syscall_retn(nr, buf, 13U);
    if (out) {
        for (size_t i = 0; i < 13; i++) out->r[i] = buf[i];
    }
}
