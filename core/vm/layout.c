#include "vm_internal.h"
#include "prng.h"

#if defined(NEVA_HOST_TEST) || (defined(__STDC_HOSTED__) && __STDC_HOSTED__ != 0)
[[gnu::weak]] uint64_t prng_next(void) {
    return 0;
}
#endif

#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
#define VM_MMAP_ASLR_MAX_JITTER ((uintptr_t)0x01000000UL) // 16 MiB (12 bits)
#define VM_MMAP_ASLR_PAGE_MASK  0xFFFULL
#else
#define VM_MMAP_ASLR_MAX_JITTER ((uintptr_t)0x10000000ULL) // 256 MiB (16 bits)
#define VM_MMAP_ASLR_PAGE_MASK  0xFFFFULL
#endif

int vm_prot_valid(VmProt prot) {
    uint32_t value = (uint32_t)prot;
    if ((value & ~VM_PROT_MASK) != 0) return 0;
    if ((value & VM_PROT_WRITE) != 0 && (value & VM_PROT_READ) == 0) return 0;
    if ((value & VM_PROT_EXEC) != 0 && (value & VM_PROT_READ) == 0) return 0;
    return (value & (VM_PROT_WRITE | VM_PROT_EXEC))
        != (VM_PROT_WRITE | VM_PROT_EXEC);
}

int vm_max_prot_valid(VmProt max_prot, VmAreaKind kind, uint32_t map_flags,
                      uint32_t attributes) {
    if (kind == VM_AREA_ANONYMOUS && (map_flags & VM_MAP_PRIVATE) != 0
        && (attributes & VM_AREA_RESERVED) == 0) {
        uint32_t value = (uint32_t)max_prot;
        if ((value & ~VM_PROT_MASK) != 0) return 0;
        if ((value & VM_PROT_WRITE) != 0 && (value & VM_PROT_READ) == 0) return 0;
        if ((value & VM_PROT_EXEC) != 0 && (value & VM_PROT_READ) == 0) return 0;
        return 1;
    }
    return vm_prot_valid(max_prot);
}

int vm_map_flags_valid(uint32_t flags) {
    if ((flags & ~VM_MAP_FLAGS_MASK) != 0) return 0;
    uint32_t sharing = flags & (VM_MAP_PRIVATE | VM_MAP_SHARED);
    uint32_t inheritance = flags & (VM_MAP_INHERIT | VM_MAP_DONTFORK);
    return (sharing == VM_MAP_PRIVATE || sharing == VM_MAP_SHARED)
        && (inheritance == VM_MAP_INHERIT || inheritance == VM_MAP_DONTFORK);
}

int vm_kind_valid(VmAreaKind kind) {
    return kind >= VM_AREA_ANONYMOUS && kind <= VM_AREA_VM_OBJECT;
}

