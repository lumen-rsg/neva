#include "vm.h"
#include "prng.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int g_test_prng_active = 0;
static uint64_t g_test_prng_state = 0;

uint64_t prng_next(void) {
    if (!g_test_prng_active) return 0;
    uint64_t z = (g_test_prng_state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

#define TEST_BASE USER_MMAP_BASE
#define TEST_PAGE(index) (TEST_BASE + (uintptr_t)(index) * USER_PAGE_SIZE)

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

static uint32_t g_backing_destroy_count;
static void* g_backing_destroyed_object;

static void test_backing_destroy(VmAreaBacking* backing) {
    g_backing_destroy_count++;
    g_backing_destroyed_object = backing ? backing->object : NULL;
}

static VmAreaSpec anonymous_area(uintptr_t start, uintptr_t end, uint64_t owner_id) {
    return (VmAreaSpec) {
        .start = start,
        .end = end,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = owner_id,
    };
}

static VmAreaSpec shared_area(uintptr_t start, uintptr_t end,
                              uint64_t owner_id) {
    return (VmAreaSpec) {
        .start = start,
        .end = end,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_SHM,
        .object = (void*)(uintptr_t)owner_id,
        .owner_id = owner_id,
    };
}

static int test_range_and_layout(void) {
    int failed = 0;
    uintptr_t end = 0;
    failed += expect(vm_range_from_length(TEST_BASE, 1, &end) == NEVA_STATUS_OK
                     && end == TEST_BASE + USER_PAGE_SIZE,
                     "length rounds to one page");
    failed += expect(vm_range_from_length(TEST_BASE, USER_PAGE_SIZE + 1, &end)
                         == NEVA_STATUS_OK
                     && end == TEST_BASE + 2 * USER_PAGE_SIZE,
                     "length rounds across a page");
    failed += expect(vm_range_from_length(TEST_BASE, 0, &end)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "zero length rejected");
    failed += expect(vm_range_from_length(UINTPTR_MAX - USER_PAGE_SIZE + 1,
                                          USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_OVERFLOW,
                     "range addition overflow rejected");
    failed += expect(vm_range_from_length(0, SIZE_MAX, &end) == NEVA_STATUS_OVERFLOW,
                     "range rounding overflow rejected");

    failed += expect(vm_layout_classify(0, USER_CODE_BASE) == VM_LAYOUT_LOW_GUARD,
                     "low guard classified");
    failed += expect(vm_layout_classify(USER_CODE_BASE, USER_SHM_BASE)
                         == VM_LAYOUT_IMAGE_HEAP,
                     "image and heap arena classified");
    failed += expect(vm_layout_classify(USER_SHM_BASE, USER_SHM_TOP)
                         == VM_LAYOUT_SHM_ARENA,
                     "SHM arena classified");
    failed += expect(vm_layout_classify(USER_IPCBUF_BASE, USER_MMAP_BASE)
                         == VM_LAYOUT_TRANSPORT,
                     "transport reservation classified");
    failed += expect(vm_layout_classify(USER_MMAP_BASE, USER_MMAP_TOP)
                         == VM_LAYOUT_MMAP_ARENA,
                     "mmap arena classified");
    failed += expect(vm_layout_classify(USER_MMAP_TOP, USER_STACK_GUARD_BASE)
                         == VM_LAYOUT_STACK_GAP,
                     "stack gap classified");
    failed += expect(vm_layout_classify(USER_STACK_GUARD_BASE, USER_STACK_BASE)
                         == VM_LAYOUT_STACK_GUARD,
                     "stack guard classified");
    failed += expect(vm_layout_classify(USER_STACK_BASE, USER_STACK_TOP)
                         == VM_LAYOUT_STACK,
                     "stack classified");
    failed += expect(vm_layout_classify(USER_STACK_TOP, USER_STACK_TOP + USER_PAGE_SIZE)
                         == VM_LAYOUT_EXCLUDED,
                     "RAM aperture classified as excluded");
    failed += expect(vm_layout_classify(USER_MMAP_TOP - USER_PAGE_SIZE,
                                        USER_STACK_GUARD_BASE)
                         == VM_LAYOUT_INVALID,
                     "cross-class interval rejected");

    failed += expect(vm_mmap_arena_range(USER_MMAP_BASE, 1, &end)
                         == NEVA_STATUS_OK
                     && end == USER_MMAP_BASE + USER_PAGE_SIZE,
                     "ordinary mmap range rounds length");
    failed += expect(vm_mmap_arena_range(USER_MMAP_BASE + 1,
                                         USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "ordinary mmap range requires aligned address");
    failed += expect(vm_mmap_arena_range(USER_MMAP_BASE, 0, &end)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "ordinary mmap range rejects zero length");
    uintptr_t overflow_start = UINTPTR_MAX
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    failed += expect(vm_mmap_arena_range(overflow_start,
                                         2 * USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_OVERFLOW,
                     "ordinary mmap range rejects overflow");
    failed += expect(vm_mmap_arena_range(USER_STACK_BASE,
                                         USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "ordinary mmap range rejects stack reservation");
    failed += expect(vm_mmap_arena_range(USER_MMAP_TOP - USER_PAGE_SIZE,
                                         2 * USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "ordinary mmap range rejects arena crossing");
    failed += expect(vm_mprotect_range(USER_MMAP_BASE, USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_OK
                     && vm_mprotect_range(USER_CODE_BASE, USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_OK
                     && vm_mprotect_range(USER_STACK_BASE, USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_ACCESS_DENIED
                     && vm_mprotect_range(USER_SHM_BASE, USER_PAGE_SIZE, &end)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "mprotect range allows mmap and image arenas only");
    return failed;
}

static int test_brk_adjustment(void) {
    const uintptr_t floor = USER_CODE_BASE + 2 * USER_PAGE_SIZE;
    const uintptr_t limit = floor + USER_DEFAULT_BRK_RESERVE;
    uintptr_t adjusted = 0;
    int failed = 0;

    failed += expect(vm_brk_adjust(floor, floor, limit, 0, &adjusted)
                         == NEVA_STATUS_OK
                     && adjusted == floor,
                     "zero increment queries current break");
    failed += expect(vm_brk_adjust(floor, floor, limit, 37, &adjusted)
                         == NEVA_STATUS_OK
                     && adjusted == floor + 37,
                     "positive increment is byte granular");
    failed += expect(vm_brk_adjust(floor + USER_PAGE_SIZE + 37, floor,
                                   limit, -(int64_t)(USER_PAGE_SIZE + 9),
                                   &adjusted) == NEVA_STATUS_OK
                     && adjusted == floor + 28,
                     "shrink may retain a partial final page");
    failed += expect(vm_brk_adjust(floor, floor, limit, -1, &adjusted)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "shrink below initial break is rejected");
    failed += expect(vm_brk_adjust(floor, floor, limit, INT64_MIN, &adjusted)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "minimum signed increment cannot underflow");
    failed += expect(vm_brk_adjust(limit, floor, limit, 1, &adjusted)
                         == NEVA_STATUS_NO_MEMORY,
                     "growth beyond heap reservation is rejected");
    failed += expect(vm_brk_adjust(floor - 1, floor, limit, 0, &adjusted)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "current break below floor is rejected");
    failed += expect(vm_brk_adjust(floor, floor, limit, 0, NULL)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "break adjustment requires output storage");
    return failed;
}

static int test_mmap_validation_and_selection(void) {
    const uint32_t private_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT;
    uintptr_t rounded = 0;
    int failed = 0;

    failed += expect(vm_mmap_validate(USER_PAGE_SIZE + 1,
                                      VM_PROT_READ | VM_PROT_WRITE,
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_OK
                     && rounded == 2 * USER_PAGE_SIZE,
                     "anonymous mmap request rounds length");
    failed += expect(vm_mmap_validate(0, VM_PROT_READ, private_flags,
                                      NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap rejects zero length");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_WRITE,
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap write requires read");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_ACCESS_DENIED,
                     "mmap enforces W xor X");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE,
                                      VM_PROT_READ | VM_PROT_EXEC,
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_OK
                     && rounded == USER_PAGE_SIZE,
                     "mmap allows W^X executable private anonymous memory");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
                                      NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap requires one sharing mode");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      VM_MAP_PRIVATE | VM_MAP_ANONYMOUS,
                                      NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap requires one inheritance mode");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, (VmProt)(1U << 7),
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap rejects unknown protection bits");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      private_flags | (1U << 7),
                                      NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "mmap rejects unknown mapping bits");
    failed += expect(vm_mmap_validate(
                         USER_PAGE_SIZE, VM_PROT_READ,
                         VM_MAP_SHARED | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
                         NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_NOT_SUPPORTED,
                     "shared anonymous mmap is explicitly unsupported");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_NONE,
                                      private_flags, NEVA_INVALID_HANDLE, 0,
                                      &rounded) == NEVA_STATUS_OK,
                     "PROT_NONE uses retained-frame page state");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      private_flags, 9, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "anonymous mmap rejects an object handle");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      VM_MAP_PRIVATE | VM_MAP_INHERIT,
                                      9, USER_PAGE_SIZE, &rounded)
                         == NEVA_STATUS_OK
                     && rounded == USER_PAGE_SIZE,
                     "object-backed mmap passes syntax validation");
    failed += expect(vm_mmap_validate(USER_PAGE_SIZE, VM_PROT_READ,
                                      VM_MAP_PRIVATE | VM_MAP_INHERIT,
                                      9, 1, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "object-backed mmap requires aligned offset");
    failed += expect(vm_mmap_validate(2 * USER_PAGE_SIZE, VM_PROT_READ,
                                      VM_MAP_PRIVATE | VM_MAP_INHERIT,
                                      9, UINT64_MAX - USER_PAGE_SIZE + 1,
                                      &rounded) == NEVA_STATUS_OVERFLOW,
                     "object-backed mmap rejects offset overflow");

    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    uintptr_t selected = 0;
    failed += expect(vm_mmap_select_range(&map, 0, 2 * USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_MMAP_TOP - 2 * USER_PAGE_SIZE,
                     "zero hint selects the top of the mmap arena");
    uintptr_t hint = USER_MMAP_BASE + USER_PAGE_SIZE + 31;
    failed += expect(vm_mmap_select_range(&map, hint, USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_MMAP_BASE + USER_PAGE_SIZE,
                     "non-fixed hint rounds down and is preferred");
    failed += expect(vm_mmap_select_range(
                         &map, hint, USER_PAGE_SIZE,
                         private_flags | VM_MAP_FIXED_NOREPLACE, &selected)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "fixed mmap requires an aligned hint");
    uintptr_t overflow_hint = UINTPTR_MAX & ~((uintptr_t)USER_PAGE_SIZE - 1);
    failed += expect(vm_mmap_select_range(
                         &map, overflow_hint, 2 * USER_PAGE_SIZE,
                         private_flags | VM_MAP_FIXED_NOREPLACE, &selected)
                         == NEVA_STATUS_OVERFLOW,
                     "fixed mmap rejects address overflow");
    failed += expect(vm_mmap_select_range(
                         &map, USER_STACK_BASE, USER_PAGE_SIZE,
                         private_flags | VM_MAP_FIXED_NOREPLACE, &selected)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "fixed mmap rejects a protected arena");

    VmAreaSpec top = anonymous_area(USER_MMAP_TOP - 2 * USER_PAGE_SIZE,
                                    USER_MMAP_TOP, 41);
    failed += expect(vm_area_insert(&map, &top) == NEVA_STATUS_OK,
                     "insert top-down selection obstacle");
    failed += expect(vm_mmap_select_range(
                         &map, top.start, USER_PAGE_SIZE,
                         private_flags | VM_MAP_FIXED_NOREPLACE, &selected)
                         == NEVA_STATUS_ALREADY_EXISTS,
                     "fixed mmap rejects overlap without replacement");
    failed += expect(vm_mmap_select_range(&map, top.start, USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_OK
                     && selected == top.start - USER_PAGE_SIZE,
                     "colliding hint restarts deterministic top-down search");
    vm_area_map_destroy(&map);

    vm_area_map_init(&map);
    VmAreaSpec full = anonymous_area(USER_MMAP_BASE, USER_MMAP_TOP, 42);
    failed += expect(vm_area_insert(&map, &full) == NEVA_STATUS_OK,
                     "fill ordinary mmap arena");
    failed += expect(vm_mmap_select_range(&map, 0, USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_NO_MEMORY,
                     "top-down selection reports arena exhaustion");
    vm_area_map_destroy(&map);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "mmap selection test returns every node");
    return failed;
}

static int test_common_range_selection(void) {
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    uintptr_t selected = 0;
    int failed = 0;

    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         2 * USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_SHM_BASE,
                     "bottom-up selection starts at arena base");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         2 * USER_PAGE_SIZE, VM_SEARCH_TOP_DOWN, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_SHM_TOP - 2 * USER_PAGE_SIZE,
                     "top-down selection starts at arena top");

    VmAreaSpec first = shared_area(USER_SHM_BASE,
                                   USER_SHM_BASE + USER_PAGE_SIZE, 1);
    VmAreaSpec middle = shared_area(USER_SHM_BASE + 3 * USER_PAGE_SIZE,
                                    USER_SHM_BASE + 5 * USER_PAGE_SIZE, 2);
    VmAreaSpec last = shared_area(USER_SHM_TOP - USER_PAGE_SIZE,
                                  USER_SHM_TOP, 3);
    failed += expect(vm_area_insert(&map, &first) == NEVA_STATUS_OK
                     && vm_area_insert(&map, &middle) == NEVA_STATUS_OK
                     && vm_area_insert(&map, &last) == NEVA_STATUS_OK,
                     "insert fragmented allocator obstacles");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         2 * USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_SHM_BASE + USER_PAGE_SIZE,
                     "bottom-up selection reuses the first fitting hole");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         3 * USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_SHM_BASE + 5 * USER_PAGE_SIZE,
                     "bottom-up selection skips an undersized hole");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         2 * USER_PAGE_SIZE, VM_SEARCH_TOP_DOWN, &selected)
                         == NEVA_STATUS_OK
                     && selected == USER_SHM_TOP - 3 * USER_PAGE_SIZE,
                     "top-down selection uses the highest fitting hole");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE + 1, USER_SHM_TOP,
                         USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "range selection rejects an unaligned arena");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         USER_SHM_TOP - USER_SHM_BASE + USER_PAGE_SIZE,
                         VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_NO_MEMORY,
                     "range selection rejects oversized requests");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         USER_PAGE_SIZE, (VmSearchDirection)99, &selected)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "range selection rejects an unknown direction");
    failed += expect(map.area_count == 3
                     && vm_area_check_invariants(&map) == 0,
                     "range selection never mutates VMA metadata");
    vm_area_map_destroy(&map);

    vm_area_map_init(&map);
    VmAreaSpec full = shared_area(USER_SHM_BASE, USER_SHM_TOP, 4);
    failed += expect(vm_area_insert(&map, &full) == NEVA_STATUS_OK,
                     "fill shared-memory compatibility arena");
    failed += expect(vm_area_select_free_range(
                         &map, USER_SHM_BASE, USER_SHM_TOP,
                         USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &selected)
                         == NEVA_STATUS_NO_MEMORY,
                     "common selector reports arena exhaustion");
    vm_area_map_destroy(&map);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "common selector test returns every node");
    return failed;
}

