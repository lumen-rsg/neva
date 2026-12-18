#pragma once
#include <stdint.h>

// Matches boot/mips32/diagnostic.S save/restore TrapFrame layout (160 bytes).
typedef struct {
    uint32_t regs[32];     // $0..$31 ($29=sp, $31=ra)
    uint32_t hi;
    uint32_t lo;
    uint32_t cp0_status;
    uint32_t cp0_epc;
    uint32_t cp0_cause;
    uint32_t cp0_badvaddr;
    uint32_t pad[2];
} TrapFrame;

_Static_assert(sizeof(TrapFrame) == 160 && (sizeof(TrapFrame) % 16) == 0,
               "MIPS32 TrapFrame must remain 160 bytes and 16-byte aligned");
