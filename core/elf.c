//
// ELF64 Loader for Neva OS
//
// Parses ELF headers and maps LOAD segments into a process address space.
// Only supports static AArch64 executables with PT_LOAD segments.
//

#include "physical_access.h"
#include "elf.h"
#include "mmu.h"
#include "pmm.h"
#include "debug.h"
#include "vm_object.h"
#include <stdint.h>
#include <stddef.h>

#define ELF_MAX_PROGRAM_HEADERS 64U

typedef struct {
    uintptr_t segment_start;
    uintptr_t segment_end;
    uintptr_t page_start;
    uintptr_t page_end;
} ElfSegmentRange;

static void copy_bytes(void* destination, const void* source, size_t size) {
    uint8_t* dst = (uint8_t*)destination;
    const uint8_t* src = (const uint8_t*)source;
    for (size_t i = 0; i < size; i++) dst[i] = src[i];
}

static int elf_read_program_header(const uint8_t* image, size_t image_size,
                                   const Elf64_Ehdr* hdr, uint16_t index,
                                   Elf64_Phdr* ph) {
    if (index >= hdr->e_phnum) return -1;
    size_t phoff = (size_t)hdr->e_phoff
        + (size_t)index * sizeof(Elf64_Phdr);
    if (phoff > image_size || sizeof(Elf64_Phdr) > image_size - phoff) {
        return -1;
    }
    copy_bytes(ph, image + phoff, sizeof(*ph));
    return 0;
}

// Validate the ELF header — Neva currently supports static AArch64 ET_EXEC.
static int elf_validate_header(const void* image, size_t accessible_size,
                               uintptr_t load_bias, Elf64_Ehdr* hdr) {
    if (!image || accessible_size < sizeof(*hdr)) {
        LOG_ERROR0("ELF: image too small\n");
        return -1;
    }
    copy_bytes(hdr, image, sizeof(*hdr));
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
    if (hdr->e_ident[EI_VERSION] != EV_CURRENT
        || hdr->e_version != EV_CURRENT) {
        LOG_ERROR0("ELF: unsupported version\n");
        return -1;
    }
    if (hdr->e_type != ET_EXEC || load_bias != 0) {
        LOG_ERROR0("ELF: unsupported file type or load bias\n");
        return -1;
    }
    if (hdr->e_machine != EM_AARCH64) {
        LOG_ERROR0("ELF: not AArch64\n");
        return -1;
    }
    if (hdr->e_ehsize != sizeof(*hdr)
        || hdr->e_phentsize != sizeof(Elf64_Phdr)) {
        LOG_ERROR0("ELF: invalid header sizes\n");
        return -1;
    }
    if (hdr->e_phoff < sizeof(*hdr) || hdr->e_phnum == 0
        || hdr->e_phnum > ELF_MAX_PROGRAM_HEADERS
        || hdr->e_phoff > accessible_size
        || hdr->e_phnum > (accessible_size - (size_t)hdr->e_phoff)
                          / sizeof(Elf64_Phdr)) {
        LOG_ERROR0("ELF: no program headers\n");
        return -1;
    }
    return 0;
}

