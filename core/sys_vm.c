#include "sys_vm.h"

#include "mmu.h"
#include "pmm.h"
#include "vm.h"

static void zero_page(uintptr_t physical) {
    uint64_t* words = (uint64_t*)physical;
    for (size_t i = 0; i < USER_PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
}

static uint64_t anonymous_pte_flags(VmProt prot) {
    return (prot & VM_PROT_WRITE) != 0
        ? PTE_USER_PRIVATE_RW : PTE_USER_PRIVATE_RO;
}

int64_t sys_vm_mmap(NevaThread* current, uintptr_t hint, size_t length,
                    VmProt prot, uint32_t map_flags, uint32_t object_handle,
                    uint64_t offset) {
    uintptr_t rounded_length = 0;
    NevaStatus status = vm_mmap_validate(length, prot, map_flags,
                                         object_handle, offset,
                                         &rounded_length);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t start = 0;
    status = vm_mmap_select_range(&as->vm.areas, hint, rounded_length,
                                  map_flags, &start);
    if (status != NEVA_STATUS_OK) goto out;

    VmAreaSpec area = {
        .start = start,
        .end = start + rounded_length,
        .prot = prot,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = map_flags,
        .kind = VM_AREA_ANONYMOUS,
        // Separate calls retain distinct rollback and future unmap identity.
        .owner_id = start,
    };
    status = vm_area_insert(&as->vm.areas, &area);
    if (status != NEVA_STATUS_OK) goto out;

    uintptr_t mapped_end = start;
    for (uintptr_t va = start; va < area.end; va += USER_PAGE_SIZE) {
        uintptr_t physical = pmm_alloc_page();
        if (physical == 0) {
            status = NEVA_STATUS_NO_MEMORY;
            goto rollback;
        }
        zero_page(physical);
        if (mmu_map_page(as, va, physical, anonymous_pte_flags(prot)) < 0) {
            pmm_free_page(physical);
            status = NEVA_STATUS_NO_MEMORY;
            goto rollback;
        }
        mapped_end = va + USER_PAGE_SIZE;
    }

    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return (int64_t)start;

rollback:
    for (uintptr_t va = start; va < mapped_end; va += USER_PAGE_SIZE) {
        (void)mmu_unmap_page(as, va);
    }
    (void)vm_area_remove(&as->vm.areas, start, area.end);
    mmu_prune_empty_user_tables(as, start, area.end);

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return status;
}

NevaStatus sys_vm_munmap(NevaThread* current, uintptr_t address, size_t length) {
    uintptr_t end = 0;
    NevaStatus status = vm_mmap_arena_range(address, length, &end);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    VmAreaRemoval removal = { 0 };
    status = vm_area_remove_prepare(&as->vm.areas, address, end, &removal);
    if (status != NEVA_STATUS_OK) goto out;

    // Preparation makes both the following PTE release and metadata commit
    // non-failing. Iterate only published areas so large holes remain cheap.
    for (const VmArea* area = as->vm.areas.head;
         area && area->start < end; area = area->next) {
        if (area->end <= address) continue;
        uintptr_t unmap_start = area->start > address ? area->start : address;
        uintptr_t unmap_end = area->end < end ? area->end : end;
        for (uintptr_t va = unmap_start; va < unmap_end;
             va += USER_PAGE_SIZE) {
            (void)mmu_unmap_page(as, va);
        }
    }
    vm_area_remove_commit(&removal);
    mmu_prune_empty_user_tables(as, address, end);

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return status;
}

NevaStatus sys_vm_mprotect(NevaThread* current, uintptr_t address,
                           size_t length, VmProt prot) {
    (void)current;
    (void)address;
    (void)length;
    (void)prot;
    return NEVA_STATUS_NOT_SUPPORTED;
}

uint64_t sys_vm_sbrk(NevaThread* current, int64_t increment) {
    if (!current) return UINT64_MAX;
    uintptr_t old_brk = current->brk_base;
    if (increment <= 0 || !current->address_space) return old_brk;

    AddressSpace* as = current->address_space;
    uintptr_t amount = (uintptr_t)increment;
    if (old_brk > current->brk_limit
        || amount > current->brk_limit - old_brk
        || vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        return UINT64_MAX;
    }

    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t new_brk = old_brk + amount;
    uintptr_t start = (old_brk + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    uintptr_t end = (new_brk + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    if (start < end) {
        VmAreaSpec heap = {
            .start = start,
            .end = end,
            .prot = VM_PROT_READ | VM_PROT_WRITE,
            .max_prot = VM_PROT_READ | VM_PROT_WRITE,
            .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
            .attributes = VM_AREA_RESERVED,
            .kind = VM_AREA_HEAP,
            .owner_id = VM_OWNER_HEAP,
        };
        if (vm_area_insert(&as->vm.areas, &heap) != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return UINT64_MAX;
        }
    }

    uintptr_t mapped_end = start;
    for (uintptr_t va = start; va < end; va += USER_PAGE_SIZE) {
        uintptr_t physical = pmm_alloc_page();
        if (physical == 0) goto rollback;
        if (mmu_map_page(as, va, physical, PTE_USER_PRIVATE_RW) < 0) {
            pmm_free_page(physical);
            goto rollback;
        }
        mapped_end = va + USER_PAGE_SIZE;
    }
    current->brk_base = new_brk;
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return old_brk;

rollback:
    for (uintptr_t va = start; va < mapped_end; va += USER_PAGE_SIZE) {
        (void)mmu_unmap_page(as, va);
    }
    if (start < end) {
        (void)vm_area_remove_owned(&as->vm.areas, start, end,
                                   VM_AREA_HEAP, VM_OWNER_HEAP);
    }
    mmu_prune_empty_user_tables(as, start, end);
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return UINT64_MAX;
}
