#include "vm_internal.h"

static VmArea* vm_area_split_at(VmAreaMap* map, VmArea* area,
                                uintptr_t address, VmArea* right) {
    vm_area_copy(right, area);
    right->start = address;
    right->backing_offset += address - area->start;
    right->next = area->next;
    area->end = address;
    area->next = right;
    map->area_count++;
    vm_area_rmap_link(map, right);
    return right;
}

static void release_protect_split_nodes(VmArea* nodes) {
    while (nodes) {
        VmArea* next = nodes->next;
        vm_area_release_backing(nodes);
        vm_area_node_release(nodes);
        nodes = next;
    }
}

NevaStatus vm_area_protect_prepare(VmAreaMap* map, uintptr_t start,
                                   uintptr_t end, VmProt prot,
                                   VmAreaProtection* protection) {
    if (!map || !protection || protection->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0
        || !vm_prot_valid(prot)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uintptr_t covered_end = start;
    size_t splits = 0;
    VmAreaBacking* split_backings[2] = { NULL, NULL };
    uint64_t commit_pages = 0;
    for (const VmArea* area = map->head; area && covered_end < end;
         area = area->next) {
        if (area->end <= covered_end) continue;
        if (area->start > covered_end) return NEVA_STATUS_NOT_FOUND;
        if ((area->kind == VM_AREA_ANONYMOUS || area->kind == VM_AREA_VM_OBJECT)
            && (area->attributes & VM_AREA_RESERVED) == 0) {
            if (((uint32_t)prot & ~(uint32_t)area->max_prot) != 0
                || ((prot & VM_PROT_EXEC) != 0
                    && (area->map_flags & VM_MAP_PRIVATE) == 0)) {
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (area->kind == VM_AREA_ANONYMOUS
                && prot != VM_PROT_NONE
                && (area->attributes & VM_AREA_UNCOMMITTED) != 0) {
                uintptr_t slice_start = area->start > start ? area->start : start;
                uintptr_t slice_end = area->end < end ? area->end : end;
                commit_pages += (uint64_t)((slice_end - slice_start)
                                           / USER_PAGE_SIZE);
            }
        } else if (area->kind == VM_AREA_IMAGE
                   && (area->attributes & VM_AREA_RESERVED) != 0) {
            // Allow only one-way RELRO downgrade (RW -> R) on writable image
            // segments; max_prot stays unchanged to preserve quota accounting.
            if (prot != VM_PROT_READ || (area->prot & VM_PROT_WRITE) == 0) {
                return NEVA_STATUS_ACCESS_DENIED;
            }
        } else {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (covered_end == start && start > area->start) {
            split_backings[splits++] = vm_area_backing(area);
        }
        if (end < area->end) {
            split_backings[splits++] = vm_area_backing(area);
        }
        covered_end = area->end < end ? area->end : end;
    }
    if (covered_end != end) return NEVA_STATUS_NOT_FOUND;
    if (splits > VM_MAX_AREAS_PER_PROCESS - map->area_count) {
        return NEVA_STATUS_NO_MEMORY;
    }

    VmArea* nodes = NULL;
    VmArea* tail = NULL;
    for (size_t i = 0; i < splits; i++) {
        VmArea* node = vm_area_node_acquire();
        if (!node) {
            release_protect_split_nodes(nodes);
            return NEVA_STATUS_NO_MEMORY;
        }
        node->kind = split_backings[i] ? VM_AREA_VM_OBJECT : VM_AREA_ANONYMOUS;
        node->accounting = NULL;
        node->next = NULL;
        if (split_backings[i]) {
            NevaStatus bstatus = vm_area_backing_acquire(split_backings[i]);
            if (bstatus != NEVA_STATUS_OK) {
                vm_area_node_release(node);
                release_protect_split_nodes(nodes);
                return bstatus;
            }
            node->accounting = split_backings[i];
        }
        if (tail) tail->next = node;
        else nodes = node;
        tail = node;
    }

    if (commit_pages > 0 && map->quota != NULL) {
        NevaStatus commit_status = vm_quota_commit_acquire(
            map->quota, commit_pages);
        if (commit_status != NEVA_STATUS_OK) {
            release_protect_split_nodes(nodes);
            return commit_status;
        }
    }

    protection->map = map;
    protection->start = start;
    protection->end = end;
    protection->prot = prot;
    protection->split_nodes = nodes;
    protection->commit_pages = (map->quota != NULL) ? commit_pages : 0;
    return NEVA_STATUS_OK;
}

void vm_area_protect_commit(VmAreaProtection* protection) {
    if (!protection || !protection->map) return;
    VmAreaMap* map = protection->map;
    VmArea* area = map->head;
    while (area && area->end <= protection->start) area = area->next;

    if (area && protection->start > area->start) {
        VmArea* node = protection->split_nodes;
        protection->split_nodes = node->next;
        area = vm_area_split_at(map, area, protection->start, node);
    }
    while (area && area->start < protection->end) {
        if (protection->end < area->end) {
            VmArea* node = protection->split_nodes;
            protection->split_nodes = node->next;
            (void)vm_area_split_at(map, area, protection->end, node);
        }
        area->prot = protection->prot;
        if (protection->prot != VM_PROT_NONE) {
            area->attributes &= ~VM_AREA_UNCOMMITTED;
        }
        area = area->next;
    }

    // Coalesce only semantically identical neighbors. Distinct mmap calls keep
    // their owner identity and therefore remain separate.
    area = map->head;
    while (area && area->next) {
        VmAreaSpec next = vm_area_spec_from_area(area->next);
        if (vm_area_merges_before(area, &next)) {
            VmArea* merged = area->next;
            area->end = merged->end;
            area->next = merged->next;
            map->area_count--;
            vm_area_rmap_unlink(merged);
            vm_area_release_backing(merged);
            vm_area_node_release(merged);
        } else {
            area = area->next;
        }
    }

    release_protect_split_nodes(protection->split_nodes);
    protection->split_nodes = NULL;

    vm_area_map_rebuild_index(map);
    protection->commit_pages = 0;
    protection->map = NULL;
}

void vm_area_protect_cancel(VmAreaProtection* protection) {
    if (!protection || !protection->map) return;
    if (protection->commit_pages > 0 && protection->map->quota != NULL) {
        vm_quota_commit_release(protection->map->quota,
                                protection->commit_pages);
    }
    release_protect_split_nodes(protection->split_nodes);
    protection->split_nodes = NULL;
    protection->commit_pages = 0;
    protection->map = NULL;
}
