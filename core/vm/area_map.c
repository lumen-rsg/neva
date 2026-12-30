#include "vm_internal.h"

void vm_area_copy_spec(VmArea* area, const VmAreaSpec* spec) {
    area->start = spec->start;
    area->end = spec->end;
    area->backing_offset = spec->backing_offset;
    area->prot = spec->prot;
    area->max_prot = spec->max_prot;
    area->map_flags = spec->map_flags;
    area->attributes = spec->attributes;
    area->kind = spec->kind;
    area->object = spec->object;
    area->accounting = spec->accounting;
    area->owner_id = spec->owner_id;
}

void vm_area_copy(VmArea* destination, const VmArea* source) {
    destination->start = source->start;
    destination->end = source->end;
    destination->backing_offset = source->backing_offset;
    destination->prot = source->prot;
    destination->max_prot = source->max_prot;
    destination->map_flags = source->map_flags;
    destination->attributes = source->attributes;
    destination->kind = source->kind;
    destination->object = source->object;
    destination->accounting = source->accounting;
    destination->owner_id = source->owner_id;
}

VmAreaSpec vm_area_spec_from_area(const VmArea* area) {
    return (VmAreaSpec) {
        .start = area->start,
        .end = area->end,
        .backing_offset = area->backing_offset,
        .prot = area->prot,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags,
        .attributes = area->attributes,
        .kind = area->kind,
        .object = area->object,
        .accounting = area->accounting,
        .owner_id = area->owner_id,
    };
}

static int vm_area_semantics_match(const VmArea* area, const VmAreaSpec* spec) {
    return area->prot == spec->prot
        && area->max_prot == spec->max_prot
        && area->map_flags == spec->map_flags
        && area->attributes == spec->attributes
        && area->kind == spec->kind
        && area->object == spec->object
        && area->accounting == spec->accounting
        && area->owner_id == spec->owner_id;
}

static int vm_area_offset_contiguous(uint64_t offset, uintptr_t length,
                                     uint64_t next_offset, const void* object) {
    if (!object) return 1;
    return length <= UINT64_MAX - offset && offset + length == next_offset;
}

int vm_area_merges_before(const VmArea* area, const VmAreaSpec* spec) {
    return area && area->end == spec->start
        && vm_area_semantics_match(area, spec)
        && vm_area_offset_contiguous(area->backing_offset,
                                     area->end - area->start,
                                     spec->backing_offset, area->object);
}

int vm_area_merges_after(const VmAreaSpec* spec, const VmArea* area) {
    return area && spec->end == area->start
        && vm_area_semantics_match(area, spec)
        && vm_area_offset_contiguous(spec->backing_offset,
                                     spec->end - spec->start,
                                     area->backing_offset, area->object);
}

void vm_area_map_rebuild_index(VmAreaMap* map) {
    if (!map) return;
    if (map->area_count <= 8U || !map->head) {
        map->find_index_count = 0;
        return;
    }
    uint32_t stride = (map->area_count + VM_AREA_INDEX_SLOTS - 1U)
        / VM_AREA_INDEX_SLOTS;
    if (stride == 0U) stride = 1U;
    uint32_t index = 0;
    uint32_t count = 0;
    for (const VmArea* area = map->head;
         area && count < VM_AREA_INDEX_SLOTS; area = area->next, index++) {
        if ((index % stride) == 0U) {
            map->find_index[count++] = area;
        }
    }
    map->find_index_count = count;
}

void vm_area_map_init(VmAreaMap* map) {
    if (!map) return;
    map->head = NULL;
    map->find_index_count = 0;
    map->area_count = 0;
    map->quota = NULL;
    map->owner_state = NULL;
}

void vm_area_map_destroy(VmAreaMap* map) {
    if (!map) return;
    VmArea* area = map->head;
    while (area) {
        VmArea* next = area->next;
        if (map->quota) {
            vm_quota_area_release(map->quota, area, area->start, area->end);
        }
        vm_area_rmap_unlink(area);
        vm_area_release_backing(area);
        vm_area_node_release(area);
        area = next;
    }
    map->head = NULL;
    map->find_index_count = 0;
    map->area_count = 0;
}