static int elf_segment_range(const Elf64_Phdr* ph, size_t image_size,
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
    if ((ph->p_flags & PF_R) == 0 || (ph->p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) {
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

static int elf_validate_image(const void* image, size_t accessible_size,
                              size_t image_size,
                              uintptr_t load_bias, Elf64_Ehdr* hdr,
                              ElfLoadResult* result) {
    if (elf_validate_header(image, accessible_size,
                            load_bias, hdr) < 0) return -1;
    if (hdr->e_entry > UINTPTR_MAX - load_bias) {
        LOG_ERROR0("ELF: entry address overflow\n");
        return -1;
    }

    const uint8_t* bytes = (const uint8_t*)image;
    uintptr_t entry = (uintptr_t)hdr->e_entry + load_bias;
    uintptr_t brk_base = 0;
    int load_segments = 0;
    int executable_entry = 0;

    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(bytes, accessible_size, hdr, i, &ph) < 0) {
            LOG_ERROR0("ELF: program header out of bounds\n");
            return -1;
        }
        if (ph.p_type != PT_LOAD) continue;

        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) return -1;
        if (ph.p_memsz == 0) continue;
        load_segments++;

        for (uint16_t j = 0; j < i; j++) {
            Elf64_Phdr prior;
            if (elf_read_program_header(bytes, accessible_size,
                                        hdr, j, &prior) < 0) return -1;
            if (prior.p_type != PT_LOAD || prior.p_memsz == 0) continue;
            ElfSegmentRange prior_range;
            if (elf_segment_range(&prior, image_size, load_bias, &prior_range) < 0) return -1;
            if (range.page_start < prior_range.page_end
                && prior_range.page_start < range.page_end) {
                LOG_ERROR0("ELF: overlapping load segments\n");
                return -1;
            }
        }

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

static VmProt elf_flags_to_vm_prot(uint32_t p_flags) {
    if ((p_flags & PF_X) != 0) return VM_PROT_READ | VM_PROT_EXEC;
    if ((p_flags & PF_W) != 0) return VM_PROT_READ | VM_PROT_WRITE;
    return VM_PROT_READ;
}

static uint64_t elf_segment_owner(uint16_t segment_index) {
    return ((uint64_t)VM_OWNER_IMAGE << 32) | ((uint64_t)segment_index + 1U);
}

static void elf_unpublish_areas_locked(AddressSpace* as, const uint8_t* image,
                                       size_t image_size, const Elf64_Ehdr* hdr,
                                       uintptr_t load_bias, uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(image, image_size, hdr, i, &ph) < 0) continue;
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) continue;
        (void)vm_area_remove_owned(&as->vm.areas, range.page_start,
                                   range.page_end, VM_AREA_IMAGE,
                                   elf_segment_owner(i));
    }
    uintptr_t guard_start = brk_base + USER_DEFAULT_BRK_RESERVE;
    (void)vm_area_remove_owned(&as->vm.areas, guard_start,
                               guard_start + USER_PAGE_SIZE, VM_AREA_GUARD,
                               VM_OWNER_HEAP_GUARD);
}

static int elf_publish_areas(AddressSpace* as, const uint8_t* image,
                             size_t image_size, const Elf64_Ehdr* hdr,
                             uintptr_t load_bias, uintptr_t brk_base) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(image, image_size, hdr, i, &ph) < 0) goto fail;
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) goto fail;
        VmProt prot = elf_flags_to_vm_prot(ph.p_flags);
        VmAreaSpec spec = {
            .start = range.page_start,
            .end = range.page_end,
            .prot = prot,
            .max_prot = prot,
            .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
            .attributes = VM_AREA_RESERVED,
            .kind = VM_AREA_IMAGE,
            .owner_id = elf_segment_owner(i),
        };
        if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) goto fail;
    }

    uintptr_t guard_start = brk_base + USER_DEFAULT_BRK_RESERVE;
    VmAreaSpec guard = {
        .start = guard_start,
        .end = guard_start + USER_PAGE_SIZE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_NONE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_GUARD,
        .owner_id = VM_OWNER_HEAP_GUARD,
    };
    if (vm_area_insert(&as->vm.areas, &guard) != NEVA_STATUS_OK) goto fail;
    vm_address_unlock(&as->vm, irq_state);
    return 0;

fail:
    elf_unpublish_areas_locked(as, image, image_size, hdr, load_bias, brk_base);
    vm_address_unlock(&as->vm, irq_state);
    return -1;
}

static void elf_rollback(AddressSpace* as, const uint8_t* image,
                         size_t image_size, const Elf64_Ehdr* hdr,
                         uintptr_t load_bias, uint16_t current_segment,
                         uintptr_t current_end, uintptr_t brk_base) {
    for (uint16_t i = 0; i <= current_segment; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(image, image_size, hdr, i, &ph) < 0) break;
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) break;
        uintptr_t end = (i == current_segment) ? current_end : range.page_end;
        for (uintptr_t va = range.page_start; va < end; va += MMU_PAGE_SIZE) {
            (void)mmu_unmap_page(as, va);
        }
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    elf_unpublish_areas_locked(as, image, image_size, hdr, load_bias, brk_base);
    vm_address_unlock(&as->vm, irq_state);
}