static int test_insert_merge_and_overlap(void) {
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    int failed = 0;

    VmAreaSpec middle = anonymous_area(TEST_PAGE(2), TEST_PAGE(4), 7);
    VmAreaSpec before = anonymous_area(TEST_PAGE(0), TEST_PAGE(2), 7);
    VmAreaSpec after = anonymous_area(TEST_PAGE(4), TEST_PAGE(6), 7);
    failed += expect(vm_area_insert(&map, &middle) == NEVA_STATUS_OK,
                     "insert middle area");
    failed += expect(vm_area_insert(&map, &before) == NEVA_STATUS_OK,
                     "prepend and merge area");
    failed += expect(vm_area_insert(&map, &after) == NEVA_STATUS_OK,
                     "append and merge area");
    failed += expect(map.area_count == 1 && map.head->start == TEST_PAGE(0)
                     && map.head->end == TEST_PAGE(6),
                     "three adjacent equal areas coalesce");

    VmAreaSpec overlap = anonymous_area(TEST_PAGE(1), TEST_PAGE(3), 7);
    failed += expect(vm_area_insert(&map, &overlap) == NEVA_STATUS_ALREADY_EXISTS,
                     "overlap rejected");
    failed += expect(map.area_count == 1 && map.head->end == TEST_PAGE(6),
                     "overlap rejection leaves map unchanged");

    VmAreaSpec executable_anonymous = anonymous_area(TEST_PAGE(10), TEST_PAGE(11), 7);
    executable_anonymous.prot = VM_PROT_READ | VM_PROT_EXEC;
    executable_anonymous.max_prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC;
    failed += expect(vm_area_insert(&map, &executable_anonymous)
                         == NEVA_STATUS_OK,
                     "executable private anonymous area accepted");
    failed += expect(vm_area_remove(&map, TEST_PAGE(10), TEST_PAGE(11))
                         == NEVA_STATUS_OK,
                     "remove executable private anonymous area");
    VmAreaSpec rwx_anonymous = anonymous_area(TEST_PAGE(12), TEST_PAGE(13), 7);
    rwx_anonymous.prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC;
    rwx_anonymous.max_prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC;
    failed += expect(vm_area_insert(&map, &rwx_anonymous)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "RWX anonymous area rejected");

    VmAreaSpec misplaced_stack = anonymous_area(TEST_PAGE(10), TEST_PAGE(11), 7);
    misplaced_stack.kind = VM_AREA_STACK;
    misplaced_stack.attributes = VM_AREA_GROW_DOWN | VM_AREA_RESERVED;
    failed += expect(vm_area_insert(&map, &misplaced_stack)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "stack outside the stack arena rejected");

    VmAreaSpec misplaced_shm = anonymous_area(TEST_PAGE(10), TEST_PAGE(11), 7);
    misplaced_shm.kind = VM_AREA_SHM;
    misplaced_shm.map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK;
    failed += expect(vm_area_insert(&map, &misplaced_shm)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "SHM outside the compatibility arena rejected");

    VmAreaSpec different_owner = anonymous_area(TEST_PAGE(6), TEST_PAGE(7), 8);
    failed += expect(vm_area_insert(&map, &different_owner) == NEVA_STATUS_OK
                     && map.area_count == 2,
                     "different owners do not merge");
    failed += expect(vm_area_check_invariants(&map) == 0, "insert invariants");
    vm_area_map_destroy(&map);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "insert test returns every node");
    return failed;
}

