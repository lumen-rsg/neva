#include "vm_internal.h"

#define VM_RB_BLACK 0U
#define VM_RB_RED   1U

static inline int rb_is_red(const VmArea* node) {
    return node != NULL && node->rb_color == VM_RB_RED;
}

static inline uintptr_t area_own_gap(const VmArea* area) {
    uintptr_t prev_end = area->prev ? area->prev->end : 0U;
    return area->start >= prev_end ? area->start - prev_end : 0U;
}

static inline void rb_recompute_one(VmArea* node) {
    uintptr_t gap = area_own_gap(node);
    if (node->rb_left && node->rb_left->rb_subtree_gap > gap) {
        gap = node->rb_left->rb_subtree_gap;
    }
    if (node->rb_right && node->rb_right->rb_subtree_gap > gap) {
        gap = node->rb_right->rb_subtree_gap;
    }
    node->rb_subtree_gap = gap;
}

void vm_area_rb_recompute_gap(VmArea* node) {
    while (node) {
        rb_recompute_one(node);
        node = node->rb_parent;
    }
}

static void rb_rotate_left(VmAreaMap* map, VmArea* x) {
    VmArea* y = x->rb_right;
    x->rb_right = y->rb_left;
    if (y->rb_left) y->rb_left->rb_parent = x;
    y->rb_parent = x->rb_parent;
    if (!x->rb_parent) map->rb_root = y;
    else if (x == x->rb_parent->rb_left) x->rb_parent->rb_left = y;
    else x->rb_parent->rb_right = y;
    y->rb_left = x;
    x->rb_parent = y;
    rb_recompute_one(x);
    rb_recompute_one(y);
}

static void rb_rotate_right(VmAreaMap* map, VmArea* y) {
    VmArea* x = y->rb_left;
    y->rb_left = x->rb_right;
    if (x->rb_right) x->rb_right->rb_parent = y;
    x->rb_parent = y->rb_parent;
    if (!y->rb_parent) map->rb_root = x;
    else if (y == y->rb_parent->rb_left) y->rb_parent->rb_left = x;
    else y->rb_parent->rb_right = x;
    x->rb_right = y;
    y->rb_parent = x;
    rb_recompute_one(y);
    rb_recompute_one(x);
}

static void rb_insert_fixup(VmAreaMap* map, VmArea* z) {
    while (z->rb_parent && z->rb_parent->rb_color == VM_RB_RED) {
        VmArea* parent = z->rb_parent;
        VmArea* grand = parent->rb_parent;
        if (parent == grand->rb_left) {
            VmArea* uncle = grand->rb_right;
            if (rb_is_red(uncle)) {
                parent->rb_color = VM_RB_BLACK;
                uncle->rb_color = VM_RB_BLACK;
                grand->rb_color = VM_RB_RED;
                z = grand;
            } else {
                if (z == parent->rb_right) {
                    z = parent;
                    rb_rotate_left(map, z);
                    parent = z->rb_parent;
                    grand = parent->rb_parent;
                }
                parent->rb_color = VM_RB_BLACK;
                grand->rb_color = VM_RB_RED;
                rb_rotate_right(map, grand);
            }
        } else {
            VmArea* uncle = grand->rb_left;
            if (rb_is_red(uncle)) {
                parent->rb_color = VM_RB_BLACK;
                uncle->rb_color = VM_RB_BLACK;
                grand->rb_color = VM_RB_RED;
                z = grand;
            } else {
                if (z == parent->rb_left) {
                    z = parent;
                    rb_rotate_right(map, z);
                    parent = z->rb_parent;
                    grand = parent->rb_parent;
                }
                parent->rb_color = VM_RB_BLACK;
                grand->rb_color = VM_RB_RED;
                rb_rotate_left(map, grand);
            }
        }
    }
    if (map->rb_root) map->rb_root->rb_color = VM_RB_BLACK;
}

