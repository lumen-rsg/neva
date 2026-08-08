//
// ELF64 Loader for Neva OS
//
// Parses ELF headers and maps LOAD segments into a process address space.
// Only supports static AArch64 executables with PT_LOAD segments.
//

#include "elf.h"
#include "mmu.h"
#include "pmm.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>

// Validate the ELF header — must be 64-bit little-endian AArch64 executable
static int elf_validate(const Elf64_Ehdr* hdr, size_t image_size) {
    if (image_size < sizeof(Elf64_Ehdr)) {
        LOG_ERROR0("ELF: image too small\n");
        return -1;
    }
    if (hdr->e_ident[0] != ELFMAG0 || hdr->e_ident[1] != ELFMAG1 ||
        hdr->e_ident[2] != ELFMAG2 || hdr->e_ident[3] != ELFMAG3) {
        LOG_ERROR0("ELF: bad magic\n");
        return -1;
    }
    if (hdr->e_ident[4] != ELFCLASS64) {
        LOG_ERROR0("ELF: not 64-bit\n");
        return -1;
    }
    if (hdr->e_ident[5] != ELFDATA2LSB) {
        LOG_ERROR0("ELF: not little-endian\n");
        return -1;
    }
    if (hdr->e_machine != EM_AARCH64) {
        LOG_ERROR0("ELF: not AArch64\n");
        return -1;
    }
    if (hdr->e_phoff == 0 || hdr->e_phnum == 0) {
        LOG_ERROR0("ELF: no program headers\n");
        return -1;
    }
    return 0;
}

// Map ELF segment flags to ARM64 PTE flags
static uint64_t elf_flags_to_pte(uint32_t p_flags) {
    if (p_flags & PF_X) {
        return PTE_USER_PRIVATE_RX;   // Read + Execute only (W^X)
    }
    if (p_flags & PF_W) {
        return PTE_USER_PRIVATE_RW;
    }
    return PTE_USER_PRIVATE_RO;
}

int elf_load(AddressSpace* as, const void* image, size_t image_size,
             uintptr_t load_bias, ElfLoadResult* result) {
    const Elf64_Ehdr* hdr = (const Elf64_Ehdr*)image;

    if (elf_validate(hdr, image_size) < 0) return -1;

    result->entry_point = hdr->e_entry + load_bias;
    result->brk_base = 0;

    // Iterate program headers
    const uint8_t* img = (const uint8_t*)image;
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        // Bounds check
        size_t phoff = hdr->e_phoff + i * hdr->e_phentsize;
        if (phoff + sizeof(Elf64_Phdr) > image_size) {
            LOG_ERROR0("ELF: program header out of bounds\n");
            return -1;
        }

        const Elf64_Phdr* ph = (const Elf64_Phdr*)(img + phoff);

        if (ph->p_type != PT_LOAD) continue;

        // Segment data bounds check
        if (ph->p_offset + ph->p_filesz > image_size) {
            LOG_ERROR0("ELF: segment data out of bounds\n");
            return -1;
        }

        uint64_t pte_flags = elf_flags_to_pte(ph->p_flags);

        // Calculate page-aligned range with load bias applied
        uintptr_t seg_start = ph->p_vaddr + load_bias;
        uintptr_t seg_end = seg_start + ph->p_memsz;
        uintptr_t page_start = seg_start & ~((uintptr_t)MMU_PAGE_SIZE - 1);
        uintptr_t page_end = (seg_end + MMU_PAGE_SIZE - 1) & ~((uintptr_t)MMU_PAGE_SIZE - 1);

        const uint8_t* seg_data = img + ph->p_offset;

        // Map each page in the segment
        for (uintptr_t va = page_start; va < page_end; va += MMU_PAGE_SIZE) {
            uintptr_t phys = pmm_alloc_page();
            if (phys == 0) {
                LOG_ERROR0("ELF: out of physical pages\n");
                return -1;
            }

            // Zero the page first (PMM pages have undefined contents)
            uint8_t* dst = (uint8_t*)phys;
            for (size_t j = 0; j < MMU_PAGE_SIZE; j++) dst[j] = 0;

            // Copy segment data that falls within this page
            // Handles segments that don't start on page boundaries.
            // seg_data covers [seg_start, seg_start + p_filesz)
            // This page covers [va, va + PAGE_SIZE)
            uintptr_t seg_data_start = seg_start;
            uintptr_t seg_data_end = seg_start + ph->p_filesz;
            uintptr_t page_end_addr = va + MMU_PAGE_SIZE;

            uintptr_t copy_start = (va > seg_data_start) ? va : seg_data_start;
            uintptr_t copy_end = (page_end_addr < seg_data_end) ? page_end_addr : seg_data_end;

            if (copy_start < copy_end) {
                size_t dst_off = (size_t)(copy_start - va);
                size_t src_off = (size_t)(copy_start - seg_start);
                size_t copy_len = (size_t)(copy_end - copy_start);
                for (size_t j = 0; j < copy_len; j++) {
                    dst[dst_off + j] = seg_data[src_off + j];
                }
            }
            // BSS region (memsz > filesz) is already zeroed from the memset above

            if (mmu_map_page(as, va, phys, pte_flags) < 0) {
                LOG_ERROR0("ELF: failed to map page\n");
                pmm_free_page(phys);
                return -1;
            }
        }

        // Track the highest address for brk_base
        if (page_end > result->brk_base) {
            result->brk_base = page_end;
        }
    }

    if (result->brk_base == 0) {
        LOG_ERROR0("ELF: no LOAD segments found\n");
        return -1;
    }

    return 0;
}