NevaStatus vm_range_from_length(uintptr_t start, size_t length,
                                uintptr_t* rounded_end) {
    if (!rounded_end || length == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    if (length > UINTPTR_MAX - (USER_PAGE_SIZE - 1)) return NEVA_STATUS_OVERFLOW;
    uintptr_t rounded_length = ((uintptr_t)length + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    if (start > UINTPTR_MAX - rounded_length) return NEVA_STATUS_OVERFLOW;
    *rounded_end = start + rounded_length;
    return NEVA_STATUS_OK;
}

NevaStatus vm_brk_adjust(uintptr_t current, uintptr_t floor, uintptr_t limit,
                         int64_t increment, uintptr_t* adjusted) {
    if (!adjusted || floor > current || current > limit) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (increment >= 0) {
        uintptr_t amount = (uintptr_t)increment;
        if (amount > limit - current) return NEVA_STATUS_NO_MEMORY;
        *adjusted = current + amount;
        return NEVA_STATUS_OK;
    }

    // Avoid negating INT64_MIN in signed arithmetic.
    uint64_t amount = (uint64_t)(-(increment + 1)) + 1U;
    if (amount > current - floor) return NEVA_STATUS_INVALID_ARGUMENT;
    *adjusted = current - (uintptr_t)amount;
    return NEVA_STATUS_OK;
}

VmLayoutClass vm_layout_classify(uintptr_t start, uintptr_t end) {
    if (start >= end) return VM_LAYOUT_INVALID;
    if (end <= USER_CODE_BASE) return VM_LAYOUT_LOW_GUARD;
    if (start >= USER_CODE_BASE && end <= USER_SHM_BASE) {
        return VM_LAYOUT_IMAGE_HEAP;
    }
    if (start >= USER_SHM_BASE && end <= USER_SHM_TOP) {
        return VM_LAYOUT_SHM_ARENA;
    }
    if (start >= USER_IPCBUF_BASE && end <= USER_MMAP_BASE) {
        return VM_LAYOUT_TRANSPORT;
    }
    if (start >= USER_MMAP_BASE && end <= USER_MMAP_TOP) {
        return VM_LAYOUT_MMAP_ARENA;
    }
    if (start >= USER_MMAP_TOP && end <= USER_STACK_GUARD_BASE) {
        return VM_LAYOUT_STACK_GAP;
    }
    if (start >= USER_STACK_GUARD_BASE && end <= USER_STACK_BASE) {
        return VM_LAYOUT_STACK_GUARD;
    }
    if (start >= USER_STACK_BASE && end <= USER_STACK_TOP) {
        return VM_LAYOUT_STACK;
    }
    if (start >= USER_STACK_TOP) return VM_LAYOUT_EXCLUDED;
    return VM_LAYOUT_INVALID;
}

NevaStatus vm_mmap_validate(size_t length, VmProt prot, uint32_t map_flags,
                            uint32_t object_handle, uint64_t offset,
                            uintptr_t* rounded_length) {
    if (!rounded_length) return NEVA_STATUS_INVALID_ARGUMENT;

    uintptr_t rounded_end = 0;
    NevaStatus status = vm_range_from_length(0, length, &rounded_end);
    if (status != NEVA_STATUS_OK) return status;

    uint32_t prot_value = (uint32_t)prot;
    if ((prot_value & ~VM_PROT_MASK) != 0
        || ((prot_value & VM_PROT_WRITE) != 0
            && (prot_value & VM_PROT_READ) == 0)
        || ((prot_value & VM_PROT_EXEC) != 0
            && (prot_value & VM_PROT_READ) == 0)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((prot_value & (VM_PROT_WRITE | VM_PROT_EXEC))
        == (VM_PROT_WRITE | VM_PROT_EXEC)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    if ((map_flags & ~VM_MAP_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t sharing = map_flags & (VM_MAP_PRIVATE | VM_MAP_SHARED);
    uint32_t inheritance = map_flags & (VM_MAP_INHERIT | VM_MAP_DONTFORK);
    if ((sharing != VM_MAP_PRIVATE && sharing != VM_MAP_SHARED)
        || (inheritance != VM_MAP_INHERIT
            && inheritance != VM_MAP_DONTFORK)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    if ((map_flags & VM_MAP_ANONYMOUS) != 0) {
        if (object_handle != NEVA_INVALID_HANDLE || offset != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (sharing == VM_MAP_SHARED) return NEVA_STATUS_NOT_SUPPORTED;
    } else {
        if (object_handle == NEVA_INVALID_HANDLE
            || (offset & (USER_PAGE_SIZE - 1)) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (rounded_end > UINT64_MAX - offset) return NEVA_STATUS_OVERFLOW;
    }

    *rounded_length = rounded_end;
    return NEVA_STATUS_OK;
}

static int vm_range_is_free(const VmAreaMap* map, uintptr_t start,
                            uintptr_t end) {
    if (!map || start >= end) return 0;
    const VmArea* area = vm_area_lower_bound(map, start);
    return !area || area->start >= end;
}

static const VmArea* vm_area_last_starting_before(const VmAreaMap* map,
                                                  uintptr_t limit) {
    const VmArea* node = map->rb_root;
    const VmArea* result = NULL;
    while (node) {
        if (node->start < limit) {
            result = node;
            node = node->rb_right;
        } else {
            node = node->rb_left;
        }
    }
    return result;
}

static int select_top_down_subtree(const VmArea* node, uintptr_t arena_start,
                                   uintptr_t arena_end,
                                   uintptr_t rounded_length,
                                   uintptr_t* selected_start) {
    if (!node || node->rb_subtree_gap < rounded_length) return 0;

    // Right subtree first (highest addresses). Prune if node->start >= arena_end
    // because every node in right subtree also has start >= arena_end.
    if (node->rb_right && node->start < arena_end
        && select_top_down_subtree(node->rb_right, arena_start, arena_end,
                                   rounded_length, selected_start)) {
        return 1;
    }

    if (node->start > arena_start && node->start < arena_end) {
        uintptr_t gap_lo = (node->prev && node->prev->end > arena_start)
            ? node->prev->end : arena_start;
        if (node->start > gap_lo && rounded_length <= node->start - gap_lo) {
            *selected_start = node->start - rounded_length;
            return 1;
        }
    }

    // Left subtree (lower addresses). Prune if node->start <= arena_start
    // because every node in left subtree also has start <= arena_start.
    if (node->rb_left && node->start > arena_start
        && select_top_down_subtree(node->rb_left, arena_start, arena_end,
                                   rounded_length, selected_start)) {
        return 1;
    }
    return 0;
}

static int select_bottom_up_subtree(const VmArea* node, uintptr_t arena_start,
                                    uintptr_t arena_end,
                                    uintptr_t rounded_length,
                                    uintptr_t* selected_start) {
    if (!node || node->rb_subtree_gap < rounded_length) return 0;

    if (node->rb_left && node->start > arena_start
        && select_bottom_up_subtree(node->rb_left, arena_start, arena_end,
                                    rounded_length, selected_start)) {
        return 1;
    }

    if (node->start > arena_start && node->start < arena_end) {
        uintptr_t gap_lo = (node->prev && node->prev->end > arena_start)
            ? node->prev->end : arena_start;
        if (node->start > gap_lo && rounded_length <= node->start - gap_lo) {
            *selected_start = gap_lo;
            return 1;
        }
    }

    if (node->rb_right && node->start < arena_end
        && select_bottom_up_subtree(node->rb_right, arena_start, arena_end,
                                    rounded_length, selected_start)) {
        return 1;
    }
    return 0;
}

NevaStatus vm_area_select_free_range(const VmAreaMap* map,
                                     uintptr_t arena_start,
                                     uintptr_t arena_end,
                                     uintptr_t rounded_length,
                                     VmSearchDirection direction,
                                     uintptr_t* selected_start) {
    if (!map || !selected_start || arena_start >= arena_end
        || (arena_start & (USER_PAGE_SIZE - 1)) != 0
        || (arena_end & (USER_PAGE_SIZE - 1)) != 0
        || rounded_length == 0
        || (rounded_length & (USER_PAGE_SIZE - 1)) != 0
        || (direction != VM_SEARCH_BOTTOM_UP
            && direction != VM_SEARCH_TOP_DOWN)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (rounded_length > arena_end - arena_start) {
        return NEVA_STATUS_NO_MEMORY;
    }

    const VmArea* last_in_arena = vm_area_last_starting_before(map, arena_end);
    uintptr_t after_start = (last_in_arena && last_in_arena->end > arena_start)
        ? last_in_arena->end : arena_start;

    if (direction == VM_SEARCH_TOP_DOWN) {
        if (after_start < arena_end
            && rounded_length <= arena_end - after_start) {
            *selected_start = arena_end - rounded_length;
            return NEVA_STATUS_OK;
        }
        if (select_top_down_subtree(map->rb_root, arena_start, arena_end,
                                    rounded_length, selected_start)) {
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NO_MEMORY;
    }

    if (select_bottom_up_subtree(map->rb_root, arena_start, arena_end,
                                 rounded_length, selected_start)) {
        return NEVA_STATUS_OK;
    }
    if (after_start < arena_end && rounded_length <= arena_end - after_start) {
        *selected_start = after_start;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NO_MEMORY;
}

NevaStatus vm_mmap_select_range(const VmAreaMap* map, uintptr_t hint,
                                uintptr_t rounded_length, uint32_t map_flags,
                                uintptr_t* selected_start) {
    if (!map || !selected_start || rounded_length == 0
        || (rounded_length & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (rounded_length > USER_MMAP_TOP - USER_MMAP_BASE) {
        return NEVA_STATUS_NO_MEMORY;
    }

    int fixed = (map_flags & VM_MAP_FIXED_NOREPLACE) != 0;
    if (fixed) {
        if (hint == 0 || (hint & (USER_PAGE_SIZE - 1)) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uintptr_t end = 0;
        if (hint > UINTPTR_MAX - rounded_length) return NEVA_STATUS_OVERFLOW;
        end = hint + rounded_length;
        if (vm_layout_classify(hint, end) != VM_LAYOUT_MMAP_ARENA) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!vm_range_is_free(map, hint, end)) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        *selected_start = hint;
        return NEVA_STATUS_OK;
    }

    if (hint != 0) {
        uintptr_t aligned_hint = hint & ~((uintptr_t)USER_PAGE_SIZE - 1);
        if (aligned_hint <= UINTPTR_MAX - rounded_length) {
            uintptr_t end = aligned_hint + rounded_length;
            if (vm_layout_classify(aligned_hint, end) == VM_LAYOUT_MMAP_ARENA
                && vm_range_is_free(map, aligned_hint, end)) {
                *selected_start = aligned_hint;
                return NEVA_STATUS_OK;
            }
        }
    }

    uintptr_t arena_span = USER_MMAP_TOP - USER_MMAP_BASE;
    uintptr_t slack = arena_span - rounded_length;
    if (slack >= USER_PAGE_SIZE) {
        uintptr_t jitter_pages = 0;
        if (slack >= VM_MMAP_ASLR_MAX_JITTER) {
            jitter_pages = (uintptr_t)(prng_next() & VM_MMAP_ASLR_PAGE_MASK);
        } else {
            uint32_t avail_pages = (uint32_t)(slack / USER_PAGE_SIZE);
            jitter_pages = (uintptr_t)((uint32_t)prng_next() % (avail_pages + 1U));
        }
        if (jitter_pages > 0) {
            uintptr_t jitter_top = USER_MMAP_TOP - jitter_pages * USER_PAGE_SIZE;
            NevaStatus status = vm_area_select_free_range(
                map, USER_MMAP_BASE, jitter_top, rounded_length,
                VM_SEARCH_TOP_DOWN, selected_start);
            if (status == NEVA_STATUS_OK) {
                return NEVA_STATUS_OK;
            }
        }
    }

    return vm_area_select_free_range(map, USER_MMAP_BASE, USER_MMAP_TOP,
                                     rounded_length, VM_SEARCH_TOP_DOWN,
                                     selected_start);
}

NevaStatus vm_mmap_arena_range(uintptr_t address, size_t length,
                               uintptr_t* rounded_end) {
    if ((address & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus status = vm_range_from_length(address, length, rounded_end);
    if (status != NEVA_STATUS_OK) return status;
    return vm_layout_classify(address, *rounded_end) == VM_LAYOUT_MMAP_ARENA
        ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
}

NevaStatus vm_mprotect_range(uintptr_t address, size_t length,
                             uintptr_t* rounded_end) {
    if ((address & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus status = vm_range_from_length(address, length, rounded_end);
    if (status != NEVA_STATUS_OK) return status;
    VmLayoutClass layout = vm_layout_classify(address, *rounded_end);
    return (layout == VM_LAYOUT_MMAP_ARENA || layout == VM_LAYOUT_IMAGE_HEAP)
        ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
}

int vm_area_spec_valid(const VmAreaSpec* spec) {
    if (!spec || spec->start >= spec->end) return 0;
    if ((spec->start & (USER_PAGE_SIZE - 1)) != 0
        || (spec->end & (USER_PAGE_SIZE - 1)) != 0) {
        return 0;
    }
    if (spec->end > USER_STACK_TOP) return 0;
    if (!vm_map_flags_valid(spec->map_flags) || !vm_kind_valid(spec->kind)) {
        return 0;
    }
    if (!vm_prot_valid(spec->prot)
        || !vm_max_prot_valid(spec->max_prot, spec->kind, spec->map_flags,
                              spec->attributes)) {
        return 0;
    }
    if (((uint32_t)spec->prot & ~(uint32_t)spec->max_prot) != 0) return 0;
    if (spec->object
        && (((spec->backing_offset & (USER_PAGE_SIZE - 1)) != 0)
            || spec->end - spec->start > UINT64_MAX - spec->backing_offset)) {
        return 0;
    }
    if ((spec->prot & VM_PROT_EXEC) != 0
        && (spec->kind == VM_AREA_SHM
            || spec->kind == VM_AREA_IPC_WINDOW
            || spec->kind == VM_AREA_DEVICE
            || (spec->kind == VM_AREA_ANONYMOUS
                && ((spec->map_flags & VM_MAP_PRIVATE) == 0
                    || (spec->attributes & VM_AREA_RESERVED) != 0)))) {
        return 0;
    }
    if ((spec->attributes & ~(VM_AREA_GROW_DOWN | VM_AREA_LOCKED
                              | VM_AREA_RESERVED | VM_AREA_UNCOMMITTED)) != 0) {
        return 0;
    }
    if ((spec->attributes & VM_AREA_UNCOMMITTED) != 0
        && (spec->kind != VM_AREA_ANONYMOUS
            || (spec->map_flags & VM_MAP_PRIVATE) == 0
            || spec->prot != VM_PROT_NONE
            || (spec->attributes & VM_AREA_RESERVED) != 0)) {
        return 0;
    }

    VmLayoutClass layout = vm_layout_classify(spec->start, spec->end);
    if ((spec->attributes & VM_AREA_GROW_DOWN) != 0
        && spec->kind != VM_AREA_STACK) {
        return 0;
    }
    switch (spec->kind) {
        case VM_AREA_IMAGE:
            return layout == VM_LAYOUT_IMAGE_HEAP
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_HEAP:
            return layout == VM_LAYOUT_IMAGE_HEAP
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_STACK:
            return (layout == VM_LAYOUT_STACK
                    || (spec->start >= USER_MMAP_TOP + USER_PAGE_SIZE
                        && spec->end == USER_STACK_TOP))
                && (spec->attributes & (VM_AREA_GROW_DOWN | VM_AREA_RESERVED))
                    == (VM_AREA_GROW_DOWN | VM_AREA_RESERVED);
        case VM_AREA_GUARD:
            return (layout == VM_LAYOUT_IMAGE_HEAP
                    || layout == VM_LAYOUT_STACK_GUARD
                    || (layout == VM_LAYOUT_STACK_GAP
                        && spec->owner_id == VM_OWNER_STACK_GUARD
                        && spec->end - spec->start == USER_PAGE_SIZE))
                && spec->prot == VM_PROT_NONE
                && spec->max_prot == VM_PROT_NONE
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_TRAMPOLINE:
            return layout == VM_LAYOUT_TRANSPORT
                && spec->prot == (VM_PROT_READ | VM_PROT_EXEC)
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_IPC_WINDOW:
            return layout == VM_LAYOUT_TRANSPORT
                && (spec->map_flags & VM_MAP_DONTFORK) != 0
                && (spec->attributes & (VM_AREA_LOCKED | VM_AREA_RESERVED))
                    == (VM_AREA_LOCKED | VM_AREA_RESERVED);
        case VM_AREA_SHM:
            return layout == VM_LAYOUT_SHM_ARENA && spec->object
                && (spec->map_flags & VM_MAP_DONTFORK) != 0
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_DEVICE:
            return (layout == VM_LAYOUT_SHM_ARENA
                    || layout == VM_LAYOUT_MMAP_ARENA)
                && spec->object
                && (spec->map_flags & VM_MAP_DONTFORK) != 0
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_ANONYMOUS:
            return layout == VM_LAYOUT_MMAP_ARENA
                || (layout == VM_LAYOUT_TRANSPORT
                    && (spec->attributes & VM_AREA_RESERVED) != 0);
        case VM_AREA_PAGER:
            return layout == VM_LAYOUT_MMAP_ARENA && spec->object;
        case VM_AREA_VM_OBJECT:
            return (layout == VM_LAYOUT_MMAP_ARENA
                    || (layout == VM_LAYOUT_IMAGE_HEAP
                        && (spec->attributes & VM_AREA_RESERVED) != 0))
                && spec->object && spec->accounting
                && (spec->map_flags & VM_MAP_ANONYMOUS) == 0;
    }
    return 1;
}