static int test_remove_splits_and_reservations(void) {
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    int failed = 0;

    VmAreaSpec area = anonymous_area(TEST_PAGE(0), TEST_PAGE(8), 1);
    failed += expect(vm_area_insert(&map, &area) == NEVA_STATUS_OK,
                     "insert split source");
    failed += expect(vm_area_remove(&map, TEST_PAGE(0), TEST_PAGE(1)) == NEVA_STATUS_OK
                     && map.head->start == TEST_PAGE(1),
                     "remove head");
    failed += expect(vm_area_remove(&map, TEST_PAGE(7), TEST_PAGE(8)) == NEVA_STATUS_OK
                     && map.head->end == TEST_PAGE(7),
                     "remove tail");
    size_t before_prepare = vm_area_pool_available();
    VmAreaRemoval removal = { 0 };
    failed += expect(vm_area_remove_prepare(&map, TEST_PAGE(3),
                                            TEST_PAGE(5), &removal)
                         == NEVA_STATUS_OK,
                     "prepare middle removal");
    failed += expect(map.area_count == 1 && map.head->start == TEST_PAGE(1)
                     && map.head->end == TEST_PAGE(7)
                     && vm_area_pool_available() + 1 == before_prepare,
                     "prepare reserves split metadata without mutation");
    vm_area_remove_cancel(&removal);
    failed += expect(map.area_count == 1
                     && vm_area_pool_available() == before_prepare,
                     "cancel returns split metadata without mutation");
    failed += expect(vm_area_remove_prepare(&map, TEST_PAGE(3),
                                            TEST_PAGE(5), &removal)
                         == NEVA_STATUS_OK,
                     "prepare middle removal for commit");
    vm_area_remove_commit(&removal);
    failed += expect(map.area_count == 2
                     && map.head->start == TEST_PAGE(1)
                     && map.head->end == TEST_PAGE(3)
                     && map.head->next->start == TEST_PAGE(5)
                     && map.head->next->end == TEST_PAGE(7),
                     "commit middle removal with reserved metadata");
    failed += expect(vm_area_remove(&map, TEST_PAGE(20), TEST_PAGE(21)) == NEVA_STATUS_OK
                     && map.area_count == 2,
                     "unmapping a hole succeeds");

    VmAreaSpec guard = anonymous_area(TEST_PAGE(8), TEST_PAGE(9), 2);
    guard.prot = VM_PROT_NONE;
    guard.max_prot = VM_PROT_NONE;
    guard.kind = VM_AREA_ANONYMOUS;
    guard.attributes = VM_AREA_RESERVED;
    failed += expect(vm_area_insert(&map, &guard) == NEVA_STATUS_OK,
                     "insert reserved guard");
    const VmArea* before = map.head;
    uint32_t before_count = map.area_count;
    failed += expect(vm_area_remove(&map, TEST_PAGE(6), TEST_PAGE(9))
                         == NEVA_STATUS_ACCESS_DENIED,
                     "ordinary removal rejects reserved overlap");
    failed += expect(map.head == before && map.area_count == before_count
                     && vm_area_find(&map, TEST_PAGE(8)) != NULL,
                     "reserved rejection is atomic");
    failed += expect(vm_area_check_invariants(&map) == 0, "remove invariants");
    vm_area_map_destroy(&map);
    return failed;
}

static int test_pool_exhaustion_rollback(void) {
    vm_area_pool_init();
    enum { FULL_MAPS = VM_GLOBAL_AREA_NODES / VM_MAX_AREAS_PER_PROCESS };
    VmAreaMap maps[FULL_MAPS + 1U];
    for (size_t i = 0; i < FULL_MAPS + 1U; i++) vm_area_map_init(&maps[i]);
    int failed = 0;

    VmAreaSpec target = anonymous_area(TEST_PAGE(0), TEST_PAGE(4), 1);
    failed += expect(vm_area_insert(&maps[0], &target) == NEVA_STATUS_OK,
                     "insert pool rollback target");
    for (size_t map_index = 1; map_index < FULL_MAPS + 1U; map_index++) {
        size_t count = map_index == FULL_MAPS ? (VM_MAX_AREAS_PER_PROCESS - 1U)
                                              : VM_MAX_AREAS_PER_PROCESS;
        for (size_t area_index = 0; area_index < count; area_index++) {
            VmAreaSpec spec = anonymous_area(TEST_PAGE(area_index * 2),
                                             TEST_PAGE(area_index * 2 + 1),
                                             area_index + 10);
            failed += expect(vm_area_insert(&maps[map_index], &spec) == NEVA_STATUS_OK,
                             "fill global VMA pool");
        }
    }
    failed += expect(vm_area_pool_available() == 0, "global VMA pool exhausted exactly");
    failed += expect(vm_area_remove(&maps[0], TEST_PAGE(1), TEST_PAGE(2))
                         == NEVA_STATUS_NO_MEMORY,
                     "middle split fails when pool is full");
    failed += expect(maps[0].area_count == 1
                     && maps[0].head->start == TEST_PAGE(0)
                     && maps[0].head->end == TEST_PAGE(4),
                     "failed split is byte-for-byte unchanged");
    VmAreaProtection protection = { 0 };
    failed += expect(vm_area_protect_prepare(
                         &maps[0], TEST_PAGE(1), TEST_PAGE(3), VM_PROT_READ,
                         &protection) == NEVA_STATUS_NO_MEMORY,
                     "protection split fails when pool is full");
    failed += expect(maps[0].area_count == 1
                     && maps[0].head->start == TEST_PAGE(0)
                     && maps[0].head->end == TEST_PAGE(4)
                     && maps[0].head->prot
                         == (VM_PROT_READ | VM_PROT_WRITE),
                     "failed protection split leaves map unchanged");

    for (size_t i = 0; i < FULL_MAPS + 1U; i++) vm_area_map_destroy(&maps[i]);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "pool exhaustion test returns every node");
    return failed;
}

typedef struct {
    VmAddressState* state;
    volatile uint32_t* start;
    volatile uint32_t* stop;
    volatile uint32_t* pin_count;
    volatile uint32_t* rejected_count;
} VmPinWorker;