NevaStatus vm_area_insert(VmAreaMap* map, const VmAreaSpec* spec) {
    if (!map || !vm_area_spec_valid(spec)) return NEVA_STATUS_INVALID_ARGUMENT;

    VmArea* previous = NULL;
    VmArea* next = map->head;
    while (next && next->start < spec->start) {
        previous = next;
        next = next->next;
    }
    if ((previous && previous->end > spec->start)
        || (next && next->start < spec->end)) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }

    int merge_previous = vm_area_merges_before(previous, spec);
    int merge_next = vm_area_merges_after(spec, next);
    VmArea* inserted = NULL;
    if (!merge_previous && !merge_next) {
        if (map->area_count >= VM_MAX_AREAS_PER_PROCESS) {
            return NEVA_STATUS_NO_MEMORY;
        }
        inserted = vm_area_node_acquire();
        if (!inserted) return NEVA_STATUS_NO_MEMORY;
    }
    if (map->quota) {
        NevaStatus quota_status = vm_quota_area_charge(map->quota, spec);
        if (quota_status != NEVA_STATUS_OK) {
            vm_area_node_release(inserted);
            return quota_status;
        }
    }
    if (inserted && spec->kind == VM_AREA_VM_OBJECT) {
        NevaStatus backing_status = vm_area_backing_acquire(
            (VmAreaBacking*)spec->accounting);
        if (backing_status != NEVA_STATUS_OK) {
            if (map->quota) {
                VmArea charged = { 0 };
                vm_area_copy_spec(&charged, spec);
                vm_quota_area_release(map->quota, &charged,
                                      charged.start, charged.end);
            }
            vm_area_node_release(inserted);
            return backing_status;
        }
    }
    if (merge_previous) {
        previous->end = spec->end;
        if (merge_next) {
            previous->end = next->end;
            previous->next = next->next;
            map->area_count--;
            vm_area_rmap_unlink(next);
            vm_area_release_backing(next);
            vm_area_node_release(next);
            vm_area_map_rebuild_index(map);
        }
        return NEVA_STATUS_OK;
    }
    if (merge_next) {
        next->start = spec->start;
        next->backing_offset = spec->backing_offset;
        return NEVA_STATUS_OK;
    }

    vm_area_copy_spec(inserted, spec);
    inserted->next = next;
    if (previous) previous->next = inserted;
    else map->head = inserted;
    map->area_count++;
    vm_area_rmap_link(map, inserted);
    vm_area_map_rebuild_index(map);
    return NEVA_STATUS_OK;
}

NevaStatus vm_area_grow_stack_down(VmAreaMap* map, uintptr_t target_page,
                                   uintptr_t min_stack_base,
                                   const VmArea** grown_area_out) {
    if (grown_area_out) *grown_area_out = NULL;
    if (!map || (target_page & (USER_PAGE_SIZE - 1)) != 0
        || (min_stack_base & (USER_PAGE_SIZE - 1)) != 0
        || min_stack_base < USER_MMAP_TOP + USER_PAGE_SIZE
        || target_page < min_stack_base
        || target_page >= USER_STACK_TOP) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    VmArea* prev_before_guard = NULL;
    VmArea* guard = NULL;
    VmArea* stack = NULL;
    VmArea* prev = NULL;
    for (VmArea* area = map->head; area; prev = area, area = area->next) {
        if (area->kind == VM_AREA_STACK
            && (area->attributes & VM_AREA_GROW_DOWN) != 0
            && target_page < area->start && target_page < area->end) {
            stack = area;
            if (prev && prev->kind == VM_AREA_GUARD
                && prev->owner_id == VM_OWNER_STACK_GUARD
                && prev->end == area->start) {
                guard = prev;
            } else {
                prev_before_guard = prev;
            }
            break;
        }
        prev_before_guard = prev;
    }
    if (!stack) return NEVA_STATUS_NOT_FOUND;

    uintptr_t new_guard_start = target_page - USER_PAGE_SIZE;
    if (guard) {
        // Find the VMA immediately preceding `guard` to verify no overlap.
        prev_before_guard = NULL;
        for (VmArea* area = map->head; area && area != guard; area = area->next) {
            prev_before_guard = area;
        }
    }
    if (prev_before_guard && prev_before_guard->end > new_guard_start) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }

    if (map->quota) {
        VmAreaSpec delta = vm_area_spec_from_area(stack);
        delta.start = target_page;
        delta.end = stack->start;
        NevaStatus quota_status = vm_quota_area_charge(map->quota, &delta);
        if (quota_status != NEVA_STATUS_OK) {
            return quota_status;
        }
    }

    if (guard) {
        guard->start = new_guard_start;
        guard->end = target_page;
    }
    stack->start = target_page;
    vm_area_map_rebuild_index(map);
    if (grown_area_out) *grown_area_out = stack;
    return NEVA_STATUS_OK;
}

