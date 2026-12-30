#include "arch_mmio.h"

#define MIPS32_OP_LW  0x23U
#define MIPS32_OP_SW  0x2BU
#define MIPS32_INSN_SIZE_BYTES 4U

int arch_mmio_decode_access(const TrapFrame* frame, uint32_t instruction,
                            uint64_t fault_syndrome, ArchMmioFaultAccess* out) {
    if (!frame || !out) return -1;

    uint32_t opcode = (instruction >> 26) & 0x3FU;
    if (opcode != MIPS32_OP_LW && opcode != MIPS32_OP_SW) return -1;

    int is_write = (opcode == MIPS32_OP_SW);
    uint32_t exc = (uint32_t)((fault_syndrome >> 2) & 0x1FU);
    if (is_write) {
        if (exc != 3U && exc != 1U) return -1; // TLBS or TLBM
    } else {
        if (exc != 2U) return -1; // TLBL
    }

    uint32_t base_reg = (instruction >> 21) & 0x1FU;
    uint32_t rt_reg = (instruction >> 16) & 0x1FU;
    int16_t offset = (int16_t)(instruction & 0xFFFFU);
    if (base_reg == 0U) return -1;

    uint32_t effective_u32 =
        (uint32_t)frame->regs[base_reg] + (uint32_t)(int32_t)offset;
    uintptr_t effective = (uintptr_t)effective_u32;
    if ((effective & 3U) != 0U) return -1;

    *out = (ArchMmioFaultAccess){
        .effective_address = effective,
        .target_register = rt_reg,
        .instruction_size = MIPS32_INSN_SIZE_BYTES,
        .is_write = is_write,
    };
    return 0;
}

uint32_t arch_mmio_read_reg(const TrapFrame* frame, uint32_t reg_index) {
    if (!frame || reg_index == 0U || reg_index >= 32U) return 0U;
    return frame->regs[reg_index];
}

void arch_mmio_complete_read(TrapFrame* frame, uint32_t reg_index,
                             uint32_t value, uint32_t instruction_size) {
    if (!frame) return;
    if (reg_index != 0U && reg_index < 32U) frame->regs[reg_index] = value;
    frame->cp0_epc += instruction_size;
}

void arch_mmio_complete_write(TrapFrame* frame, uint32_t instruction_size) {
    if (!frame) return;
    frame->cp0_epc += instruction_size;
}
