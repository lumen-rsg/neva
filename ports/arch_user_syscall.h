#pragma once

#include <stdint.h>

// Pure architecture-neutral contract for userspace syscall invocation.
// Each architecture backend under adapters/arch/<arch>/ implements these
// entry points without exposing registers or trap instructions to callers.

typedef struct {
    uint64_t r0;
    uint64_t r1;
} NevaArchSyscallRet2;

typedef struct {
    uint64_t r0;
    uint64_t r1;
    uint64_t r2;
} NevaArchSyscallRet3;

typedef struct {
    uint64_t r0;
    uint64_t r1;
    uint64_t r2;
    uint64_t r3;
    uint64_t r4;
} NevaArchSyscallRet5;

typedef struct {
    uint64_t r0;
    uint64_t r1;
    uint64_t r2;
    uint64_t r3;
    uint64_t r4;
    uint64_t r5;
} NevaArchSyscallRet6;

typedef struct {
    uint64_t r[12];
} NevaArchSyscallRet12;

typedef struct {
    uint64_t r[13];
} NevaArchSyscallRet13;

uint64_t neva_arch_syscall0(uint64_t nr);
uint64_t neva_arch_syscall1(uint64_t nr, uint64_t a0);
uint64_t neva_arch_syscall2(uint64_t nr, uint64_t a0, uint64_t a1);
uint64_t neva_arch_syscall3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2);
uint64_t neva_arch_syscall4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3);
uint64_t neva_arch_syscall5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4);
uint64_t neva_arch_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t neva_arch_syscall7(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
uint64_t neva_arch_syscall8(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                            uint64_t a7);

void __attribute__((noreturn)) neva_arch_syscall1_noreturn(uint64_t nr,
                                                           uint64_t a0);

NevaArchSyscallRet2 neva_arch_syscall_ret2_4(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3);
NevaArchSyscallRet2 neva_arch_syscall_ret2_8(uint64_t nr, uint64_t a0,
                                             uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6,
                                             uint64_t a7);

void neva_arch_syscall_ret3(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, NevaArchSyscallRet3* out);
void neva_arch_syscall_ret5(uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4,
                            NevaArchSyscallRet5* out);
void neva_arch_syscall_ret6(uint64_t nr, NevaArchSyscallRet6* out);
void neva_arch_syscall_ret12(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet12* out);
void neva_arch_syscall_ret13(uint64_t nr, uint64_t a0, uint64_t a1,
                             NevaArchSyscallRet13* out);
