#include "elf_internal.h"

#include "handle.h"
#include "physical_access.h"
#include "pmm.h"
#include "vm_object.h"

#ifndef NEVA_HOST_TEST
static int elf_vmo_segment_is_direct(const ElfNative_Phdr* ph) {
    return (ph->p_flags & PF_W) == 0;
}

static int elf_vmo_segment_congruent(const ElfNative_Phdr* ph) {
    return ph->p_memsz == 0
        || (((ph->p_offset ^ ph->p_vaddr) & (MMU_PAGE_SIZE - 1U)) == 0
            && ((ph->p_flags & PF_W) != 0 || ph->p_filesz == ph->p_memsz));
}

static void elf_vmo_unpublish_locked(AddressSpace* as, const uint8_t* metadata,
                                     size_t metadata_size, size_t image_size,
                                     const ElfNative_Ehdr* hdr, uintptr_t load_bias,
                                     uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) {
            continue;
        }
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
                           size_t image_size, const ElfNative_Ehdr* hdr,
                           uintptr_t load_bias, uintptr_t brk_base) {
    // Share one VmAreaBacking across all direct read-only VMO segments.
    VmAreaBacking* shared_backing = NULL;
    int shared_backing_attached = 0;
    uint64_t irq_state = vm_address_lock(&as->vm);
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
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
        uint64_t file_page_offset = 0;
        if (elf_vmo_segment_is_direct(&ph)) {
            file_page_offset = ph.p_offset & ~(uint64_t)(MMU_PAGE_SIZE - 1U);
            if (!shared_backing) {
                NevaObject* retained = object_acquire(&object->base);
                shared_backing = vm_object_mapping_backing_create_owned(
                    (VmObject*)retained);
                if (!shared_backing) {
                    object_release(retained);
                    goto fail;
                }
            }
            backing = shared_backing;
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
            .backing_offset = backing ? file_page_offset : 0,
            .accounting = backing,
            .owner_id = elf_segment_owner(i),
        };
        if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) {
            goto fail;
        }
        if (backing) shared_backing_attached = 1;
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
    if (shared_backing && !shared_backing_attached) {
        vm_area_backing_discard(shared_backing);
    }
    vm_area_backing_reap_deferred();
    return -1;
}

static int elf_vmo_copy_writable(AddressSpace* as, VmObject* object,
                                 const uint8_t* metadata,
                                 size_t metadata_size, size_t image_size,
                                 const ElfNative_Ehdr* hdr, uintptr_t load_bias,
                                 uintptr_t brk_base,
                                 uint64_t expected_generation) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(metadata, metadata_size, hdr, i, &ph) < 0) {
            return -1;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0 || ph.p_filesz == 0
            || elf_vmo_segment_is_direct(&ph)) {
            continue;
        }
        ElfSegmentRange range;
        if (elf_segment_range(&ph, image_size, load_bias, &range) < 0) {
            return -1;
        }
        uint64_t file_page_base = ph.p_offset
            & ~(uint64_t)(MMU_PAGE_SIZE - 1U);
        uintptr_t file_end = range.segment_start + (uintptr_t)ph.p_filesz;
        for (uintptr_t va = range.page_start; va < file_end;
             va += MMU_PAGE_SIZE) {
            uintptr_t source = 0;
            uint64_t generation = 0;
            uint64_t page_index = (file_page_base
                                   + (uint64_t)(va - range.page_start))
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
            uintptr_t copy_start = va > range.segment_start
                ? va : range.segment_start;
            uintptr_t page_limit = va + MMU_PAGE_SIZE;
            uintptr_t copy_end = page_limit < file_end ? page_limit : file_end;
            if (copy_start < copy_end) {
                size_t page_off = (size_t)(copy_start - va);
                size_t copy_len = (size_t)(copy_end - copy_start);
                if (page_off > 0) elf_zero_bytes(dst, page_off);
                const uint8_t* src =
                    (const uint8_t*)physical_to_kernel(source);
                elf_copy_bytes(dst + page_off, src + page_off, copy_len);
                size_t tail_off = page_off + copy_len;
                if (tail_off < MMU_PAGE_SIZE) {
                    elf_zero_bytes(dst + tail_off, MMU_PAGE_SIZE - tail_off);
                }
            } else {
                elf_zero_bytes(dst, MMU_PAGE_SIZE);
            }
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
                             const ElfNative_Ehdr* hdr, uintptr_t load_bias,
                             uintptr_t brk_base) {
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        ElfNative_Phdr ph;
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
    ElfNative_Ehdr hdr;
    ElfLoadResult validated_result;
    int status = elf_validate_image(metadata, MMU_PAGE_SIZE, image_size,
                                    load_bias, &hdr, &validated_result);
    uintptr_t effective_bias = validated_result.load_bias;
    if (status == 0) {
        for (uint16_t i = 0; i < hdr.e_phnum; i++) {
            ElfNative_Phdr ph;
            ElfSegmentRange range;
            if (elf_read_program_header(metadata, MMU_PAGE_SIZE,
                                        &hdr, i, &ph) < 0
                || (ph.p_type == PT_LOAD
                    && (!elf_vmo_segment_congruent(&ph)
                        || elf_segment_range(
                               &ph, image_size, effective_bias, &range) < 0
                        || (elf_vmo_segment_is_direct(&ph)
                            && ((ph.p_offset & ~(uint64_t)(MMU_PAGE_SIZE - 1U))
                                    > image_size
                                || range.page_end - range.page_start
                                    > image_size
                                        - (ph.p_offset
                                           & ~(uint64_t)(MMU_PAGE_SIZE - 1U))))))) {
                status = -1;
                break;
            }
        }
    }
    if (status == 0) {
        status = elf_vmo_publish(as, object, metadata, MMU_PAGE_SIZE,
                                 image_size, &hdr, effective_bias,
                                 validated_result.brk_base);
    }
    if (status == 0) {
        status = elf_vmo_copy_writable(as, object, metadata, MMU_PAGE_SIZE,
                                       image_size, &hdr, effective_bias,
                                       validated_result.brk_base,
                                       metadata_generation);
        if (status < 0) {
            elf_vmo_rollback(as, metadata, MMU_PAGE_SIZE, image_size,
                             &hdr, effective_bias, validated_result.brk_base);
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
                             &hdr, effective_bias, validated_result.brk_base);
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
