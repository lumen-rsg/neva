//
// Minimal ELF32/ELF64 definitions for Neva OS binary loader.
// Only defines what the loader needs — no section headers, no dynamic linking.
//

#pragma once
#include <stdint.h>
#include <stddef.h>

// Forward declaration — full definition is in mmu.h
typedef struct AddressSpace AddressSpace;
typedef struct VmObject VmObject;

// ELF identification
#define EI_NIDENT   16
#define ELFMAG0     0x7f
#define ELFMAG1     'E'
#define ELFMAG2     'L'
#define ELFMAG3     'F'
#define EI_VERSION  6
#define ELFCLASS32  1
#define ELFCLASS64  2
#define ELFDATA2LSB 1

// File and format versions
#define ET_EXEC     2
#define ET_DYN      3
#define EV_CURRENT  1

// Machine types
#define EM_MIPS     8
#define EM_AARCH64  183

// Segment types
#define PT_LOAD     1

// Segment flags
#define PF_X        1
#define PF_W        2
#define PF_R        4

// ELF32 header
typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32_Ehdr;

// ELF32 program header
typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32_Phdr;

// ELF64 header
typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

// ELF64 program header
typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

#include "arch/elf_defs.h"

// Result of loading an ELF image
typedef struct {
    uintptr_t entry_point;
    uintptr_t brk_base;     // End of loaded segments (for SBRK)
    uintptr_t load_bias;    // Effective load bias applied to ET_DYN images
} ElfLoadResult;

// Load an ELF image into the given address space.
// Maps LOAD segments with an optional load_bias (for ASLR), sets entry point
// and brk_base in result. load_bias shifts all segment mappings and entry point.
// Pass 0 for load_bias to load at original ELF addresses.
// Returns 0 on success, -1 on error.
int elf_load(AddressSpace* as, const void* image, size_t image_size,
             uintptr_t load_bias, ElfLoadResult* result);

// Load a page-congruent executable VMO. Immutable segments remain pager-backed;
// writable initial data is copied into private pages already supplied by EL0.
int elf_load_vmo(AddressSpace* as, VmObject* object,
                 uintptr_t load_bias, ElfLoadResult* result);