static NevaStatus vm_area_remove_prepare_internal(
    VmAreaMap* map, uintptr_t start, uintptr_t end, int allow_reserved,
    VmAreaRemoval* removal) {
    if (!map || !removal || removal->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int split_required = 0;
    for (VmArea* area = map->head; area && area->start < end;
         area = area->next) {
        if (area->end <= start) continue;
        if (!allow_reserved && (area->attributes & VM_AREA_RESERVED) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (start > area->start && end < area->end) split_required = 1;
    }

    VmArea* split_node = NULL;
    if (split_required) {
        if (map->area_count >= VM_MAX_AREAS_PER_PROCESS) {
            return NEVA_STATUS_NO_MEMORY;
        }
        split_node = vm_area_node_acquire();
        if (!split_node) return NEVA_STATUS_NO_MEMORY;
        for (VmArea* area = map->head; area && area->start < end;
             area = area->next) {
            if (start <= area->start || end >= area->end) continue;
            vm_area_copy(split_node, area);
            VmAreaBacking* backing = vm_area_backing(area);
            if (backing
                && vm_area_backing_acquire(backing) != NEVA_STATUS_OK) {
                vm_area_node_release(split_node);
                return NEVA_STATUS_LIMIT_REACHED;
            }
            break;
        }
    }

    removal->map = map;
    removal->start = start;
    removal->end = end;
    removal->split_node = split_node;
    return NEVA_STATUS_OK;
}

NevaStatus vm_area_remove_prepare(VmAreaMap* map, uintptr_t start,
                                  uintptr_t end, VmAreaRemoval* removal) {
    return vm_area_remove_prepare_internal(map, start, end, 0, removal);
}

NevaStatus vm_area_remove_owned_prepare(VmAreaMap* map, uintptr_t start,
                                        uintptr_t end, VmAreaKind kind,
                                        uint64_t owner_id,
                                        VmAreaRemoval* removal) {
    if (!map || !removal || removal->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uintptr_t covered_end = start;
    for (const VmArea* area = map->head; area && covered_end < end;
         area = area->next) {
        if (area->end <= covered_end) continue;
        if (area->start > covered_end) return NEVA_STATUS_NOT_FOUND;
        if (area->kind != kind || area->owner_id != owner_id) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        covered_end = area->end < end ? area->end : end;
    }
    if (covered_end != end) return NEVA_STATUS_NOT_FOUND;
    return vm_area_remove_prepare_internal(map, start, end, 1, removal);
}

void vm_area_remove_commit(VmAreaRemoval* removal) {
    if (!removal || !removal->map) return;

    VmAreaMap* map = removal->map;
    uintptr_t start = removal->start;
    uintptr_t end = removal->end;
    VmArea* split_node = removal->split_node;

    VmArea* previous = NULL;
    VmArea* area = map->head;
    while (area && area->start < end) {
        if (area->end <= start) {
            previous = area;
            area = area->next;
            continue;
        }

        uintptr_t release_start = area->start > start ? area->start : start;
        uintptr_t release_end = area->end < end ? area->end : end;
        if (map->quota) {
            vm_quota_area_release(map->quota, area,
                                  release_start, release_end);
        }

        if (start <= area->start && end >= area->end) {
            VmArea* removed = area;
            area = area->next;
            if (previous) previous->next = area;
            else map->head = area;
            map->area_count--;
            vm_area_rmap_unlink(removed);
            vm_area_release_backing(removed);
            vm_area_node_release(removed);
            continue;
        }
        if (start <= area->start) {
            uintptr_t removed = end - area->start;
            area->start = end;
            area->backing_offset += removed;
            break;
        }
        if (end >= area->end) {
            area->end = start;
            previous = area;
            area = area->next;
            continue;
        }

        split_node->start = end;
        split_node->backing_offset += end - area->start;
        split_node->next = area->next;
        area->end = start;
        area->next = split_node;
        map->area_count++;
        vm_area_rmap_link(map, split_node);
        split_node = NULL;
        break;
    }

    vm_area_release_backing(split_node);
    vm_area_node_release(split_node);
    vm_area_map_rebuild_index(map);
    removal->map = NULL;
    removal->split_node = NULL;
}

void vm_area_remove_cancel(VmAreaRemoval* removal) {
    if (!removal || !removal->map) return;
    vm_area_release_backing(removal->split_node);
    vm_area_node_release(removal->split_node);
    removal->map = NULL;
    removal->split_node = NULL;
}

NevaStatus vm_area_remove(VmAreaMap* map, uintptr_t start, uintptr_t end) {
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_prepare(map, start, end, &removal);
    if (status == NEVA_STATUS_OK) vm_area_remove_commit(&removal);
    return status;
}

NevaStatus vm_area_remove_owned(VmAreaMap* map, uintptr_t start, uintptr_t end,
                                VmAreaKind kind, uint64_t owner_id) {
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_owned_prepare(
        map, start, end, kind, owner_id, &removal);
    if (status == NEVA_STATUS_OK) vm_area_remove_commit(&removal);
    return status;
}

NevaStatus vm_area_clone_inheritable(VmAreaMap* destination,
                                     const VmAreaMap* source) {
    if (!destination || !source || destination->head
        || destination->area_count != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    for (const VmArea* area = source->head; area; area = area->next) {
        if ((area->map_flags & VM_MAP_DONTFORK) != 0) continue;
        VmAreaSpec spec = vm_area_spec_from_area(area);
        NevaStatus status = vm_area_insert(destination, &spec);
        if (status != NEVA_STATUS_OK) {
            vm_area_map_destroy(destination);
            return status;
        }
    }
    return NEVA_STATUS_OK;
}

const VmArea* vm_area_find(const VmAreaMap* map, uintptr_t address) {
    if (!map || !map->head) return NULL;
    const VmArea* start = map->head;
    if (map->find_index_count > 0U) {
        if (address < map->find_index[0]->start) return NULL;
        uint32_t lo = 0U;
        uint32_t hi = map->find_index_count;
        while (lo + 1U < hi) {
            uint32_t mid = lo + (hi - lo) / 2U;
            if (map->find_index[mid]->start <= address) lo = mid;
            else hi = mid;
        }
        start = map->find_index[lo];
    }
    for (const VmArea* area = start; area; area = area->next) {
        if (address < area->start) return NULL;
        if (address < area->end) return area;
    }
    return NULL;
}

int vm_area_check_invariants(const VmAreaMap* map) {
    if (!map || map->area_count > VM_MAX_AREAS_PER_PROCESS
        || map->find_index_count > VM_AREA_INDEX_SLOTS) {
        return -1;
    }
    if (map->find_index_count > 0U) {
        if (!map->head || map->find_index[0] != map->head) return -1;
        for (uint32_t i = 1U; i < map->find_index_count; i++) {
            if (!map->find_index[i]
                || map->find_index[i]->start <= map->find_index[i - 1U]->start) {
                return -1;
            }
        }
    }
    uint32_t count = 0;
    uintptr_t previous_end = 0;
    for (const VmArea* area = map->head; area; area = area->next) {
        VmAreaSpec spec = vm_area_spec_from_area(area);
        if (!vm_area_spec_valid(&spec)
            || (count != 0 && area->start < previous_end)) {
            return -1;
        }
        previous_end = area->end;
        count++;
    }
    return count == map->area_count ? 0 : -1;
}
