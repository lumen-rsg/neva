#pragma once
#include <stdint.h>

// This exactly matches our ARM64 Assembly stack layout.
typedef struct {
    uint64_t x[30];    // x0-x29 (240 bytes)
    uint64_t lr;       // x30    (8 bytes)
    uint64_t sp_el0;   // User Stack Pointer (8 bytes)
    uint64_t elr_el1;  // Program Counter (8 bytes)
    uint64_t spsr_el1; // CPU State (8 bytes)
} TrapFrame; // Total: 272 bytes (Perfectly aligned to 16 bytes!)
