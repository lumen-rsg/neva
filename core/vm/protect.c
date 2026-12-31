#include "vm_internal.h"

static VmArea* vm_area_split_at(VmAreaMap* map, VmArea* area,
                                uintptr_t address, VmArea* right) {
    vm_area_copy(right, area);
    right->start = address;
    right->backing_offset += address - area->start;
    right->prev = area;
    right->next = area->next;
    if (area->next) area->next->prev = right;
    else map->tail = right;
    area->end = address;
    area->next = right;
    if ((right->attributes & VM_AREA_UNCOMMITTED) != 0) {
        map->uncommitted_count++;
    }
    map->area_count++;
    map->find_index_count = map->area_count;
    vm_area_rb_insert(map, right);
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
    for (const VmArea* area = vm_area_lower_bound(map, start);
         area && covered_end < end; area = area->next) {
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
    VmArea* area = vm_area_lower_bound_mut(map, protection->start);

    if (area && protection->start > area->start) {
        VmArea* node = protection->split_nodes;
        protection->split_nodes = node->next;
        area = vm_area_split_at(map, area, protection->start, node);
    }
    VmArea* first_modified = area;
    VmArea* last_modified = NULL;
    while (area && area->start < protection->end) {
        if (protection->end < area->end) {
            VmArea* node = protection->split_nodes;
            protection->split_nodes = node->next;
            (void)vm_area_split_at(map, area, protection->end, node);
        }
        area->prot = protection->prot;
        if (protection->prot != VM_PROT_NONE
            && (area->attributes & VM_AREA_UNCOMMITTED) != 0) {
            area->attributes &= ~VM_AREA_UNCOMMITTED;
            if (map->uncommitted_count > 0U) map->uncommitted_count--;
        }
        last_modified = area;
        area = area->next;
    }

    // Coalesce only semantically identical neighbors across the modified span
    // (including its immediate predecessor and successor boundaries) in O(K).
    VmArea* scan = (first_modified && first_modified->prev)
        ? first_modified->prev : first_modified;
    VmArea* stop = last_modified ? last_modified->next : NULL;
    while (scan && scan->next) {
        if (stop && scan == stop) break;
        VmArea* merged = scan->next;
        VmAreaSpec next_spec = vm_area_spec_from_area(merged);
        if (vm_area_merges_before(scan, &next_spec)) {
            if (merged == stop) stop = merged->next;
            scan->end = merged->end;
            if (merged->prev) merged->prev->next = merged->next;
            else map->head = merged->next;
            if (merged->next) merged->next->prev = merged->prev;
            else map->tail = merged->prev;
            if (map->stack_area == merged) map->stack_area = scan;
            if ((merged->attributes & VM_AREA_UNCOMMITTED) != 0
                && map->uncommitted_count > 0U) {
                map->uncommitted_count--;
            }
            VmArea* succ = merged->next;
            vm_area_rb_erase(map, merged);
            if (succ) vm_area_rb_recompute_gap(succ);
            merged->prev = NULL;
            merged->next = NULL;
            map->area_count--;
            map->find_index_count = map->area_count;
            vm_area_rmap_unlink(merged);
            vm_area_release_backing(merged);
            vm_area_node_release(merged);
        } else {
            scan = scan->next;
        }
    }

    release_protect_split_nodes(protection->split_nodes);
    protection->split_nodes = NULL;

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
