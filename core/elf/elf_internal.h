#pragma once

#include "elf.h"
#include "mmu.h"
#include "vm.h"

#define ELF_MAX_PROGRAM_HEADERS 64U

typedef struct {
    uintptr_t segment_start;
    uintptr_t segment_end;
    uintptr_t page_start;
    uintptr_t page_end;
} ElfSegmentRange;

void elf_copy_bytes(void* destination, const void* source, size_t size);
void elf_zero_bytes(void* destination, size_t size);
int elf_read_program_header(const uint8_t* image, size_t image_size,
                            const ElfNative_Ehdr* hdr, uint16_t index,
                            ElfNative_Phdr* ph);
int elf_segment_range(const ElfNative_Phdr* ph, size_t image_size,
                      uintptr_t load_bias, ElfSegmentRange* range);
int elf_validate_image(const void* image, size_t accessible_size,
                       size_t image_size, uintptr_t load_bias,
                       ElfNative_Ehdr* hdr, ElfLoadResult* result);
uint64_t elf_flags_to_pte(uint32_t p_flags);
VmProt elf_flags_to_vm_prot(uint32_t p_flags);
uint64_t elf_segment_owner(uint16_t segment_index);