static void* pin_worker(void* context) {
    VmPinWorker* worker = (VmPinWorker*)context;
    while (__atomic_load_n(worker->start, __ATOMIC_ACQUIRE) == 0) {
    }
    while (__atomic_load_n(worker->stop, __ATOMIC_ACQUIRE) == 0) {
        if (vm_address_pin(worker->state) == NEVA_STATUS_OK) {
            __atomic_fetch_add(worker->pin_count, 1U, __ATOMIC_RELAXED);
            vm_address_unpin(worker->state);
        } else {
            __atomic_fetch_add(worker->rejected_count, 1U, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

static int test_address_state_lifetime(void) {
    enum { WORKER_COUNT = 4 };
    vm_area_pool_init();
    VmAddressState state;
    vm_address_state_init(&state);
    int failed = 0;

    failed += expect(vm_address_pin(&state) == NEVA_STATUS_OK,
                     "address state accepts a live pin");
    failed += expect(vm_address_begin_destroy(&state) == NEVA_STATUS_BUSY,
                     "destroy reports an outstanding pin");
    failed += expect(vm_address_pin(&state) == NEVA_STATUS_NOT_FOUND,
                     "destroying state rejects new pins");
    failed += expect(vm_address_finish_destroy(&state) == NEVA_STATUS_BUSY,
                     "finish cannot reclaim a pinned address state");
    vm_address_unpin(&state);
    failed += expect(vm_address_begin_destroy(&state) == NEVA_STATUS_OK,
                     "destroy becomes ready after pins drain");
    failed += expect(vm_address_finish_destroy(&state) == NEVA_STATUS_OK,
                     "finish destroys an unpinned address state");
    failed += expect(vm_address_pin(&state) == NEVA_STATUS_NOT_FOUND,
                     "destroyed state rejects pins");

    vm_address_state_init(&state);
    volatile uint32_t start = 0;
    volatile uint32_t stop = 0;
    volatile uint32_t pin_count = 0;
    volatile uint32_t rejected_count = 0;
    pthread_t threads[WORKER_COUNT];
    VmPinWorker workers[WORKER_COUNT];
    for (size_t i = 0; i < WORKER_COUNT; i++) {
        workers[i] = (VmPinWorker) {
            .state = &state,
            .start = &start,
            .stop = &stop,
            .pin_count = &pin_count,
            .rejected_count = &rejected_count,
        };
        failed += expect(pthread_create(&threads[i], NULL, pin_worker,
                                        &workers[i]) == 0,
                         "create address pin worker");
    }
    __atomic_store_n(&start, 1U, __ATOMIC_RELEASE);
    while (__atomic_load_n(&pin_count, __ATOMIC_ACQUIRE) < 1000U) {
    }
    NevaStatus destroy_status = vm_address_begin_destroy(&state);
    failed += expect(destroy_status == NEVA_STATUS_OK
                         || destroy_status == NEVA_STATUS_BUSY,
                     "concurrent destroy starts");
    while (__atomic_load_n(&rejected_count, __ATOMIC_ACQUIRE) < WORKER_COUNT) {
    }
    __atomic_store_n(&stop, 1U, __ATOMIC_RELEASE);
    for (size_t i = 0; i < WORKER_COUNT; i++) {
        failed += expect(pthread_join(threads[i], NULL) == 0,
                         "join address pin worker");
    }
    failed += expect(vm_address_begin_destroy(&state) == NEVA_STATUS_OK,
                     "concurrent pins drain after destruction starts");
    failed += expect(vm_address_finish_destroy(&state) == NEVA_STATUS_OK,
                     "finish destroys the drained concurrent state");
    failed += expect(state.lifetime_state == 0,
                     "finish consumes the owner reference");
    return failed;
}

static int test_owned_remove_and_fork_clone(void) {
    vm_area_pool_init();
    VmAreaMap parent;
    VmAreaMap child;
    vm_area_map_init(&parent);
    vm_area_map_init(&child);
    int failed = 0;

    VmAreaSpec stack = anonymous_area(USER_STACK_BASE, USER_STACK_TOP,
                                      VM_OWNER_STACK);
    stack.kind = VM_AREA_STACK;
    stack.attributes = VM_AREA_GROW_DOWN | VM_AREA_RESERVED;
    failed += expect(vm_area_insert(&parent, &stack) == NEVA_STATUS_OK,
                     "insert inheritable reserved stack");

    VmAreaSpec ipc = anonymous_area(USER_IPCBUF_BASE,
                                    USER_IPCBUF_BASE + USER_PAGE_SIZE,
                                    VM_OWNER_IPC_WINDOW);
    ipc.map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK;
    ipc.kind = VM_AREA_IPC_WINDOW;
    ipc.attributes = VM_AREA_LOCKED | VM_AREA_RESERVED;
    ipc.object = &parent;
    failed += expect(vm_area_insert(&parent, &ipc) == NEVA_STATUS_OK,
                     "insert non-inheritable IPC window");

    failed += expect(vm_area_clone_inheritable(&child, &parent) == NEVA_STATUS_OK,
                     "clone inheritable VMAs");
    failed += expect(vm_area_find(&child, USER_STACK_BASE) != NULL,
                     "fork clone retains stack VMA");
    failed += expect(vm_area_find(&child, USER_IPCBUF_BASE) == NULL,
                     "fork clone omits DONTFORK VMA");
    failed += expect(vm_area_remove(&child, USER_STACK_BASE, USER_STACK_TOP)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "ordinary removal rejects cloned reservation");
    failed += expect(vm_area_remove_owned(&child, USER_STACK_BASE, USER_STACK_TOP,
                                          VM_AREA_STACK, VM_OWNER_ARGV)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "typed removal rejects the wrong owner");
    failed += expect(vm_area_remove_owned(&child, USER_STACK_BASE, USER_STACK_TOP,
                                          VM_AREA_STACK, VM_OWNER_STACK)
                         == NEVA_STATUS_OK,
                     "typed removal releases owned reservation");
    failed += expect(vm_area_find(&child, USER_STACK_BASE) == NULL,
                     "owned reservation is gone");

    vm_area_map_destroy(&child);
    vm_area_map_destroy(&parent);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "clone test returns every node");
    return failed;
}

static int test_object_backing_lifecycle(void) {
    vm_area_pool_init();
    VmAreaMap parent;
    VmAreaMap child;
    vm_area_map_init(&parent);
    vm_area_map_init(&child);
    int object_marker = 0;
    VmAreaBacking backing;
    vm_area_backing_init(&backing, &object_marker, test_backing_destroy);
    g_backing_destroy_count = 0;
    g_backing_destroyed_object = NULL;
    int failed = 0;

    VmAreaSpec area = {
        .start = TEST_PAGE(0),
        .end = TEST_PAGE(4),
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = &object_marker,
        .accounting = &backing,
        .owner_id = 700,
    };
    VmAreaSpec invalid = area;
    invalid.accounting = NULL;
    failed += expect(vm_area_insert(&parent, &invalid)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "object VMA requires durable backing ownership");
    failed += expect(vm_area_insert(&parent, &area) == NEVA_STATUS_OK
                     && vm_area_backing_reference_count(&backing) == 1,
                     "object mmap publishes one backing owner");
    failed += expect(vm_area_remove(&parent, TEST_PAGE(1), TEST_PAGE(3))
                         == NEVA_STATUS_OK
                     && parent.area_count == 2
                     && vm_area_backing_reference_count(&backing) == 2,
                     "middle unmap transfers ownership to both surviving VMAs");
    failed += expect(vm_area_clone_inheritable(&child, &parent)
                         == NEVA_STATUS_OK
                     && child.area_count == 2
                     && vm_area_backing_reference_count(&backing) == 4,
                     "fork clone retains every inherited object VMA");

    vm_area_map_destroy(&parent);
    failed += expect(vm_area_backing_reference_count(&backing) == 2
                     && g_backing_destroy_count == 0,
                     "parent teardown preserves child mapping ownership");
    vm_area_map_destroy(&child);
    failed += expect(vm_area_backing_reference_count(&backing) == 0
                     && g_backing_destroy_count == 0,
                     "final VMA release defers object destruction");
    vm_area_backing_reap_deferred();
    failed += expect(g_backing_destroy_count == 1
                     && g_backing_destroyed_object == &object_marker,
                     "safe reaper destroys the mapped object exactly once");
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "object lifecycle returns every VMA node");

    VmAreaBacking unpublished;
    vm_area_backing_init(&unpublished, &parent, test_backing_destroy);
    vm_area_backing_discard(&unpublished);
    failed += expect(g_backing_destroy_count == 2
                     && g_backing_destroyed_object == &parent,
                     "unpublished mapping rollback destroys its owner directly");
    vm_area_backing_discard(&unpublished);
    failed += expect(g_backing_destroy_count == 2,
                     "mapping rollback destruction is one shot");
    return failed;
}

static int test_protect_and_retained_transactions(void) {
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    VmAreaSpec area = anonymous_area(TEST_PAGE(0), TEST_PAGE(4), 77);
    int failed = 0;
    failed += expect(vm_area_insert(&map, &area) == NEVA_STATUS_OK,
                     "insert protection source");

    size_t before_prepare = vm_area_pool_available();
    VmAreaProtection protection = { 0 };
    failed += expect(vm_area_protect_prepare(
                         &map, TEST_PAGE(1), TEST_PAGE(3), VM_PROT_READ,
                         &protection) == NEVA_STATUS_OK,
                     "prepare two-sided protection split");
    failed += expect(map.area_count == 1
                     && vm_area_pool_available() + 2 == before_prepare,
                     "protection prepare reserves both split nodes");
    vm_area_protect_cancel(&protection);
    failed += expect(map.area_count == 1
                     && vm_area_pool_available() == before_prepare,
                     "protection cancel restores metadata pool");

    failed += expect(vm_area_protect_prepare(
                         &map, TEST_PAGE(1), TEST_PAGE(3), VM_PROT_READ,
                         &protection) == NEVA_STATUS_OK,
                     "prepare protection commit");
    vm_area_protect_commit(&protection);
    failed += expect(map.area_count == 3
                     && map.head->prot == (VM_PROT_READ | VM_PROT_WRITE)
                     && map.head->next->prot == VM_PROT_READ
                     && map.head->next->next->prot
                         == (VM_PROT_READ | VM_PROT_WRITE),
                     "protection commit splits and changes only target");
    failed += expect(vm_area_protect_prepare(
                         &map, TEST_PAGE(0), TEST_PAGE(4),
                         VM_PROT_READ | VM_PROT_WRITE, &protection)
                         == NEVA_STATUS_OK,
                     "prepare whole-range protection restore");
    vm_area_protect_commit(&protection);
    failed += expect(map.area_count == 1
                     && map.head->prot == (VM_PROT_READ | VM_PROT_WRITE),
                     "protection restore coalesces matching splits");
    failed += expect(vm_area_protect_prepare(
                         &map, TEST_PAGE(4), TEST_PAGE(5), VM_PROT_READ,
                         &protection) == NEVA_STATUS_NOT_FOUND,
                     "protection rejects holes");

    VmRetainedReservation retained = { 0 };
    size_t retained_before = vm_retained_pool_available();
    failed += expect(vm_retained_reserve(3, &retained) == NEVA_STATUS_OK
                     && retained.count == 3
                     && vm_retained_pool_available() + 3 == retained_before,
                     "reserve retained-page metadata transactionally");
    VmAddressState state;
    vm_address_state_init(&state);
    failed += expect(vm_retained_publish(&state, &retained,
                                         TEST_PAGE(2), 0x42000000)
                         == NEVA_STATUS_OK
                     && vm_retained_publish(&state, &retained,
                                            TEST_PAGE(0), 0x41000000)
                         == NEVA_STATUS_OK,
                     "publish retained pages in sorted order");
    failed += expect(vm_retained_find(&state, TEST_PAGE(0)) == 0x41000000
                     && vm_retained_find(&state, TEST_PAGE(2)) == 0x42000000,
                     "find retained physical ownership");
    failed += expect(vm_retained_take(&state, TEST_PAGE(0)) == 0x41000000
                     && vm_retained_find(&state, TEST_PAGE(0)) == 0,
                     "take retained page transfers ownership");
    failed += expect(vm_retained_take(&state, TEST_PAGE(2)) == 0x42000000,
                     "take second retained page");
    vm_retained_cancel(&retained);
    failed += expect(vm_retained_pool_available() == retained_before,
                     "retained transaction returns every metadata node");

    size_t retained_capacity = vm_retained_pool_available();
    VmRetainedReservation exhausted = { 0 };
    VmRetainedReservation rejected = { 0 };
    failed += expect(vm_retained_reserve(retained_capacity, &exhausted)
                         == NEVA_STATUS_OK
                     && vm_retained_pool_available() == 0,
                     "exhaust retained metadata pool exactly");
    failed += expect(vm_retained_reserve(1, &rejected)
                         == NEVA_STATUS_NO_MEMORY
                     && rejected.nodes == NULL && rejected.count == 0,
                     "retained metadata exhaustion rolls back reservation");
    vm_retained_cancel(&exhausted);
    failed += expect(vm_retained_pool_available() == retained_capacity,
                     "retained exhaustion returns every node");

    vm_area_map_destroy(&map);
    return failed;
}

static int test_fork_clone_pool_rollback(void) {
    vm_area_pool_init();
    enum { FILLER_MAPS = (VM_GLOBAL_AREA_NODES / VM_MAX_AREAS_PER_PROCESS) - 1U };
    VmAreaMap source;
    VmAreaMap destination;
    VmAreaMap fillers[FILLER_MAPS];
    vm_area_map_init(&source);
    vm_area_map_init(&destination);
    for (size_t i = 0; i < FILLER_MAPS; i++) vm_area_map_init(&fillers[i]);
    int object_marker = 0;
    VmAreaBacking object_backing;
    vm_area_backing_init(&object_backing, &object_marker,
                         test_backing_destroy);
    g_backing_destroy_count = 0;
    g_backing_destroyed_object = NULL;
    int failed = 0;

    for (size_t area = 0; area < VM_MAX_AREAS_PER_PROCESS; area++) {
        VmAreaSpec spec = anonymous_area(TEST_PAGE(area * 2),
                                         TEST_PAGE(area * 2 + 1), area + 1);
        if (area == 0) {
            spec.map_flags &= ~VM_MAP_ANONYMOUS;
            spec.kind = VM_AREA_VM_OBJECT;
            spec.object = &object_marker;
            spec.accounting = &object_backing;
        }
        failed += expect(vm_area_insert(&source, &spec) == NEVA_STATUS_OK,
                         "fill fork source map");
    }
    for (size_t map = 0; map < FILLER_MAPS; map++) {
        size_t count = map == FILLER_MAPS - 1U ? (VM_MAX_AREAS_PER_PROCESS - 10U)
                                               : VM_MAX_AREAS_PER_PROCESS;
        for (size_t area = 0; area < count; area++) {
            VmAreaSpec spec = anonymous_area(TEST_PAGE(area * 2),
                                             TEST_PAGE(area * 2 + 1),
                                             area + map + 100);
            failed += expect(vm_area_insert(&fillers[map], &spec)
                                 == NEVA_STATUS_OK,
                             "reserve clone rollback nodes");
        }
    }
    failed += expect(vm_area_pool_available() == 10,
                     "leave a partial clone allocation window");
    failed += expect(vm_area_clone_inheritable(&destination, &source)
                         == NEVA_STATUS_NO_MEMORY,
                     "fork clone reports metadata exhaustion");
    failed += expect(destination.head == NULL && destination.area_count == 0,
                     "failed fork clone rolls back every partial node");
    failed += expect(vm_area_pool_available() == 10,
                     "failed clone returns reserved temporary nodes");
    failed += expect(vm_area_backing_reference_count(&object_backing) == 1
                     && g_backing_destroy_count == 0,
                     "failed clone restores object backing ownership");

    vm_area_map_destroy(&destination);
    vm_area_map_destroy(&source);
    for (size_t i = 0; i < FILLER_MAPS; i++) vm_area_map_destroy(&fillers[i]);
    vm_area_backing_reap_deferred();
    failed += expect(g_backing_destroy_count == 1
                     && g_backing_destroyed_object == &object_marker,
                     "rollback source releases object backing exactly once");
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "clone rollback test returns every node");
    return failed;
}

static uint32_t random_next(uint32_t* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state;
}

static int test_randomized_reference_model(void) {
    enum { MODEL_PAGES = 128, OPERATIONS = 10000 };
    uint8_t present[MODEL_PAGES] = { 0 };
    uint32_t random_state = 0x4e657661U;
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    int failed = 0;

    for (size_t operation = 0; operation < OPERATIONS; operation++) {
        size_t page = random_next(&random_state) % MODEL_PAGES;
        if ((random_next(&random_state) & 1U) == 0) {
            VmAreaSpec spec = anonymous_area(TEST_PAGE(page), TEST_PAGE(page + 1), 55);
            NevaStatus status = vm_area_insert(&map, &spec);
            NevaStatus expected = present[page]
                ? NEVA_STATUS_ALREADY_EXISTS : NEVA_STATUS_OK;
            failed += expect(status == expected, "random insert matches reference");
            if (status == NEVA_STATUS_OK) present[page] = 1;
        } else {
            NevaStatus status = vm_area_remove(&map, TEST_PAGE(page), TEST_PAGE(page + 1));
            failed += expect(status == NEVA_STATUS_OK, "random remove succeeds");
            present[page] = 0;
        }
        failed += expect(vm_area_check_invariants(&map) == 0,
                         "random operation preserves invariants");
        for (size_t check = 0; check < MODEL_PAGES; check++) {
            int mapped = vm_area_find(&map, TEST_PAGE(check)) != NULL;
            if (mapped != present[check]) {
                failed += expect(0, "random map matches reference occupancy");
                break;
            }
        }
        if (failed != 0) break;
    }

    vm_area_map_destroy(&map);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "random test returns every node");
    return failed;
}

