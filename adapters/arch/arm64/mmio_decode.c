#include "arch_mmio.h"

#define AARCH64_LDR_STR_UIMM32_MASK 0xFFC00000U
#define AARCH64_STR_UIMM32_OPCODE 0xB9000000U
#define AARCH64_LDR_UIMM32_OPCODE 0xB9400000U
#define AARCH64_LOAD_BIT 0x00400000U
#define AARCH64_REG_MASK 31U
#define AARCH64_RN_SHIFT 5U
#define AARCH64_IMM12_SHIFT 10U
#define AARCH64_IMM12_MASK 0xFFFU
#define AARCH64_ESR_WNR_BIT (1ULL << 6)
#define AARCH64_INSN_SIZE_BYTES 4U

static uint64_t arm64_frame_read_gpr(const TrapFrame* frame, uint32_t reg) {
    if (!frame || reg >= ARCH_MMIO_ZERO_REG) return 0ULL;
    if (reg == 30U) return frame->lr;
    return frame->x[reg];
}

int arch_mmio_decode_access(const TrapFrame* frame, uint32_t instruction,
                            uint64_t fault_syndrome, ArchMmioFaultAccess* out) {
    if (!frame || !out) return -1;
    // AArch64 LDR/STR (unsigned immediate), restricted to naturally aligned
    // 32-bit accesses.
    uint32_t opcode = instruction & AARCH64_LDR_STR_UIMM32_MASK;
    if (opcode != AARCH64_STR_UIMM32_OPCODE && opcode != AARCH64_LDR_UIMM32_OPCODE) {
        return -1;
    }

    uint32_t source_register = (instruction >> AARCH64_RN_SHIFT) & AARCH64_REG_MASK;
    if (source_register >= ARCH_MMIO_ZERO_REG) return -1;

    uint32_t target_register = instruction & AARCH64_REG_MASK;
    uint32_t immediate = ((instruction >> AARCH64_IMM12_SHIFT) & AARCH64_IMM12_MASK)
        * sizeof(uint32_t);
    uint64_t base_val = arm64_frame_read_gpr(frame, source_register);
    if (base_val > UINTPTR_MAX - immediate) return -1;
    uintptr_t effective = (uintptr_t)(base_val + immediate);
    if ((effective & 3U) != 0) return -1;

    int is_write = (instruction & AARCH64_LOAD_BIT) == 0;
    int wnr = (fault_syndrome & AARCH64_ESR_WNR_BIT) != 0;
    if (is_write != wnr) {
        return -1;
    }

    *out = (ArchMmioFaultAccess){
        .effective_address = effective,
        .target_register = target_register,
        .instruction_size = AARCH64_INSN_SIZE_BYTES,
        .is_write = is_write,
    };
    return 0;
}

uint32_t arch_mmio_read_reg(const TrapFrame* frame, uint32_t reg_index) {
    return (uint32_t)arm64_frame_read_gpr(frame, reg_index);
}

void arch_mmio_complete_read(TrapFrame* frame, uint32_t reg_index,
                             uint32_t value, uint32_t instruction_size) {
    if (!frame) return;
    if (reg_index == 30U) {
        frame->lr = value;
    } else if (reg_index < 30U) {
        frame->x[reg_index] = value;
    }
    if (frame->elr_el1 <= UINT64_MAX - instruction_size) {
        frame->elr_el1 += instruction_size;
    }
}

void arch_mmio_complete_write(TrapFrame* frame, uint32_t instruction_size) {
    if (!frame) return;
    if (frame->elr_el1 <= UINT64_MAX - instruction_size) {
        frame->elr_el1 += instruction_size;
    }
}
