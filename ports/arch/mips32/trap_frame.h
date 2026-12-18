#pragma once
#include <stdint.h>

// MIPS32 TrapFrame layout (272 bytes, 16-byte aligned).
typedef struct {
    uint32_t regs[32];        // 0..127: $0..$31 ($2=v0, $3=v1, $4=a0, $5=a1, $6=a2, $7=a3, $29=sp, $31=ra)
    uint32_t hi;              // 128
    uint32_t lo;              // 132
    uint32_t cp0_status;      // 136
    uint32_t cp0_epc;         // 140
    uint32_t cp0_cause;       // 144
    uint32_t cp0_badvaddr;    // 148
    uint32_t syscall_ret_buf; // 152: user uint64_t[13] buffer pointer (0 if none)
    uint32_t syscall_ret_cnt; // 156: pending return count 0..13
    uint64_t x[13];           // 160..263: arch-neutral syscall args/results
    uint64_t pad;             // 264..271
} TrapFrame;

_Static_assert(sizeof(TrapFrame) == 272 && (sizeof(TrapFrame) % 16) == 0,
               "MIPS32 TrapFrame must remain 272 bytes and 16-byte aligned");