static int test_fault_claim_cancellation(void) {
    vm_area_pool_init();
    VmAddressState state;
    vm_address_state_init(&state);
    size_t retained_before = vm_retained_pool_available();
    uint64_t first_claim = 0;
    uint64_t second_claim = 0;
    int failed = 0;
    failed += expect(vm_fault_page_claim(&state, TEST_PAGE(0), &first_claim)
                         == NEVA_STATUS_OK
                     && first_claim != 0,
                     "first-touch claim publishes one owner");
    failed += expect(vm_fault_page_claim(&state, TEST_PAGE(0), &second_claim)
                         == NEVA_STATUS_BUSY,
                     "concurrent first touch observes the winner");
    failed += expect(vm_fault_page_cancel_range(
                         &state, TEST_PAGE(0), TEST_PAGE(1)) == 1,
                     "unmap cancels an in-flight first touch");
    failed += expect(vm_fault_page_claim(&state, TEST_PAGE(0), &second_claim)
                         == NEVA_STATUS_OK
                     && second_claim != first_claim,
                     "remap receives a fresh fault claim generation");
    failed += expect(vm_fault_page_release(
                         &state, TEST_PAGE(0), first_claim) == 0,
                     "stale fault winner cannot release remapped claim");
    failed += expect(vm_fault_page_release(
                         &state, TEST_PAGE(0), second_claim) == 1,
                     "current fault winner releases its claim");
    failed += expect(vm_retained_pool_available() == retained_before,
                     "fault claim cancellation restores metadata baseline");
    return failed;
}

static int test_executable_address_policy(void) {
    vm_area_pool_init();
    VmAddressState state;
    vm_address_state_init(&state);
    VmAreaSpec image = {
        .start = USER_CODE_BASE, .end = USER_CODE_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_EXEC, .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .kind = VM_AREA_IMAGE, .attributes = VM_AREA_RESERVED,
    };
    int failed = expect(vm_area_insert(&state.areas, &image) == NEVA_STATUS_OK,
                        "insert nonresident executable image policy");
    failed += expect(vm_address_executable(&state, image.start)
        && vm_address_executable(&state, image.end - 1)
        && !vm_address_executable(&state, image.end)
        && !vm_address_executable(&state, 0)
        && !vm_address_executable(&state, USER_STACK_TOP),
        "execute permission uses VMA bounds without a resident PTE");
    VmAreaSpec non_executable = image;
    non_executable.start = image.end;
    non_executable.end += USER_PAGE_SIZE;
    non_executable.prot = VM_PROT_READ;
    failed += expect(vm_area_insert(&state.areas, &non_executable) == NEVA_STATUS_OK,
                     "insert NX image with an RX maximum");
    failed += expect(!vm_address_executable(&state, non_executable.start),
                     "current NX overrides maximum RX");
    failed += expect(vm_address_begin_destroy(&state) == NEVA_STATUS_OK,
                     "execute query releases its address-space pin");
    failed += expect(!vm_address_executable(&state, image.start), "dying address space denies execute");
    vm_area_map_destroy(&state.areas);
    failed += expect(vm_address_finish_destroy(&state) == NEVA_STATUS_OK, "finish query fixture teardown");
    return failed;
}

static int test_image_relro_mprotect(void) {
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    int failed = 0;

    VmAreaSpec rw_image = {
        .start = USER_CODE_BASE,
        .end = USER_CODE_BASE + 3 * USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_IMAGE,
        .owner_id = 1,
    };
    failed += expect(vm_area_insert(&map, &rw_image) == NEVA_STATUS_OK,
                     "insert writable image segment for RELRO");

    VmAreaProtection protection = { 0 };
    failed += expect(vm_area_protect_prepare(
                         &map, USER_CODE_BASE + USER_PAGE_SIZE,
                         USER_CODE_BASE + 2 * USER_PAGE_SIZE,
                         VM_PROT_READ, &protection) == NEVA_STATUS_OK,
                     "prepare sub-range RELRO downgrade");
    vm_area_protect_commit(&protection);
    failed += expect(map.area_count == 3
                     && map.head->prot == (VM_PROT_READ | VM_PROT_WRITE)
                     && map.head->next->prot == VM_PROT_READ
                     && map.head->next->max_prot
                         == (VM_PROT_READ | VM_PROT_WRITE)
                     && (map.head->next->attributes & VM_AREA_RESERVED) != 0
                     && map.head->next->next->prot
                         == (VM_PROT_READ | VM_PROT_WRITE),
                     "RELRO downgrade splits and preserves max_prot/reserved");

    failed += expect(vm_area_protect_prepare(
                         &map, USER_CODE_BASE + USER_PAGE_SIZE,
                         USER_CODE_BASE + 2 * USER_PAGE_SIZE,
                         VM_PROT_READ | VM_PROT_WRITE, &protection)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "RELRO rejects restoring write permission");
    failed += expect(vm_area_protect_prepare(
                         &map, USER_CODE_BASE,
                         USER_CODE_BASE + USER_PAGE_SIZE,
                         VM_PROT_NONE, &protection) == NEVA_STATUS_ACCESS_DENIED,
                     "RELRO rejects VM_PROT_NONE on image");
    failed += expect(vm_area_protect_prepare(
                         &map, USER_CODE_BASE,
                         USER_CODE_BASE + USER_PAGE_SIZE,
                         VM_PROT_READ | VM_PROT_EXEC, &protection)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "RELRO rejects VM_PROT_EXEC on image");

    VmAreaSpec heap = {
        .start = USER_CODE_BASE + 3 * USER_PAGE_SIZE,
        .end = USER_CODE_BASE + 4 * USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_HEAP,
        .owner_id = VM_OWNER_HEAP,
    };
    failed += expect(vm_area_insert(&map, &heap) == NEVA_STATUS_OK,
                     "insert heap area");
    failed += expect(vm_area_protect_prepare(
                         &map, heap.start, heap.end, VM_PROT_READ, &protection)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "mprotect rejects VM_AREA_HEAP");

    vm_area_map_destroy(&map);
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "RELRO test returns every node");
    return failed;
}

