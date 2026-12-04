#pragma once
#include "thread.h"
#include <stdint.h>

#define ARCH_MMIO_ZERO_REG 31U

typedef struct ArchMmioFaultAccess {
    uintptr_t effective_address;
    uint32_t target_register;
    uint32_t instruction_size;
    int is_write;
} ArchMmioFaultAccess;

int arch_mmio_decode_access(const TrapFrame* frame, uint32_t instruction,
                            uint64_t fault_syndrome, ArchMmioFaultAccess* out);
uint32_t arch_mmio_read_reg(const TrapFrame* frame, uint32_t reg_index);
void arch_mmio_complete_read(TrapFrame* frame, uint32_t reg_index,
                             uint32_t value, uint32_t instruction_size);
void arch_mmio_complete_write(TrapFrame* frame, uint32_t instruction_size);