int elf_load(AddressSpace* as, const void* image, size_t image_size,
             uintptr_t load_bias, ElfLoadResult* result) {
    if (!as || !result) return -1;
    Elf64_Ehdr hdr;
    ElfLoadResult validated_result;
    if (elf_validate_image(image, image_size, image_size, load_bias, &hdr,
                           &validated_result) < 0) {
        return -1;
    }

    const uint8_t* img = (const uint8_t*)image;
    if (elf_publish_areas(as, img, image_size, &hdr, load_bias,
                          validated_result.brk_base) < 0) {
        return -1;
    }

    // Iterate program headers
    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(img, image_size, &hdr, i, &ph) < 0) return -1;
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;

        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) return -1;
        uint64_t pte_flags = elf_flags_to_pte(ph.p_flags);
        const uint8_t* seg_data = img + (size_t)ph.p_offset;

        // Map each page in the segment
        for (uintptr_t va = range.page_start; va < range.page_end;
             va += MMU_PAGE_SIZE) {
            uintptr_t phys = pmm_alloc_user_page();
            if (phys == 0) {
                LOG_ERROR0("ELF: out of physical pages\n");
                elf_rollback(as, img, image_size, &hdr, load_bias, i, va,
                             validated_result.brk_base);
                return -1;
            }

            // Zero the page first (PMM pages have undefined contents)
            uint8_t* dst = physical_to_kernel(phys);
            for (size_t j = 0; j < MMU_PAGE_SIZE; j++) dst[j] = 0;

            // Copy segment data that falls within this page
            // Handles segments that don't start on page boundaries.
            // seg_data covers [seg_start, seg_start + p_filesz)
            // This page covers [va, va + PAGE_SIZE)
            uintptr_t seg_data_start = range.segment_start;
            uintptr_t seg_data_end = range.segment_start + (uintptr_t)ph.p_filesz;
            uintptr_t page_end_addr = va + MMU_PAGE_SIZE;

            uintptr_t copy_start = (va > seg_data_start) ? va : seg_data_start;
            uintptr_t copy_end = (page_end_addr < seg_data_end) ? page_end_addr : seg_data_end;

            if (copy_start < copy_end) {
                size_t dst_off = (size_t)(copy_start - va);
                size_t src_off = (size_t)(copy_start - range.segment_start);
                size_t copy_len = (size_t)(copy_end - copy_start);
                for (size_t j = 0; j < copy_len; j++) {
                    dst[dst_off + j] = seg_data[src_off + j];
                }
            }
            // BSS region (memsz > filesz) is already zeroed from the memset above

            if (mmu_map_page(as, va, phys, pte_flags) < 0) {
                LOG_ERROR0("ELF: failed to map page\n");
                pmm_free_page(phys);
                elf_rollback(as, img, image_size, &hdr, load_bias, i, va,
                             validated_result.brk_base);
                return -1;
            }
        }
    }

    *result = validated_result;
    return 0;
}

#ifndef NEVA_HOST_TEST
static int elf_vmo_segment_is_direct(const Elf64_Phdr* ph) {
    return (ph->p_flags & PF_W) == 0;
}

static int elf_vmo_segment_congruent(const Elf64_Phdr* ph) {
    return ph->p_memsz == 0
        || (((ph->p_offset | ph->p_vaddr) & (MMU_PAGE_SIZE - 1U)) == 0
            && ((ph->p_flags & PF_W) != 0 || ph->p_filesz == ph->p_memsz));
}

static void elf_vmo_unpublish_locked(AddressSpace* as, const uint8_t* metadata,
                                     size_t metadata_size,
                                     size_t image_size, const Elf64_Ehdr* hdr,
                                     uintptr_t load_bias, uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) continue;
        VmAreaKind kind = elf_vmo_segment_is_direct(&ph)
            ? VM_AREA_VM_OBJECT : VM_AREA_IMAGE;
        (void)vm_area_remove_owned(&as->vm.areas, range.page_start,
                                   range.page_end, kind,
                                   elf_segment_owner(i));
    }
    uintptr_t guard_start = brk_base + USER_DEFAULT_BRK_RESERVE;
    (void)vm_area_remove_owned(&as->vm.areas, guard_start,
                               guard_start + USER_PAGE_SIZE, VM_AREA_GUARD,
                               VM_OWNER_HEAP_GUARD);
}