static int test_retained_and_area_scaling(void) {
    enum { SCALING_PAGES = 2048, SCALING_AREAS = 512 };
    vm_area_pool_init();
    VmAddressState state;
    vm_address_state_init(&state);
    size_t retained_before = vm_retained_pool_available();
    int failed = 0;

    VmRetainedReservation reservation = { 0 };
    failed += expect(vm_retained_reserve(SCALING_PAGES, &reservation)
                         == NEVA_STATUS_OK,
                     "reserve 2048 retained nodes");
    for (size_t i = 0; i < SCALING_PAGES; i++) {
        uintptr_t va = TEST_PAGE(i);
        uintptr_t pa = (uintptr_t)(0x80000000ULL + (i + 1U) * USER_PAGE_SIZE);
        failed += expect(vm_retained_publish(&state, &reservation, va, pa)
                             == NEVA_STATUS_OK,
                         "publish scaling retained page");
    }
    failed += expect(state.retained_count == SCALING_PAGES
                     && state.retained_bucket_mask
                            == VM_RETAINED_DYNAMIC_BUCKETS - 1U,
                     "retained hash table upgraded to dynamic buckets");
    for (size_t i = 0; i < SCALING_PAGES; i++) {
        uintptr_t expected_pa =
            (uintptr_t)(0x80000000ULL + (i + 1U) * USER_PAGE_SIZE);
        failed += expect(vm_retained_find(&state, TEST_PAGE(i)) == expected_pa,
                         "find scaling retained page");
    }

    uint64_t claim = 0;
    uintptr_t claim_va = TEST_PAGE(SCALING_PAGES + 2U);
    failed += expect(vm_fault_page_claim(&state, claim_va, &claim)
                         == NEVA_STATUS_OK,
                     "claim page above scaling table");
    failed += expect(state.faulting_count == 1U, "faulting count tracks claim");
    failed += expect(vm_fault_page_cancel_range(
                         &state, claim_va, claim_va + USER_PAGE_SIZE) == 1U,
                     "small cancel range cancels claim via hash");
    failed += expect(state.faulting_count == 0U, "faulting count returns to 0");

    for (size_t i = 0; i < SCALING_PAGES; i++) {
        uintptr_t expected_pa =
            (uintptr_t)(0x80000000ULL + (i + 1U) * USER_PAGE_SIZE);
        failed += expect(vm_retained_take(&state, TEST_PAGE(i)) == expected_pa,
                         "take scaling retained page");
    }
    failed += expect(state.retained_count == 0U
                     && state.retained_pages == NULL
                     && state.retained_buckets == state.retained_inline_buckets,
                     "draining returns dynamic table to pool");
    failed += expect(vm_retained_pool_available() == retained_before,
                     "scaling retained nodes returned");

    for (size_t i = 0; i < SCALING_AREAS; i++) {
        VmAreaSpec spec = anonymous_area(TEST_PAGE(i * 2U),
                                         TEST_PAGE(i * 2U + 1U),
                                         (uint64_t)(i + 1U));
        failed += expect(vm_area_insert(&state.areas, &spec) == NEVA_STATUS_OK,
                         "insert scaling VMA");
    }
    failed += expect(state.areas.find_index_count > 0U,
                     "area skip index built");
    failed += expect(vm_area_check_invariants(&state.areas) == 0,
                     "scaling VMA invariants hold");
    failed += expect(vm_area_find(&state.areas, TEST_PAGE(0) - USER_PAGE_SIZE)
                         == NULL,
                     "find before first VMA returns NULL");
    for (size_t i = 0; i < SCALING_AREAS; i++) {
        const VmArea* area = vm_area_find(&state.areas, TEST_PAGE(i * 2U));
        failed += expect(area != NULL && area->owner_id == (uint64_t)(i + 1U),
                         "find scaling VMA via index");
        failed += expect(
            vm_area_find(&state.areas, TEST_PAGE(i * 2U + 1U)) == NULL,
            "find scaling gap returns NULL");
    }
    failed += expect(vm_address_begin_destroy(&state) == NEVA_STATUS_OK
                     && vm_address_finish_destroy(&state) == NEVA_STATUS_OK,
                     "destroy scaling address state");
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "scaling VMA nodes returned");
    return failed;
}

static int test_dynamic_stack_growth(void) {
    int failed = 0;
    vm_area_pool_init();
    VmAddressState state = { 0 };
    vm_address_state_init(&state);

    VmAreaSpec guard = {
        .start = USER_STACK_GUARD_BASE,
        .end = USER_STACK_BASE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_NONE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_GUARD,
        .owner_id = VM_OWNER_STACK_GUARD,
    };
    VmAreaSpec stack = {
        .start = USER_STACK_BASE,
        .end = USER_STACK_TOP,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_GROW_DOWN | VM_AREA_RESERVED,
        .kind = VM_AREA_STACK,
        .owner_id = VM_OWNER_STACK,
    };
    failed += expect(vm_area_insert(&state.areas, &guard) == NEVA_STATUS_OK
                     && vm_area_insert(&state.areas, &stack) == NEVA_STATUS_OK,
                     "insert initial stack and guard");

    uintptr_t min_base = USER_STACK_TOP - USER_STACK_MAX_BYTES;
    uintptr_t target = USER_STACK_BASE - 4 * USER_PAGE_SIZE;
    const VmArea* grown = NULL;
    failed += expect(
        vm_area_grow_stack_down(&state.areas, target, min_base, &grown)
            == NEVA_STATUS_OK
        && grown != NULL && grown->start == target && grown->end == USER_STACK_TOP,
        "stack grows downward into stack gap");
    const VmArea* moved_guard = vm_area_find(&state.areas, target - USER_PAGE_SIZE);
    failed += expect(moved_guard != NULL
                     && moved_guard->kind == VM_AREA_GUARD
                     && moved_guard->owner_id == VM_OWNER_STACK_GUARD
                     && moved_guard->start == target - USER_PAGE_SIZE
                     && moved_guard->end == target,
                     "4 KiB guard page slides below grown stack");
    failed += expect(vm_area_check_invariants(&state.areas) == 0,
                     "grown stack invariants hold");

    // Verify rejection below min_stack_base (preserves permanent guard below limit)
    failed += expect(
        vm_area_grow_stack_down(&state.areas, min_base - USER_PAGE_SIZE,
                                min_base, &grown)
            == NEVA_STATUS_INVALID_ARGUMENT,
        "growth below min stack base rejected");

    // Verify fork clones the grown stack and slid guard cleanly
    VmAddressState child = { 0 };
    vm_address_state_init(&child);
    failed += expect(
        vm_area_clone_inheritable(&child.areas, &state.areas) == NEVA_STATUS_OK
        && vm_area_check_invariants(&child.areas) == 0
        && vm_area_find(&child.areas, target) != NULL
        && vm_area_find(&child.areas, target - USER_PAGE_SIZE) != NULL,
        "fork clones grown stack and guard");

    failed += expect(vm_address_begin_destroy(&child) == NEVA_STATUS_OK
                     && vm_address_finish_destroy(&child) == NEVA_STATUS_OK
                     && vm_address_begin_destroy(&state) == NEVA_STATUS_OK
                     && vm_address_finish_destroy(&state) == NEVA_STATUS_OK,
                     "destroy dynamic stack states");
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "dynamic stack test returns every node");
    return failed;
}