void vm_area_rb_insert(VmAreaMap* map, VmArea* node) {
    VmArea* parent = NULL;
    VmArea* cur = map->rb_root;
    while (cur) {
        parent = cur;
        if (node->start < cur->start) cur = cur->rb_left;
        else cur = cur->rb_right;
    }
    node->rb_parent = parent;
    node->rb_left = NULL;
    node->rb_right = NULL;
    node->rb_color = VM_RB_RED;
    if (!parent) map->rb_root = node;
    else if (node->start < parent->start) parent->rb_left = node;
    else parent->rb_right = node;

    vm_area_rb_recompute_gap(node);
    rb_insert_fixup(map, node);
    if (node->next) vm_area_rb_recompute_gap(node->next);
}

static void rb_transplant(VmAreaMap* map, VmArea* u, VmArea* v) {
    if (!u->rb_parent) map->rb_root = v;
    else if (u == u->rb_parent->rb_left) u->rb_parent->rb_left = v;
    else u->rb_parent->rb_right = v;
    if (v) v->rb_parent = u->rb_parent;
}

static void rb_erase_fixup(VmAreaMap* map, VmArea* x, VmArea* x_parent) {
    while (x != map->rb_root && !rb_is_red(x)) {
        if (x == x_parent->rb_left) {
            VmArea* w = x_parent->rb_right;
            if (rb_is_red(w)) {
                w->rb_color = VM_RB_BLACK;
                x_parent->rb_color = VM_RB_RED;
                rb_rotate_left(map, x_parent);
                w = x_parent->rb_right;
            }
            if (!rb_is_red(w->rb_left) && !rb_is_red(w->rb_right)) {
                w->rb_color = VM_RB_RED;
                x = x_parent;
                x_parent = x->rb_parent;
            } else {
                if (!rb_is_red(w->rb_right)) {
                    if (w->rb_left) w->rb_left->rb_color = VM_RB_BLACK;
                    w->rb_color = VM_RB_RED;
                    rb_rotate_right(map, w);
                    w = x_parent->rb_right;
                }
                w->rb_color = x_parent->rb_color;
                x_parent->rb_color = VM_RB_BLACK;
                if (w->rb_right) w->rb_right->rb_color = VM_RB_BLACK;
                rb_rotate_left(map, x_parent);
                x = map->rb_root;
                x_parent = NULL;
            }
        } else {
            VmArea* w = x_parent->rb_left;
            if (rb_is_red(w)) {
                w->rb_color = VM_RB_BLACK;
                x_parent->rb_color = VM_RB_RED;
                rb_rotate_right(map, x_parent);
                w = x_parent->rb_left;
            }
            if (!rb_is_red(w->rb_right) && !rb_is_red(w->rb_left)) {
                w->rb_color = VM_RB_RED;
                x = x_parent;
                x_parent = x->rb_parent;
            } else {
                if (!rb_is_red(w->rb_left)) {
                    if (w->rb_right) w->rb_right->rb_color = VM_RB_BLACK;
                    w->rb_color = VM_RB_RED;
                    rb_rotate_left(map, w);
                    w = x_parent->rb_left;
                }
                w->rb_color = x_parent->rb_color;
                x_parent->rb_color = VM_RB_BLACK;
                if (w->rb_left) w->rb_left->rb_color = VM_RB_BLACK;
                rb_rotate_right(map, x_parent);
                x = map->rb_root;
                x_parent = NULL;
            }
        }
    }
    if (x) x->rb_color = VM_RB_BLACK;
}