static int elf_vmo_publish(AddressSpace* as, VmObject* object,
                           const uint8_t* metadata, size_t metadata_size,
                           size_t image_size, const Elf64_Ehdr* hdr,
                           uintptr_t load_bias, uintptr_t brk_base) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            goto fail;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0
            || !elf_vmo_segment_congruent(&ph)) {
            goto fail;
        }
        VmProt prot = elf_flags_to_vm_prot(ph.p_flags);
        VmAreaBacking* backing = NULL;
        if (elf_vmo_segment_is_direct(&ph)) {
            NevaObject* retained = object_acquire(&object->base);
            backing = vm_object_mapping_backing_create_owned((VmObject*)retained);
            if (!backing) {
                object_release(retained);
                goto fail;
            }
        }
        VmAreaSpec spec = {
            .start = range.page_start,
            .end = range.page_end,
            .prot = prot,
            .max_prot = prot,
            .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
            .attributes = VM_AREA_RESERVED,
            .kind = backing ? VM_AREA_VM_OBJECT : VM_AREA_IMAGE,
            .object = backing ? object : NULL,
            .backing_offset = backing ? ph.p_offset : 0,
            .accounting = backing,
            .owner_id = elf_segment_owner(i),
        };
        if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) {
            vm_area_backing_discard(backing);
            goto fail;
        }
    }

    uintptr_t guard_start = brk_base + USER_DEFAULT_BRK_RESERVE;
    VmAreaSpec guard = {
        .start = guard_start,
        .end = guard_start + USER_PAGE_SIZE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_NONE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_GUARD,
        .owner_id = VM_OWNER_HEAP_GUARD,
    };
    if (vm_area_insert(&as->vm.areas, &guard) != NEVA_STATUS_OK) goto fail;
    vm_address_unlock(&as->vm, irq_state);
    return 0;

fail:
    elf_vmo_unpublish_locked(as, metadata, metadata_size, image_size, hdr,
                             load_bias, brk_base);
    vm_address_unlock(&as->vm, irq_state);
    vm_area_backing_reap_deferred();
    return -1;
}

static int elf_vmo_copy_writable(AddressSpace* as, VmObject* object,
                                 const uint8_t* metadata,
                                 size_t metadata_size, size_t image_size,
                                 const Elf64_Ehdr* hdr, uintptr_t load_bias,
                                 uintptr_t brk_base,
                                 uint64_t expected_generation) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            return -1;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0
            || elf_vmo_segment_is_direct(&ph)) {
            continue;
        }
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) return -1;
        uintptr_t file_end = range.segment_start + (uintptr_t)ph.p_filesz;
        for (uintptr_t va = range.page_start; va < file_end;
             va += MMU_PAGE_SIZE) {
            uintptr_t source = 0;
            uint64_t generation = 0;
            uint64_t page_index = (ph.p_offset + va - range.segment_start)
                / MMU_PAGE_SIZE;
            if (vm_object_resident_acquire(object, page_index, &source,
                                           &generation) != NEVA_STATUS_OK) {
                goto fail;
            }
            if (generation != expected_generation) {
                (void)pmm_frame_release(source);
                goto fail;
            }
            uintptr_t destination = pmm_alloc_user_page();
            if (!destination) {
                (void)pmm_frame_release(source);
                goto fail;
            }
            uint8_t* dst = physical_to_kernel(destination);
            for (size_t offset = 0; offset < MMU_PAGE_SIZE; offset++) {
                dst[offset] = 0;
            }
            size_t length = file_end - va < MMU_PAGE_SIZE
                ? (size_t)(file_end - va) : MMU_PAGE_SIZE;
            copy_bytes(dst, physical_to_kernel(source), length);
            (void)pmm_frame_release(source);
            if (mmu_map_page(as, va, destination, PTE_USER_PRIVATE_RW) < 0) {
                pmm_free_page(destination);
                goto fail;
            }
        }
    }
    return 0;

