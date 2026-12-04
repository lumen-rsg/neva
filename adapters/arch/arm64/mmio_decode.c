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
    if (source_register == ARCH_MMIO_ZERO_REG) return -1;

    uint32_t target_register = instruction & AARCH64_REG_MASK;
    uint32_t immediate = ((instruction >> AARCH64_IMM12_SHIFT) & AARCH64_IMM12_MASK)
        * sizeof(uint32_t);
    uintptr_t effective = (uintptr_t)frame->x[source_register] + immediate;
    if ((effective & 3U) != 0) return -1;

    int is_write = (instruction & AARCH64_LOAD_BIT) == 0;
    if (is_write && (fault_syndrome & AARCH64_ESR_WNR_BIT) == 0) {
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
    if (!frame || reg_index == ARCH_MMIO_ZERO_REG) return 0U;
    return (uint32_t)frame->x[reg_index];
}

void arch_mmio_complete_read(TrapFrame* frame, uint32_t reg_index,
                             uint32_t value, uint32_t instruction_size) {
    if (!frame) return;
    if (reg_index != ARCH_MMIO_ZERO_REG) frame->x[reg_index] = value;
    frame->elr_el1 += instruction_size;
}

void arch_mmio_complete_write(TrapFrame* frame, uint32_t instruction_size) {
    if (!frame) return;
    frame->elr_el1 += instruction_size;
}
