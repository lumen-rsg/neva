#include "elf_internal.h"

#include "debug.h"

void elf_copy_bytes(void* destination, const void* source, size_t size) {
    uint8_t* dst = (uint8_t*)destination;
    const uint8_t* src = (const uint8_t*)source;
    if (size >= sizeof(uint64_t)
        && (((uintptr_t)dst | (uintptr_t)src) & (sizeof(uint64_t) - 1U)) == 0U) {
        uint64_t* dst64 = (uint64_t*)destination;
        const uint64_t* src64 = (const uint64_t*)source;
        size_t words = size / sizeof(uint64_t);
        for (size_t i = 0; i < words; i++) dst64[i] = src64[i];
        size_t done = words * sizeof(uint64_t);
        for (size_t i = done; i < size; i++) dst[i] = src[i];
        return;
    }
    for (size_t i = 0; i < size; i++) dst[i] = src[i];
}

void elf_zero_bytes(void* destination, size_t size) {
    uint8_t* dst = (uint8_t*)destination;
    size_t i = 0;
    while (i < size && (((uintptr_t)(dst + i)) & (sizeof(uint64_t) - 1U)) != 0U) {
        dst[i++] = 0;
    }
    uint64_t* dst64 = (uint64_t*)(void*)(dst + i);
    size_t words = (size - i) / sizeof(uint64_t);
    for (size_t w = 0; w < words; w++) dst64[w] = 0;
    i += words * sizeof(uint64_t);
    while (i < size) dst[i++] = 0;
}

int elf_read_program_header(const uint8_t* image, size_t image_size,
                            const ElfNative_Ehdr* hdr, uint16_t index,
                            ElfNative_Phdr* ph) {
    if (index >= hdr->e_phnum) return -1;
    size_t phoff = (size_t)hdr->e_phoff
        + (size_t)index * sizeof(ElfNative_Phdr);
    if (phoff > image_size || sizeof(ElfNative_Phdr) > image_size - phoff) {
        return -1;
    }
    elf_copy_bytes(ph, image + phoff, sizeof(*ph));
    return 0;
}

// Validate the ELF header — Neva supports native ET_EXEC and ET_DYN.
static int elf_validate_header(const void* image, size_t accessible_size,
                               uintptr_t load_bias, ElfNative_Ehdr* hdr) {
    if (!image || accessible_size < sizeof(*hdr)) {
        LOG_ERROR0("ELF: image too small\n");
        return -1;
    }
    elf_copy_bytes(hdr, image, sizeof(*hdr));
    if (hdr->e_ident[0] != ELFMAG0 || hdr->e_ident[1] != ELFMAG1
        || hdr->e_ident[2] != ELFMAG2 || hdr->e_ident[3] != ELFMAG3) {
        LOG_ERROR0("ELF: bad magic\n");
        return -1;
    }
    if (hdr->e_ident[4] != ELF_NATIVE_CLASS) {
        LOG_ERROR0("ELF: unsupported class\n");
        return -1;
    }
    if (hdr->e_ident[5] != ELFDATA2LSB) {
        LOG_ERROR0("ELF: not little-endian\n");
        return -1;
    }
    if (hdr->e_ident[EI_VERSION] != EV_CURRENT
        || hdr->e_version != EV_CURRENT) {
        LOG_ERROR0("ELF: unsupported version\n");
        return -1;
    }
    if (hdr->e_type == ET_EXEC) {
        if (load_bias != 0) {
            LOG_ERROR0("ELF: unsupported load bias for ET_EXEC\n");
            return -1;
        }
    } else if (hdr->e_type == ET_DYN) {
        if ((load_bias & (MMU_PAGE_SIZE - 1U)) != 0) {
            LOG_ERROR0("ELF: unaligned load bias\n");
            return -1;
        }
    } else {
        LOG_ERROR0("ELF: unsupported file type\n");
        return -1;
    }
    if (hdr->e_machine != ELF_NATIVE_MACHINE) {
        LOG_ERROR0("ELF: unsupported machine\n");
        return -1;
    }
    if (hdr->e_ehsize != sizeof(*hdr)
        || hdr->e_phentsize != sizeof(ElfNative_Phdr)) {
        LOG_ERROR0("ELF: invalid header sizes\n");
        return -1;
    }
    if (hdr->e_phoff < sizeof(*hdr) || hdr->e_phnum == 0
        || hdr->e_phnum > ELF_MAX_PROGRAM_HEADERS
        || hdr->e_phoff > accessible_size
        || hdr->e_phnum > (accessible_size - (size_t)hdr->e_phoff)
                          / sizeof(ElfNative_Phdr)) {
        LOG_ERROR0("ELF: no program headers\n");
        return -1;
    }
    return 0;
}