static int test_mmap_aslr_jitter(void) {
    const uint32_t private_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT;
    vm_area_pool_init();
    VmAreaMap map;
    vm_area_map_init(&map);
    int failed = 0;

    g_test_prng_state = 0x123456789ABCDEF0ULL;
    g_test_prng_active = 1;

    // Repeated unhinted selections produce non-deterministic, page-aligned,
    // non-overlapping addresses strictly within [USER_MMAP_BASE, USER_MMAP_TOP).
    uintptr_t first = 0;
    uintptr_t saw_non_top = 0;
    uintptr_t distinct = 0;
    uintptr_t prev = 0;
    for (size_t i = 0; i < 64U; i++) {
        uintptr_t selected = 0;
        NevaStatus st = vm_mmap_select_range(
            &map, 0, 2 * USER_PAGE_SIZE, private_flags, &selected);
        failed += expect(st == NEVA_STATUS_OK
                         && (selected & (USER_PAGE_SIZE - 1)) == 0
                         && selected >= USER_MMAP_BASE
                         && selected + 2 * USER_PAGE_SIZE <= USER_MMAP_TOP,
                         "jittered mmap selection is aligned and in arena");
        if (i == 0) first = selected;
        if (selected != USER_MMAP_TOP - 2 * USER_PAGE_SIZE) saw_non_top++;
        if (i > 0 && selected != prev) distinct++;
        prev = selected;

        VmAreaSpec area = anonymous_area(selected, selected + 2 * USER_PAGE_SIZE,
                                         1000U + i);
        failed += expect(vm_area_insert(&map, &area) == NEVA_STATUS_OK,
                         "insert jittered mmap area without overlap");
    }
    failed += expect(first != 0 && saw_non_top > 0 && distinct >= 60U,
                     "mmap ASLR jitter produces varied non-top addresses");
    failed += expect(vm_area_check_invariants(&map) == 0,
                     "jittered mmap VMA invariants hold");

    // Explicit free hint and FIXED_NOREPLACE bypass ASLR jitter.
    uintptr_t explicit_hint = USER_MMAP_BASE + 16 * USER_PAGE_SIZE;
    uintptr_t selected = 0;
    failed += expect(vm_mmap_select_range(&map, explicit_hint, USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_OK
                     && selected == explicit_hint,
                     "free hint is honored without ASLR jitter");
    failed += expect(vm_mmap_select_range(&map, explicit_hint, USER_PAGE_SIZE,
                                          private_flags | VM_MAP_FIXED_NOREPLACE,
                                          &selected)
                         == NEVA_STATUS_OK
                     && selected == explicit_hint,
                     "fixed mmap is honored without ASLR jitter");
    vm_area_map_destroy(&map);

    // Fallback when jittered sub-arena is full but space remains at top of arena.
    vm_area_map_init(&map);
    VmAreaSpec lower_block = anonymous_area(USER_MMAP_BASE,
                                            USER_MMAP_TOP - 8 * USER_PAGE_SIZE,
                                            2001U);
    failed += expect(vm_area_insert(&map, &lower_block) == NEVA_STATUS_OK,
                     "fill lower mmap arena leaving top 8 pages");
    failed += expect(vm_mmap_select_range(&map, 0, 4 * USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_OK
                     && selected >= USER_MMAP_TOP - 8 * USER_PAGE_SIZE
                     && selected + 4 * USER_PAGE_SIZE <= USER_MMAP_TOP,
                     "jitter falls back cleanly to remaining top space");
    vm_area_map_destroy(&map);

    // Full arena still reports NO_MEMORY under ASLR jitter.
    vm_area_map_init(&map);
    VmAreaSpec full = anonymous_area(USER_MMAP_BASE, USER_MMAP_TOP, 2002U);
    failed += expect(vm_area_insert(&map, &full) == NEVA_STATUS_OK,
                     "fill arena for exhaustion under jitter");
    failed += expect(vm_mmap_select_range(&map, 0, USER_PAGE_SIZE,
                                          private_flags, &selected)
                         == NEVA_STATUS_NO_MEMORY,
                     "exhausted arena returns NO_MEMORY with jitter enabled");
    vm_area_map_destroy(&map);

    g_test_prng_active = 0;
    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "mmap ASLR jitter test returns every node");
    return failed;
}

// Include real sys_vm.c so vm_test verifies VM_MAP_FIXED atomic overwrite and
// private anonymous mremap(MAYMOVE | FIXED) with COW & retained-page moves.
#include "../../core/sys_vm.c"

typedef struct {
    uintptr_t va;
    uintptr_t pa;
    uint64_t flags;
    uint32_t refcount;
} TestMmuSlot;

#define TEST_MMU_SLOTS 64U
static TestMmuSlot g_test_mmu[TEST_MMU_SLOTS];
static uint32_t g_test_icache_syncs;
static int g_test_fail_prepare_tables;

static TestMmuSlot* test_mmu_find(uintptr_t va) {
    for (uint32_t i = 0U; i < TEST_MMU_SLOTS; i++) {
        if (g_test_mmu[i].pa != 0 && g_test_mmu[i].va == va) {
            return &g_test_mmu[i];
        }
    }
    return NULL;
}

static void test_mmu_reset(void) {
    memset(g_test_mmu, 0, sizeof(g_test_mmu));
    g_test_icache_syncs = 0U;
    g_test_fail_prepare_tables = 0;
}

static void test_mmu_install(uintptr_t va, uintptr_t pa, uint64_t flags,
                             uint32_t refcount) {
    for (uint32_t i = 0U; i < TEST_MMU_SLOTS; i++) {
        if (g_test_mmu[i].pa == 0) {
            g_test_mmu[i] = (TestMmuSlot){
                .va = va, .pa = pa, .flags = flags, .refcount = refcount,
            };
            return;
        }
    }
}

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    if (object && object->ref_count > 0) object->ref_count--;
}

NevaObject* process_handle_acquire_typed(NevaThread* thread,
                                         neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    (void)thread; (void)handle; (void)required_rights;
    (void)expected_type; (void)rights_out;
    return NULL;
}

VmAreaBacking* vm_object_mapping_backing_create_owned(VmObject* object) {
    (void)object;
    return NULL;
}

static uintptr_t g_test_cow_pa_refcount_pa;
static uint32_t g_test_cow_pa_refcount_val;

uint32_t pmm_frame_refcount(uintptr_t paddr) {
    if (g_test_cow_pa_refcount_pa != 0 && paddr == g_test_cow_pa_refcount_pa) {
        return g_test_cow_pa_refcount_val;
    }
    for (uint32_t i = 0U; i < TEST_MMU_SLOTS; i++) {
        if (g_test_mmu[i].pa == paddr && g_test_mmu[i].refcount > 0) {
            return g_test_mmu[i].refcount;
        }
    }
    return 1U;
}

int pmm_frame_mapping_release(uintptr_t paddr) {
    (void)paddr;
    return 0;
}

uint64_t mmu_private_page_flags(uintptr_t physical, VmProt prot) {
    if ((prot & VM_PROT_EXEC) != 0) return PTE_USER_PRIVATE_RX;
    if ((prot & VM_PROT_WRITE) != 0) {
        return pmm_frame_refcount(physical) > 1U
            ? (PTE_USER_PRIVATE_RO | PTE_SW_COW) : PTE_USER_PRIVATE_RW;
    }
    return PTE_USER_PRIVATE_RO;
}

uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t vaddr) {
    (void)as;
    TestMmuSlot* slot = test_mmu_find(vaddr);
    return slot ? slot->pa : 0U;
}

int mmu_prepare_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    (void)as; (void)start; (void)end;
    return g_test_fail_prepare_tables ? -1 : 0;
}

void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start,
                                 uintptr_t end) {
    (void)as; (void)start; (void)end;
}

void mmu_unmap_range(AddressSpace* as, uintptr_t start, uintptr_t end) {
    for (uint32_t i = 0U; i < TEST_MMU_SLOTS; i++) {
        if (g_test_mmu[i].pa != 0 && g_test_mmu[i].va >= start
            && g_test_mmu[i].va < end) {
            if (as) {
                vm_quota_dematerialize(&as->vm, g_test_mmu[i].va);
                vm_quota_resident_release(&as->vm);
            }
            g_test_mmu[i].pa = 0;
            g_test_mmu[i].va = 0;
        }
    }
}

void mmu_remap_private_range(AddressSpace* as, uintptr_t start, uintptr_t end,
                             VmProt prot) {
    (void)as;
    for (uint32_t i = 0U; i < TEST_MMU_SLOTS; i++) {
        if (g_test_mmu[i].pa != 0 && g_test_mmu[i].va >= start
            && g_test_mmu[i].va < end) {
            g_test_mmu[i].flags = mmu_private_page_flags(
                g_test_mmu[i].pa, prot);
        }
    }
}

uintptr_t mmu_hide_private_page(AddressSpace* as, uintptr_t vaddr) {
    (void)as;
    TestMmuSlot* slot = test_mmu_find(vaddr);
    if (!slot) return 0U;
    uintptr_t pa = slot->pa;
    slot->va = 0;
    slot->pa = 0;
    return pa;
}

int mmu_restore_private_page(AddressSpace* as, uintptr_t vaddr,
                             uintptr_t paddr, uint64_t flags) {
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    if (!area || area->kind != VM_AREA_ANONYMOUS) return -1;
    uint32_t refc = (flags & PTE_SW_COW) != 0 ? 2U : 1U;
    test_mmu_install(vaddr, paddr, flags, refc);
    return 0;
}

void mmu_sync_instruction_page(uintptr_t paddr) {
    (void)paddr;
    g_test_icache_syncs++;
}

