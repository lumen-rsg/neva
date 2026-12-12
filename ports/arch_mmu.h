#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct ArchMmuLayoutSnapshot {
    uintptr_t lower_root_physical;
    uintptr_t upper_root_physical;
    uintptr_t stack_pointer;
    uintptr_t vector_base;
    int wxn_enabled;
} ArchMmuLayoutSnapshot;

void arch_mmu_publish_pte(void);
void arch_mmu_sync_instruction_page(uintptr_t kernel_page_va, size_t page_size);
void arch_dma_clean_range(uintptr_t kernel_va, size_t byte_length);
void arch_dma_invalidate_range(uintptr_t kernel_va, size_t byte_length);
int arch_mmu_enable(uint16_t lower_asid, uintptr_t lower_root_physical,
                    uintptr_t upper_root_physical);
void arch_mmu_read_layout(ArchMmuLayoutSnapshot* out);