void vm_area_rb_erase(VmAreaMap* map, VmArea* z) {
    VmArea* y = z;
    uint8_t y_orig_color = y->rb_color;
    VmArea* x = NULL;
    VmArea* x_parent = NULL;

    if (!z->rb_left) {
        x = z->rb_right;
        x_parent = z->rb_parent;
        rb_transplant(map, z, z->rb_right);
    } else if (!z->rb_right) {
        x = z->rb_left;
        x_parent = z->rb_parent;
        rb_transplant(map, z, z->rb_left);
    } else {
        y = z->rb_right;
        while (y->rb_left) y = y->rb_left;
        y_orig_color = y->rb_color;
        x = y->rb_right;
        if (y->rb_parent == z) {
            x_parent = y;
        } else {
            x_parent = y->rb_parent;
            rb_transplant(map, y, y->rb_right);
            y->rb_right = z->rb_right;
            y->rb_right->rb_parent = y;
        }
        rb_transplant(map, z, y);
        y->rb_left = z->rb_left;
        y->rb_left->rb_parent = y;
        y->rb_color = z->rb_color;
    }

    z->rb_parent = NULL;
    z->rb_left = NULL;
    z->rb_right = NULL;
    z->rb_subtree_gap = 0;

    vm_area_rb_recompute_gap(x_parent);
    if (y != z) vm_area_rb_recompute_gap(y);

    if (y_orig_color == VM_RB_BLACK) {
        rb_erase_fixup(map, x, x_parent);
    }
}

static void list_unlink(VmAreaMap* map, VmArea* node) {
    if (node->prev) node->prev->next = node->next;
    else map->head = node->next;
    if (node->next) node->next->prev = node->prev;
    else map->tail = node->prev;
    if (map->stack_area == node) map->stack_area = NULL;
    if ((node->attributes & VM_AREA_UNCOMMITTED) != 0
        && map->uncommitted_count > 0U) {
        map->uncommitted_count--;
    }
}

static void remove_node_from_map(VmAreaMap* map, VmArea* node) {
    VmArea* succ = node->next;
    list_unlink(map, node);
    vm_area_rb_erase(map, node);
    if (succ) vm_area_rb_recompute_gap(succ);
    node->prev = NULL;
    node->next = NULL;
    map->area_count--;
    map->find_index_count = map->area_count;
}

static VmArea* rb_build_sorted(VmArea** cursor, uint32_t count,
                               uint32_t depth, uint32_t red_depth,
                               VmArea* parent) {
    if (count == 0U) return NULL;
    uint32_t left_count = count / 2U;
    uint32_t right_count = count - 1U - left_count;

    VmArea* left = rb_build_sorted(cursor, left_count, depth + 1U,
                                   red_depth, NULL);
    VmArea* node = *cursor;
    *cursor = node->next;
    VmArea* right = rb_build_sorted(cursor, right_count, depth + 1U,
                                    red_depth, node);

    node->rb_parent = parent;
    node->rb_left = left;
    node->rb_right = right;
    if (left) left->rb_parent = node;
    if (right) right->rb_parent = node;
    node->rb_color = (depth == red_depth) ? VM_RB_RED : VM_RB_BLACK;
    rb_recompute_one(node);
    return node;
}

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

void vm_area_map_init(VmAreaMap* map) {
    if (!map) return;
    map->head = NULL;
    map->tail = NULL;
    map->rb_root = NULL;
    map->stack_area = NULL;
    map->find_index_count = 0;
    map->area_count = 0;
    map->uncommitted_count = 0;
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
    map->tail = NULL;
    map->rb_root = NULL;
    map->stack_area = NULL;
    map->find_index_count = 0;
    map->area_count = 0;
    map->uncommitted_count = 0;
}

const VmArea* vm_area_lower_bound(const VmAreaMap* map, uintptr_t address) {
    if (!map) return NULL;
    const VmArea* node = map->rb_root;
    const VmArea* result = NULL;
    while (node) {
        if (node->end > address) {
            result = node;
            node = node->rb_left;
        } else {
            node = node->rb_right;
        }
    }
    return result;
}

VmArea* vm_area_lower_bound_mut(VmAreaMap* map, uintptr_t address) {
    return (VmArea*)vm_area_lower_bound(map, address);
}