static int test_map_fixed_and_private_mremap(void) {
    vm_area_pool_init();
    int failed = 0;

    // 1. VM_MAP_FIXED flag validation in ABI/layout.
    uintptr_t rounded = 0;
    failed += expect(vm_mmap_validate(
                         USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT
                             | VM_MAP_FIXED,
                         NEVA_INVALID_HANDLE, 0, &rounded) == NEVA_STATUS_OK
                     && rounded == USER_PAGE_SIZE,
                     "VM_MAP_FIXED accepted by vm_mmap_validate");
    failed += expect(vm_mmap_validate(
                         USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT
                             | (1U << 7),
                         NEVA_INVALID_HANDLE, 0, &rounded)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "unknown bit above VM_MAP_FIXED rejected");

    // 2. vm_area_replace_prepare/commit/cancel: middle split, quota delta,
    //    reserved/device rejection, and same-VMA double-split.
    failed += expect(vm_quota_system_init(2048, 2048) == NEVA_STATUS_OK,
                     "init test quota pool");
    VmAddressState state;
    vm_address_state_init(&state);
    VmAreaSpec initial = anonymous_area(TEST_PAGE(0), TEST_PAGE(6), 10U);
    failed += expect(vm_area_insert(&state.areas, &initial) == NEVA_STATUS_OK
                     && state.quota.reserved_pages == 6U
                     && state.quota.committed_private_pages == 6U,
                     "insert initial 6-page anonymous VMA");

    VmAreaSpec mid_none = {
        .start = TEST_PAGE(2),
        .end = TEST_PAGE(4),
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .attributes = VM_AREA_UNCOMMITTED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = TEST_PAGE(2),
    };
    VmAreaReplace rep = { 0 };
    failed += expect(vm_area_replace_prepare(&state.areas, &mid_none, 0, 0, 0,
                                             &rep) == NEVA_STATUS_OK,
                     "prepare middle overwrite");
    vm_area_replace_commit(&rep);
    failed += expect(state.areas.area_count == 3U
                     && state.areas.uncommitted_count == 1U
                     && state.quota.reserved_pages == 6U
                     && state.quota.committed_private_pages == 4U
                     && vm_area_check_invariants(&state.areas) == 0,
                     "middle overwrite splits and adjusts quota cleanly");

    int fake_dev_obj = 1;
    VmAreaSpec reserved_dev = {
        .start = TEST_PAGE(10),
        .end = TEST_PAGE(11),
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_DEVICE,
        .object = &fake_dev_obj,
        .owner_id = 999U,
    };
    failed += expect(vm_area_insert(&state.areas, &reserved_dev) == NEVA_STATUS_OK,
                     "insert reserved device VMA");
    VmAreaSpec clobber = anonymous_area(TEST_PAGE(10), TEST_PAGE(11), 888U);
    VmAreaReplace rep_denied = { 0 };
    failed += expect(vm_area_replace_prepare(&state.areas, &clobber, 0, 0, 0,
                                             &rep_denied) == NEVA_STATUS_ACCESS_DENIED,
                     "replace rejects reserved/device VMA");

    VmAreaSpec big = anonymous_area(TEST_PAGE(20), TEST_PAGE(26), 20U);
    failed += expect(vm_area_insert(&state.areas, &big) == NEVA_STATUS_OK,
                     "insert 6-page VMA for double-split");
    VmAreaSpec moved_in_same = anonymous_area(TEST_PAGE(24), TEST_PAGE(25), 24U);
    VmAreaReplace rep_split = { 0 };
    failed += expect(vm_area_replace_prepare(&state.areas, &moved_in_same, 1,
                                             TEST_PAGE(21), TEST_PAGE(22),
                                             &rep_split) == NEVA_STATUS_OK,
                     "prepare double-split move inside one VMA");
    vm_area_replace_commit(&rep_split);
    failed += expect(vm_area_check_invariants(&state.areas) == 0
                     && vm_area_find(&state.areas, TEST_PAGE(21)) == NULL
                     && vm_area_find(&state.areas, TEST_PAGE(24)) != NULL
                     && vm_area_find(&state.areas, TEST_PAGE(25)) != NULL,
                     "same-VMA double-split preserves invariants and slices");
    vm_area_map_destroy(&state.areas);

    // 3. Real sys_vm_mmap(VM_MAP_FIXED) + sys_vm_mremap(MAYMOVE | FIXED) with
    //    present private pages and COW shared pages!
    test_mmu_reset();
    AddressSpace as;
    memset(&as, 0, sizeof(as));
    vm_address_state_init(&as.vm);
    NevaThread proc = { .id = 50U, .address_space = &as };

    uintptr_t base = TEST_PAGE(40);
    int64_t mapped = sys_vm_mmap(
        &proc, base, 2U * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT | VM_MAP_FIXED,
        NEVA_INVALID_HANDLE, 0);
    failed += expect(mapped == (int64_t)base,
                     "sys_vm_mmap(VM_MAP_FIXED) maps at base");
    int64_t blocker = sys_vm_mmap(
        &proc, base + 2U * USER_PAGE_SIZE, USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT
            | VM_MAP_FIXED_NOREPLACE,
        NEVA_INVALID_HANDLE, 0);
    failed += expect(blocker == (int64_t)(base + 2U * USER_PAGE_SIZE),
                     "blocker mapping placed right after source");

    uintptr_t pa0 = 0x50000000ULL;
    uintptr_t pa1 = 0x50001000ULL;
    g_test_cow_pa_refcount_pa = (uint32_t)pa1;
    g_test_cow_pa_refcount_val = 2U;
    test_mmu_install(base, pa0, PTE_USER_PRIVATE_RW, 1U);
    test_mmu_install(base + USER_PAGE_SIZE, pa1,
                     PTE_USER_PRIVATE_RO | PTE_SW_COW, 2U);
    vm_quota_materialize(&as.vm, base);
    vm_quota_materialize(&as.vm, base + USER_PAGE_SIZE);
    (void)vm_quota_resident_acquire_batch(&as.vm, 2U);

    int64_t relocated = sys_vm_mremap(
        &proc, base, 2U * USER_PAGE_SIZE, 4U * USER_PAGE_SIZE,
        NEVA_MREMAP_MAYMOVE, 0);
    uintptr_t new_va = (uintptr_t)relocated;
    TestMmuSlot* moved0 = test_mmu_find(new_va);
    TestMmuSlot* moved1 = test_mmu_find(new_va + USER_PAGE_SIZE);
    failed += expect(relocated >= (int64_t)USER_MMAP_BASE
                     && new_va != base
                     && test_mmu_find(base) == NULL
                     && test_mmu_find(base + USER_PAGE_SIZE) == NULL
                     && moved0 != NULL && moved0->pa == pa0
                     && moved0->flags == PTE_USER_PRIVATE_RW
                     && moved1 != NULL && moved1->pa == pa1
                     && moved1->flags == (PTE_USER_PRIVATE_RO | PTE_SW_COW)
                     && vm_area_find(&as.vm.areas, base) == NULL
                     && vm_area_find(&as.vm.areas, new_va) != NULL
                     && vm_area_find(&as.vm.areas, new_va)->end
                            == new_va + 4U * USER_PAGE_SIZE
                     && as.vm.quota.reserved_pages == 5U
                     && as.vm.quota.committed_private_pages == 5U
                     && as.vm.quota.resident_pages == 2U
                     && vm_area_check_invariants(&as.vm.areas) == 0,
                     "private anonymous mremap(MAYMOVE) relocates VMA + COW PTEs");

    uintptr_t pa_blk = 0x50002000ULL;
    test_mmu_install((uintptr_t)blocker, pa_blk, PTE_USER_PRIVATE_RW, 1U);
    vm_quota_materialize(&as.vm, (uintptr_t)blocker);
    (void)vm_quota_resident_acquire(&as.vm);
    int64_t over = sys_vm_mmap(
        &proc, (uintptr_t)blocker, 2U * USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT | VM_MAP_FIXED,
        NEVA_INVALID_HANDLE, 0);
    failed += expect(over == blocker
                     && test_mmu_find((uintptr_t)blocker) == NULL
                     && vm_area_find(&as.vm.areas, (uintptr_t)blocker) != NULL
                     && vm_area_find(&as.vm.areas, (uintptr_t)blocker)->prot
                            == VM_PROT_READ
                     && as.vm.quota.resident_pages == 2U
                     && vm_area_check_invariants(&as.vm.areas) == 0,
                     "VM_MAP_FIXED atomically unmaps overwritten page and installs new VMA");

    failed += expect(sys_vm_mmap(
                         &proc, USER_STACK_BASE, USER_PAGE_SIZE,
                         VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT
                             | VM_MAP_FIXED,
                         NEVA_INVALID_HANDLE, 0)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "VM_MAP_FIXED rejects non-MMAP_ARENA address");

    (void)sys_vm_munmap(&proc, new_va, 4U * USER_PAGE_SIZE);
    (void)sys_vm_munmap(&proc, (uintptr_t)blocker, 2U * USER_PAGE_SIZE);
    failed += expect(as.vm.areas.area_count == 0U
                     && as.vm.quota.reserved_pages == 0U
                     && as.vm.quota.committed_private_pages == 0U
                     && as.vm.quota.resident_pages == 0U
                     && vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "MAP_FIXED and private mremap cleanup restores exact baselines");
    return failed;
}

int main(void) {
    int failed = 0;
    failed += test_range_and_layout();
    failed += test_brk_adjustment();
    failed += test_mmap_validation_and_selection();
    failed += test_mmap_aslr_jitter();
    failed += test_common_range_selection();
    failed += test_insert_merge_and_overlap();
    failed += test_remove_splits_and_reservations();
    failed += test_pool_exhaustion_rollback();
    failed += test_address_state_lifetime();
    failed += test_owned_remove_and_fork_clone();
    failed += test_object_backing_lifecycle();
    failed += test_protect_and_retained_transactions();
    failed += test_fork_clone_pool_rollback();
    failed += test_randomized_reference_model();
    failed += test_fault_claim_cancellation();
    failed += test_executable_address_policy();
    failed += test_image_relro_mprotect();
    failed += test_retained_and_area_scaling();
    failed += test_dynamic_stack_growth();
    failed += test_map_fixed_and_private_mremap();
    if (failed == 0) puts("vm_test: PASS");
    return failed == 0 ? 0 : 1;
}
