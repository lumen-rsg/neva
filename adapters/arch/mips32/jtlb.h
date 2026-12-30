#pragma once
#include "mmu.h"
#include <stddef.h>
#include <stdint.h>

#define MIPS32_JTLB_ENTRIES   32U
#define MIPS32_JTLB_MAX_WIRED 8U
#define MIPS32_DCACHE_LINE    64U
#define MIPS32_ICACHE_LINE    64U

void mips32_jtlb_init(void);
void mips32_jtlb_set_active_space(uint32_t cpu, AddressSpace* as);
AddressSpace* mips32_jtlb_active_space(uint32_t cpu);

int mips32_jtlb_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr, uint64_t flags);
uintptr_t mips32_jtlb_unmap_page(AddressSpace* as, uintptr_t vaddr);
uint64_t mips32_jtlb_lookup_pte(const AddressSpace* as, uintptr_t vaddr);
int mips32_jtlb_refill(uintptr_t badvaddr);
int mips32_jtlb_refill_checked(uintptr_t badvaddr, int is_write, int is_exec);

int mips32_jtlb_map_kseg2_page(uintptr_t kseg2_va, uintptr_t paddr, uint32_t cca);
int mips32_jtlb_map_kseg2_wired(uintptr_t kseg2_va, uintptr_t paddr, uint32_t cca);
void mips32_jtlb_unmap_kseg2_page(uintptr_t kseg2_va);
uint32_t mips32_jtlb_wired_count(void);

void mips32_cache_sync_range(uintptr_t kseg0_start, size_t bytes);