NevaStatus vm_area_insert(VmAreaMap* map, const VmAreaSpec* spec) {
    if (!map || !vm_area_spec_valid(spec)) return NEVA_STATUS_INVALID_ARGUMENT;

    // O(log V) lookup of the first VMA with start >= spec->start.
    VmArea* cur = map->rb_root;
    VmArea* next = NULL;
    while (cur) {
        if (cur->start >= spec->start) {
            next = cur;
            cur = cur->rb_left;
        } else {
            cur = cur->rb_right;
        }
    }
    VmArea* previous = next ? next->prev : map->tail;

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
            remove_node_from_map(map, next);
            vm_area_rmap_unlink(next);
            vm_area_release_backing(next);
            vm_area_node_release(next);
        } else if (previous->next) {
            vm_area_rb_recompute_gap(previous->next);
        }
        return NEVA_STATUS_OK;
    }
    if (merge_next) {
        next->start = spec->start;
        next->backing_offset = spec->backing_offset;
        vm_area_rb_recompute_gap(next);
        return NEVA_STATUS_OK;
    }

    vm_area_copy_spec(inserted, spec);
    inserted->prev = previous;
    inserted->next = next;
    if (previous) previous->next = inserted;
    else map->head = inserted;
    if (next) next->prev = inserted;
    else map->tail = inserted;
    if (inserted->kind == VM_AREA_STACK
        && (inserted->attributes & VM_AREA_GROW_DOWN) != 0) {
        map->stack_area = inserted;
    }
    if ((inserted->attributes & VM_AREA_UNCOMMITTED) != 0) {
        map->uncommitted_count++;
    }
    map->area_count++;
    map->find_index_count = map->area_count;
    vm_area_rb_insert(map, inserted);
    vm_area_rmap_link(map, inserted);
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

    VmArea* stack = map->stack_area;
    if (!stack || stack->kind != VM_AREA_STACK
        || (stack->attributes & VM_AREA_GROW_DOWN) == 0
        || target_page >= stack->start || target_page >= stack->end) {
        stack = NULL;
        for (VmArea* area = vm_area_lower_bound_mut(map, target_page);
             area; area = area->next) {
            if (area->kind == VM_AREA_STACK
                && (area->attributes & VM_AREA_GROW_DOWN) != 0
                && target_page < area->start && target_page < area->end) {
                stack = area;
                map->stack_area = area;
                break;
            }
        }
    }
    if (!stack) return NEVA_STATUS_NOT_FOUND;

    VmArea* guard = NULL;
    VmArea* prev_before_guard = stack->prev;
    if (prev_before_guard && prev_before_guard->kind == VM_AREA_GUARD
        && prev_before_guard->owner_id == VM_OWNER_STACK_GUARD
        && prev_before_guard->end == stack->start) {
        guard = prev_before_guard;
        prev_before_guard = guard->prev;
    }

    uintptr_t new_guard_start = target_page - USER_PAGE_SIZE;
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
        vm_area_rb_recompute_gap(guard);
    }
    stack->start = target_page;
    vm_area_rb_recompute_gap(stack);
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

    VmArea* split_target = NULL;
    for (VmArea* area = vm_area_lower_bound_mut(map, start);
         area && area->start < end; area = area->next) {
        if (!allow_reserved && (area->attributes & VM_AREA_RESERVED) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (start > area->start && end < area->end) split_target = area;
    }

    VmArea* split_node = NULL;
    if (split_target) {
        if (map->area_count >= VM_MAX_AREAS_PER_PROCESS) {
            return NEVA_STATUS_NO_MEMORY;
        }
        split_node = vm_area_node_acquire();
        if (!split_node) return NEVA_STATUS_NO_MEMORY;
        vm_area_copy(split_node, split_target);
        VmAreaBacking* backing = vm_area_backing(split_target);
        if (backing && vm_area_backing_acquire(backing) != NEVA_STATUS_OK) {
            vm_area_node_release(split_node);
            return NEVA_STATUS_LIMIT_REACHED;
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
    for (const VmArea* area = vm_area_lower_bound(map, start);
         area && covered_end < end; area = area->next) {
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

    VmArea* area = vm_area_lower_bound_mut(map, start);
    while (area && area->start < end) {
        uintptr_t release_start = area->start > start ? area->start : start;
        uintptr_t release_end = area->end < end ? area->end : end;
        if (map->quota) {
            vm_quota_area_release(map->quota, area,
                                  release_start, release_end);
        }

        if (start <= area->start && end >= area->end) {
            VmArea* removed = area;
            area = area->next;
            remove_node_from_map(map, removed);
            vm_area_rmap_unlink(removed);
            vm_area_release_backing(removed);
            vm_area_node_release(removed);
            continue;
        }
        if (start <= area->start) {
            uintptr_t removed = end - area->start;
            area->start = end;
            area->backing_offset += removed;
            vm_area_rb_recompute_gap(area);
            break;
        }
        if (end >= area->end) {
            area->end = start;
            if (area->next) vm_area_rb_recompute_gap(area->next);
            area = area->next;
            continue;
        }

        split_node->start = end;
        split_node->backing_offset += end - area->start;
        split_node->prev = area;
        split_node->next = area->next;
        if (area->next) area->next->prev = split_node;
        else map->tail = split_node;
        area->end = start;
        area->next = split_node;
        if ((split_node->attributes & VM_AREA_UNCOMMITTED) != 0) {
            map->uncommitted_count++;
        }
        map->area_count++;
        map->find_index_count = map->area_count;
        vm_area_rb_insert(map, split_node);
        vm_area_rmap_link(map, split_node);
        split_node = NULL;
        break;
    }

    vm_area_release_backing(split_node);
    vm_area_node_release(split_node);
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

    // O(V) single-pass clone: accumulate quota delta, append sorted list via
    // tail pointer, charge quota once, and build balanced RB-tree bottom-up.
    VmQuota total_delta = { 0 };
    VmArea* head = NULL;
    VmArea* tail = NULL;
    VmArea* stack_area = NULL;
    uint32_t count = 0;
    uint32_t uncommitted = 0;
    NevaStatus status = NEVA_STATUS_OK;

    for (const VmArea* area = source->head; area; area = area->next) {
        if ((area->map_flags & VM_MAP_DONTFORK) != 0) continue;
        VmAreaSpec spec = vm_area_spec_from_area(area);
        if (!vm_area_spec_valid(&spec)) {
            status = NEVA_STATUS_INVALID_ARGUMENT;
            break;
        }
        if (tail && vm_area_merges_before(tail, &spec)) {
            tail->end = spec.end;
            if (destination->quota) vm_quota_area_delta(&spec, &total_delta);
            continue;
        }
        if (count >= VM_MAX_AREAS_PER_PROCESS) {
            status = NEVA_STATUS_NO_MEMORY;
            break;
        }
        VmArea* node = vm_area_node_acquire();
        if (!node) {
            status = NEVA_STATUS_NO_MEMORY;
            break;
        }
        if (spec.kind == VM_AREA_VM_OBJECT) {
            NevaStatus bstatus = vm_area_backing_acquire(
                (VmAreaBacking*)spec.accounting);
            if (bstatus != NEVA_STATUS_OK) {
                vm_area_node_release(node);
                status = bstatus;
                break;
            }
        }
        vm_area_copy_spec(node, &spec);
        node->prev = tail;
        node->next = NULL;
        if (tail) tail->next = node;
        else head = node;
        tail = node;
        count++;
        if (node->kind == VM_AREA_STACK
            && (node->attributes & VM_AREA_GROW_DOWN) != 0) {
            stack_area = node;
        }
        if ((node->attributes & VM_AREA_UNCOMMITTED) != 0) {
            uncommitted++;
        }
        if (destination->quota) vm_quota_area_delta(&spec, &total_delta);
    }

    if (status == NEVA_STATUS_OK && destination->quota && count > 0U) {
        status = vm_quota_area_charge_batch(destination->quota, &total_delta);
    }

    if (status != NEVA_STATUS_OK) {
        while (head) {
            VmArea* next = head->next;
            vm_area_release_backing(head);
            vm_area_node_release(head);
            head = next;
        }
        return status;
    }

    destination->head = head;
    destination->tail = tail;
    destination->stack_area = stack_area;
    destination->area_count = count;
    destination->find_index_count = count;
    destination->uncommitted_count = uncommitted;

    if (count > 0U) {
        uint32_t h = 0U;
        uint32_t cap = 1U;
        while (cap - 1U < count) {
            cap <<= 1;
            h++;
        }
        uint32_t red_depth = (cap - 1U == count) ? UINT32_MAX : (h - 1U);
        VmArea* cursor = head;
        destination->rb_root = rb_build_sorted(&cursor, count, 0U,
                                               red_depth, NULL);
        for (VmArea* node = head; node; node = node->next) {
            vm_area_rmap_link(destination, node);
        }
    }
    return NEVA_STATUS_OK;
}

const VmArea* vm_area_find(const VmAreaMap* map, uintptr_t address) {
    if (!map) return NULL;
    const VmArea* node = map->rb_root;
    while (node) {
        if (address < node->start) {
            node = node->rb_left;
        } else if (address >= node->end) {
            node = node->rb_right;
        } else {
            return node;
        }
    }
    return NULL;
}

static int rb_verify_subtree(const VmArea* node, const VmArea* expected_parent,
                             uint32_t* visited_count) {
    if (!node) return 1;
    if (node->rb_parent != expected_parent) return -1;
    if (node->rb_color != VM_RB_BLACK && node->rb_color != VM_RB_RED) {
        return -1;
    }
    if (node->rb_color == VM_RB_RED
        && (rb_is_red(node->rb_left) || rb_is_red(node->rb_right))) {
        return -1;
    }
    if (node->rb_left && node->rb_left->start >= node->start) return -1;
    if (node->rb_right && node->rb_right->start <= node->start) return -1;

    int left_bh = rb_verify_subtree(node->rb_left, node, visited_count);
    if (left_bh < 0) return -1;
    int right_bh = rb_verify_subtree(node->rb_right, node, visited_count);
    if (right_bh < 0 || left_bh != right_bh) return -1;

    uintptr_t expected_gap = area_own_gap(node);
    if (node->rb_left && node->rb_left->rb_subtree_gap > expected_gap) {
        expected_gap = node->rb_left->rb_subtree_gap;
    }
    if (node->rb_right && node->rb_right->rb_subtree_gap > expected_gap) {
        expected_gap = node->rb_right->rb_subtree_gap;
    }
    if (node->rb_subtree_gap != expected_gap) return -1;

    (*visited_count)++;
    return left_bh + (node->rb_color == VM_RB_BLACK ? 1 : 0);
}

int vm_area_check_invariants(const VmAreaMap* map) {
    if (!map || map->area_count > VM_MAX_AREAS_PER_PROCESS) {
        return -1;
    }
    if (map->rb_root && map->rb_root->rb_color != VM_RB_BLACK) {
        return -1;
    }
    uint32_t count = 0;
    uint32_t uncommitted = 0;
    uintptr_t previous_end = 0;
    const VmArea* prev = NULL;
    for (const VmArea* area = map->head; area; area = area->next) {
        if (area->prev != prev) return -1;
        VmAreaSpec spec = vm_area_spec_from_area(area);
        if (!vm_area_spec_valid(&spec)
            || (count != 0 && area->start < previous_end)) {
            return -1;
        }
        if ((area->attributes & VM_AREA_UNCOMMITTED) != 0) uncommitted++;
        previous_end = area->end;
        prev = area;
        count++;
    }
    if (prev != map->tail || count != map->area_count
        || uncommitted != map->uncommitted_count) {
        return -1;
    }
    uint32_t tree_count = 0;
    if (rb_verify_subtree(map->rb_root, NULL, &tree_count) < 0
        || tree_count != count) {
        return -1;
    }
    return 0;
}
