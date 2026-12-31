#include "elf_internal.h"

#include "debug.h"
#include "physical_access.h"
#include "pmm.h"

static void elf_unpublish_areas_locked(AddressSpace* as, const uint8_t* image,
                                       size_t image_size, const ElfNative_Ehdr* hdr,
                                       uintptr_t load_bias,
                                       uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(image, image_size, hdr, i, &ph) < 0) {
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) {
            continue;
        }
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
                             size_t image_size, const ElfNative_Ehdr* hdr,
                             uintptr_t load_bias, uintptr_t brk_base) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(image, image_size, hdr, i, &ph) < 0) {
            goto fail;
        }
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
                         size_t image_size, const ElfNative_Ehdr* hdr,
                         uintptr_t load_bias, uint16_t current_segment,
                         uintptr_t current_end, uintptr_t brk_base) {
    for (uint16_t i = 0; i <= current_segment; i++) {
        ElfNative_Phdr ph;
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
    ElfNative_Ehdr hdr;
    ElfLoadResult validated_result;
    if (elf_validate_image(image, image_size, image_size, load_bias, &hdr,
                           &validated_result) < 0) {
        return -1;
    }

    uintptr_t effective_bias = validated_result.load_bias;
    const uint8_t* img = (const uint8_t*)image;
    if (elf_publish_areas(as, img, image_size, &hdr, effective_bias,
                          validated_result.brk_base) < 0) {
        return -1;
    }

    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(img, image_size, &hdr, i, &ph) < 0) {
            return -1;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;

        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, effective_bias, &range) < 0) {
            return -1;
        }
        uint64_t pte_flags = elf_flags_to_pte(ph.p_flags);
        const uint8_t* seg_data = img + (size_t)ph.p_offset;
        uintptr_t seg_data_start = range.segment_start;
        uintptr_t seg_data_end = range.segment_start + (uintptr_t)ph.p_filesz;
        // Writable pure .bss tail pages are left demand-zero (VM_AREA_IMAGE
        // with PF_W is lazy-private in vm_fault), matching elf_load_vmo.
        uintptr_t map_end = range.page_end;
        if ((ph.p_flags & PF_W) != 0) {
            uintptr_t data_page_end = (seg_data_end + MMU_PAGE_SIZE - 1U)
                & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
            if (data_page_end < map_end) map_end = data_page_end;
        }

        for (uintptr_t va = range.page_start; va < map_end;
             va += MMU_PAGE_SIZE) {
            uintptr_t phys = pmm_alloc_user_page();
            if (phys == 0) {
                LOG_ERROR0("ELF: out of physical pages\n");
                elf_rollback(as, img, image_size, &hdr, effective_bias, i, va,
                             validated_result.brk_base);
                return -1;
            }

            uint8_t* dst = physical_to_kernel(phys);
            uintptr_t page_end_addr = va + MMU_PAGE_SIZE;

            uintptr_t copy_start = (va > seg_data_start) ? va : seg_data_start;
            uintptr_t copy_end = (page_end_addr < seg_data_end)
                ? page_end_addr : seg_data_end;

            if (copy_start < copy_end) {
                size_t dst_off = (size_t)(copy_start - va);
                size_t src_off = (size_t)(copy_start - range.segment_start);
                size_t copy_len = (size_t)(copy_end - copy_start);
                if (dst_off > 0) elf_zero_bytes(dst, dst_off);
                elf_copy_bytes(dst + dst_off, seg_data + src_off, copy_len);
                size_t tail_off = dst_off + copy_len;
                if (tail_off < MMU_PAGE_SIZE) {
                    elf_zero_bytes(dst + tail_off, MMU_PAGE_SIZE - tail_off);
                }
            } else {
                elf_zero_bytes(dst, MMU_PAGE_SIZE);
            }

#ifndef NEVA_HOST_TEST
            if ((ph.p_flags & PF_X) != 0) {
                mmu_sync_instruction_page(phys);
            }
#endif
            if (mmu_map_page(as, va, phys, pte_flags) < 0) {
                LOG_ERROR0("ELF: failed to map page\n");
                pmm_free_page(phys);
                elf_rollback(as, img, image_size, &hdr, effective_bias, i, va,
                             validated_result.brk_base);
                return -1;
            }
        }
    }

    *result = validated_result;
    return 0;
}