int elf_segment_range(const ElfNative_Phdr* ph, size_t image_size,
                      uintptr_t load_bias, ElfSegmentRange* range) {
    if (ph->p_filesz > ph->p_memsz) {
        LOG_ERROR0("ELF: segment filesz exceeds memsz\n");
        return -1;
    }
    if (ph->p_offset > image_size
        || ph->p_filesz > image_size - (size_t)ph->p_offset) {
        LOG_ERROR0("ELF: segment data out of bounds\n");
        return -1;
    }
    if ((ph->p_flags & PF_R) == 0
        || (ph->p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) {
        LOG_ERROR0("ELF: invalid segment permissions\n");
        return -1;
    }
    if (ph->p_align > 1
        && ((ph->p_align & (ph->p_align - 1)) != 0
            || ((ph->p_vaddr - ph->p_offset) & (ph->p_align - 1)) != 0)) {
        LOG_ERROR0("ELF: invalid segment alignment\n");
        return -1;
    }
    if (ph->p_memsz == 0) {
        *range = (ElfSegmentRange){ 0 };
        return 0;
    }
    if (ph->p_vaddr > UINTPTR_MAX - load_bias) {
        LOG_ERROR0("ELF: segment address overflow\n");
        return -1;
    }

    uintptr_t segment_start = (uintptr_t)ph->p_vaddr + load_bias;
    if (ph->p_memsz > UINTPTR_MAX - segment_start) {
        LOG_ERROR0("ELF: segment size overflow\n");
        return -1;
    }
    uintptr_t segment_end = segment_start + (uintptr_t)ph->p_memsz;
    if (segment_start < USER_CODE_BASE) {
        LOG_ERROR0("ELF: segment outside process image range\n");
        return -1;
    }
    if (segment_end > UINTPTR_MAX - (MMU_PAGE_SIZE - 1)) {
        LOG_ERROR0("ELF: segment page range overflow\n");
        return -1;
    }

    range->segment_start = segment_start;
    range->segment_end = segment_end;
    range->page_start = segment_start & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    range->page_end = (segment_end + MMU_PAGE_SIZE - 1)
        & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    if (range->page_end > USER_IMAGE_LIMIT) {
        LOG_ERROR0("ELF: segment outside process image range\n");
        return -1;
    }
    return 0;
}

int elf_validate_image(const void* image, size_t accessible_size,
                       size_t image_size, uintptr_t load_bias,
                       ElfNative_Ehdr* hdr, ElfLoadResult* result) {
    if (elf_validate_header(image, accessible_size,
                            load_bias, hdr) < 0) {
        return -1;
    }
    uintptr_t effective_bias = (hdr->e_type == ET_DYN && load_bias == 0)
        ? USER_ET_DYN_BASE : load_bias;
    if (hdr->e_entry > UINTPTR_MAX - effective_bias) {
        LOG_ERROR0("ELF: entry address overflow\n");
        return -1;
    }

    const uint8_t* bytes = (const uint8_t*)image;
    uintptr_t entry = (uintptr_t)hdr->e_entry + effective_bias;
    uintptr_t brk_base = 0;
    int load_segments = 0;
    int executable_entry = 0;
    uintptr_t seen_start[ELF_MAX_PROGRAM_HEADERS];
    uintptr_t seen_end[ELF_MAX_PROGRAM_HEADERS];
    uint16_t seen_count = 0;

    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(bytes, accessible_size, hdr, i, &ph) < 0) {
            LOG_ERROR0("ELF: program header out of bounds\n");
            return -1;
        }
        if (ph.p_type != PT_LOAD) continue;

        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, effective_bias, &range) < 0) {
            return -1;
        }
        if (ph.p_memsz == 0) continue;
        load_segments++;

        for (uint16_t j = 0; j < seen_count; j++) {
            if (range.page_start < seen_end[j]
                && seen_start[j] < range.page_end) {
                LOG_ERROR0("ELF: overlapping load segments\n");
                return -1;
            }
        }
        seen_start[seen_count] = range.page_start;
        seen_end[seen_count] = range.page_end;
        seen_count++;

        if ((ph.p_flags & PF_X) != 0
            && entry >= range.segment_start && entry < range.segment_end) {
            executable_entry = 1;
        }
        if (range.page_end > brk_base) brk_base = range.page_end;
    }

    if (load_segments == 0 || !executable_entry) {
        LOG_ERROR0("ELF: no loadable executable entry\n");
        return -1;
    }
    if (brk_base > UINTPTR_MAX - USER_DEFAULT_BRK_RESERVE
        || brk_base + USER_DEFAULT_BRK_RESERVE > USER_SHM_BASE - USER_PAGE_SIZE) {
        LOG_ERROR0("ELF: default heap reservation exceeds image arena\n");
        return -1;
    }
    result->entry_point = entry;
    result->brk_base = brk_base;
    result->load_bias = effective_bias;
    return 0;
}

uint64_t elf_flags_to_pte(uint32_t p_flags) {
    if (p_flags & PF_X) {
        return PTE_USER_PRIVATE_RX;   // Read + Execute only (W^X)
    }
    if (p_flags & PF_W) {
        return PTE_USER_PRIVATE_RW;
    }
    return PTE_USER_PRIVATE_RO;
}

VmProt elf_flags_to_vm_prot(uint32_t p_flags) {
    if ((p_flags & PF_X) != 0) return VM_PROT_READ | VM_PROT_EXEC;
    if ((p_flags & PF_W) != 0) return VM_PROT_READ | VM_PROT_WRITE;
    return VM_PROT_READ;
}

uint64_t elf_segment_owner(uint16_t segment_index) {
    return ((uint64_t)VM_OWNER_IMAGE << 32) | ((uint64_t)segment_index + 1U);
}