fail:
    (void)brk_base;
    return -1;
}

static void elf_vmo_rollback(AddressSpace* as, const uint8_t* metadata,
                             size_t metadata_size, size_t image_size,
                             const Elf64_Ehdr* hdr, uintptr_t load_bias,
                             uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            break;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) break;
        for (uintptr_t va = range.page_start; va < range.page_end;
             va += MMU_PAGE_SIZE) {
            (void)mmu_unmap_page(as, va);
        }
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    elf_vmo_unpublish_locked(as, metadata, metadata_size, image_size, hdr,
                             load_bias, brk_base);
    vm_address_unlock(&as->vm, irq_state);
    vm_area_backing_reap_deferred();
}

int elf_load_vmo(AddressSpace* as, VmObject* object,
                 uintptr_t load_bias, ElfLoadResult* result) {
    if (!as || !object || !result) return -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    size_t image_size = (size_t)object->size_bytes;
    uint32_t flags = object->flags;
    VmProt max_prot = object->max_prot;
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);
    if ((flags & (VM_OBJECT_FLAG_PAGER_BACKED | VM_OBJECT_FLAG_EXECUTABLE))
            != (VM_OBJECT_FLAG_PAGER_BACKED | VM_OBJECT_FLAG_EXECUTABLE)
        || (max_prot & (VM_PROT_READ | VM_PROT_EXEC))
            != (VM_PROT_READ | VM_PROT_EXEC)
        || image_size < MMU_PAGE_SIZE) {
        return -1;
    }

    uintptr_t metadata_physical = 0;
    uint64_t metadata_generation = 0;
    if (vm_object_resident_acquire(object, 0, &metadata_physical,
                                   &metadata_generation) != NEVA_STATUS_OK) {
        return -1;
    }
    const uint8_t* metadata = physical_to_kernel(metadata_physical);
    Elf64_Ehdr hdr;
    ElfLoadResult validated_result;
    int status = elf_validate_image(metadata, MMU_PAGE_SIZE, image_size,
                                    load_bias, &hdr, &validated_result);
    if (status == 0) {
        for (uint16_t i = 0; i < hdr.e_phnum; i++) {
            Elf64_Phdr ph;
            ElfSegmentRange range;
            if (elf_read_program_header(metadata, MMU_PAGE_SIZE,
                                        &hdr, i, &ph) < 0
                || (ph.p_type == PT_LOAD
                    && (!elf_vmo_segment_congruent(&ph)
                        || elf_segment_range(
                               &ph, image_size, load_bias, &range) < 0
                        || (elf_vmo_segment_is_direct(&ph)
                            && (ph.p_offset > image_size
                                || range.page_end - range.page_start
                                    > image_size - ph.p_offset))))) {
                status = -1;
                break;
            }
        }
    }
    if (status == 0) {
        status = elf_vmo_publish(as, object, metadata, MMU_PAGE_SIZE,
                                 image_size, &hdr, load_bias,
                                 validated_result.brk_base);
    }
    if (status == 0) {
        status = elf_vmo_copy_writable(as, object, metadata, MMU_PAGE_SIZE,
                                       image_size, &hdr, load_bias,
                                       validated_result.brk_base,
                                       metadata_generation);
        if (status < 0) {
            elf_vmo_rollback(as, metadata, MMU_PAGE_SIZE, image_size,
                             &hdr, load_bias, validated_result.brk_base);
        }
    }
    if (status == 0) {
        irq_state = spinlock_acquire_irqsave(&object->lock);
        int stable = object->generation == metadata_generation
            && object->size_bytes == image_size;
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        if (!stable) {
            elf_vmo_rollback(as, metadata, MMU_PAGE_SIZE, image_size,
                             &hdr, load_bias, validated_result.brk_base);
            status = -1;
        }
    }
    (void)pmm_frame_release(metadata_physical);
    if (status < 0) return -1;
    *result = validated_result;
    return 0;
}
#else
int elf_load_vmo(AddressSpace* as, VmObject* object,
                 uintptr_t load_bias, ElfLoadResult* result) {
    (void)as;
    (void)object;
    (void)load_bias;
    (void)result;
    return -1;
}
#endif
