#pragma once

#include <stddef.h>
#include <stdint.h>

#include "neva_abi.h"
#include "spinlock.h"

typedef enum {
    VM_AREA_ANONYMOUS = 1,
    VM_AREA_IMAGE,
    VM_AREA_HEAP,
    VM_AREA_STACK,
    VM_AREA_GUARD,
    VM_AREA_TRAMPOLINE,
    VM_AREA_SHM,
    VM_AREA_IPC_WINDOW,
    VM_AREA_DEVICE,
    VM_AREA_PAGER,
    VM_AREA_VM_OBJECT,
} VmAreaKind;

typedef enum {
    VM_OWNER_IMAGE = 1,
    VM_OWNER_HEAP,
    VM_OWNER_HEAP_GUARD,
    VM_OWNER_STACK,
    VM_OWNER_STACK_GUARD,
    VM_OWNER_EXIT_TRAMPOLINE,
    VM_OWNER_SIGNAL_TRAMPOLINE,
    VM_OWNER_ARGV,
    VM_OWNER_EXEC_INFO,
    VM_OWNER_IPC_WINDOW,
    VM_OWNER_STARTUP_INFO,
} VmAreaOwner;

typedef enum {
    VM_AREA_GROW_DOWN = 1U << 0,
    VM_AREA_LOCKED = 1U << 1,
    VM_AREA_RESERVED = 1U << 2,
    VM_AREA_UNCOMMITTED = 1U << 3,
} VmAreaAttributes;

typedef struct VmArea VmArea;
typedef struct VmRetainedPage VmRetainedPage;
typedef struct VmAreaBacking VmAreaBacking;
typedef void (*VmAreaBackingDestroy)(VmAreaBacking* backing);
typedef void (*VmAreaRmapHook)(void* object, VmArea* area, void* owner_state);

// One retained object owner shared by every VMA node derived from an original
// object-backed mmap. Final destruction is deferred until no VM lock is held.
struct VmAreaBacking {
    void* object;
    VmAreaBackingDestroy destroy;
    SpinLock lock;
    uint64_t references;
    uint8_t terminal;
    VmAreaBacking* deferred_next;
};

typedef struct VmQuota VmQuota;
typedef NevaStatus (*VmQuotaParentCharge)(void* context,
                                          const VmQuota* delta);
typedef void (*VmQuotaParentRelease)(void* context, const VmQuota* delta);

struct VmQuota {
    uint64_t reserved_pages;
    uint64_t committed_private_pages;
    uint64_t resident_pages;
    uint64_t shared_mapped_pages;
    uint64_t pinned_pages;
    uint64_t lazy_committed_pages;
    void* parent_context;
    VmQuotaParentCharge parent_charge;
    VmQuotaParentRelease parent_release;
};

struct VmArea {
    uintptr_t start;
    uintptr_t end;
    uint64_t backing_offset;
    VmProt prot;
    VmProt max_prot;
    uint32_t map_flags;
    uint32_t attributes;
    VmAreaKind kind;
    void* object;
    void* accounting;
    uint64_t owner_id;
    VmArea* prev;
    VmArea* next;
    VmArea* rb_parent;
    VmArea* rb_left;
    VmArea* rb_right;
    uintptr_t rb_subtree_gap;
    void* rmap_owner;
    VmArea* rmap_prev;
    VmArea* rmap_next;
    uint8_t rmap_linked;
    uint8_t rb_color;
    uint8_t pool_is_dynamic;
};

#define VM_RETAINED_INLINE_BUCKETS  16U
#define VM_RETAINED_DYNAMIC_BUCKETS 512U

struct VmRetainedPage {
    uintptr_t virtual_address;
    uintptr_t physical_address;
    uint64_t claim_id;
    uint8_t state;
    uint8_t pool_kind;
    uint8_t pool_is_dynamic;
    VmRetainedPage* prev;
    VmRetainedPage* next;
    VmRetainedPage* hash_next;
};

typedef enum {
    VM_PAGE_RETAINED = 1,
    VM_PAGE_FAULTING,
} VmPageState;

typedef struct {
    uintptr_t start;
    uintptr_t end;
    uint64_t backing_offset;
    VmProt prot;
    VmProt max_prot;
    uint32_t map_flags;
    uint32_t attributes;
    VmAreaKind kind;
    void* object;
    void* accounting;
    uint64_t owner_id;
} VmAreaSpec;

typedef struct {
    VmArea* head;
    VmArea* tail;
    VmArea* rb_root;
    VmArea* stack_area;
    uint32_t find_index_count;
    uint32_t area_count;
    uint32_t uncommitted_count;
    VmQuota* quota;
    void* owner_state;
} VmAreaMap;

// Prepared range removal. The caller must exclude mutations of the map between
// prepare and commit/cancel. Preparation reserves every node needed by commit.
typedef struct {
    VmAreaMap* map;
    uintptr_t start;
    uintptr_t end;
    VmArea* split_node;
} VmAreaRemoval;

typedef struct {
    VmAreaMap* map;
    uintptr_t start;
    uintptr_t end;
    VmProt prot;
    VmArea* split_nodes;
    uint64_t commit_pages;
} VmAreaProtection;

typedef struct {
    VmAreaMap* map;
    VmArea* new_node;
    VmAreaRemoval dst_removal;
    VmAreaRemoval src_removal;
    VmAreaSpec spec;
    uint64_t charge_reserved;
    uint64_t charge_shared;
    uint64_t charge_pinned;
    uint64_t charge_commit;
    uint64_t release_reserved;
    uint64_t release_shared;
    uint64_t release_pinned;
    uint64_t release_commit;
    int32_t net_area_delta;
    int32_t net_uncommitted_delta;
    uint8_t has_src;
    uint8_t dst_committed;
} VmAreaReplace;

typedef struct {
    VmRetainedPage* nodes;
    size_t count;
} VmRetainedReservation;

// The high bit closes the address space to new pins. The remaining bits hold
// the owner reference plus temporary operation pins. A dedicated lifetime lock
// makes pin acquisition and destruction exclusion one state transition without
// relying on compiler-provided atomic runtime helpers.
#define VM_ADDRESS_DESTROYING (1U << 31)
#define VM_ADDRESS_REF_MASK   (VM_ADDRESS_DESTROYING - 1U)

typedef struct {
    VmAreaMap areas;
    VmRetainedPage* retained_pages;
    VmRetainedPage* retained_inline_buckets[VM_RETAINED_INLINE_BUCKETS];
    VmRetainedPage** retained_buckets;
    uint32_t retained_bucket_mask;
    uint32_t retained_count;
    uint32_t faulting_count;
    uintptr_t retained_min_va;
    uintptr_t retained_max_va;
    VmQuota quota;
    SpinLock lock;
    SpinLock lifetime_lock;
    volatile uint32_t lifetime_state;
} VmAddressState;

typedef enum {
    VM_LAYOUT_INVALID = 0,
    VM_LAYOUT_LOW_GUARD,
    VM_LAYOUT_IMAGE_HEAP,
    VM_LAYOUT_SHM_ARENA,
    VM_LAYOUT_TRANSPORT,
    VM_LAYOUT_MMAP_ARENA,
    VM_LAYOUT_STACK_GAP,
    VM_LAYOUT_STACK_GUARD,
    VM_LAYOUT_STACK,
    VM_LAYOUT_EXCLUDED,
} VmLayoutClass;

typedef enum {
    VM_SEARCH_BOTTOM_UP = 1,
    VM_SEARCH_TOP_DOWN,
} VmSearchDirection;

// Initializes the dedicated global node pool. This is a boot-only operation;
// callers must not reset the pool while any VmAreaMap is live.
void vm_area_pool_init(void);
size_t vm_area_pool_available(void);
size_t vm_retained_pool_available(void);

void vm_area_backing_init(VmAreaBacking* backing, void* object,
                          VmAreaBackingDestroy destroy);
NevaStatus vm_area_backing_acquire(VmAreaBacking* backing);
void vm_area_backing_release(VmAreaBacking* backing);
void vm_area_backing_discard(VmAreaBacking* backing);
void vm_area_backing_reap_deferred(void);
uint64_t vm_area_backing_reference_count(VmAreaBacking* backing);
void vm_area_register_rmap_hooks(VmAreaRmapHook link, VmAreaRmapHook unlink);

// Initializes the global no-overcommit pool after permanent PMM/MMU metadata
// is accounted. Failure means the frozen system reserve cannot be established.
NevaStatus vm_quota_system_init(uint64_t managed_pages,
                                uint64_t available_pages);
int vm_area_counts_commit(const VmArea* area);
void vm_quota_area_delta(const VmAreaSpec* spec, VmQuota* accum);
NevaStatus vm_quota_area_charge(VmQuota* quota, const VmAreaSpec* spec);
NevaStatus vm_quota_area_charge_batch(VmQuota* quota, const VmQuota* delta);
void vm_quota_area_release(VmQuota* quota, const VmArea* area,
                           uintptr_t start, uintptr_t end);
NevaStatus vm_quota_commit_acquire(VmQuota* quota, uint64_t pages);
void vm_quota_commit_release(VmQuota* quota, uint64_t pages);
void vm_quota_snapshot(const VmAddressState* state, VmQuota* snapshot);
void vm_quota_set_parent(VmAddressState* state, void* context,
                         VmQuotaParentCharge charge,
                         VmQuotaParentRelease release);
NevaStatus vm_quota_resident_acquire(VmAddressState* state);
NevaStatus vm_quota_resident_acquire_batch(VmAddressState* state,
                                           uint64_t pages);
void vm_quota_resident_release(VmAddressState* state);
void vm_quota_resident_release_batch(VmAddressState* state, uint64_t pages);
NevaStatus vm_quota_pin_acquire(VmAddressState* state, uint64_t pages);
void vm_quota_pin_release(VmAddressState* state, uint64_t pages);
void vm_quota_materialize(VmAddressState* state, uintptr_t virtual_address);
void vm_quota_materialize_area(VmAddressState* state, const VmArea* area);
void vm_quota_dematerialize(VmAddressState* state, uintptr_t virtual_address);
void vm_quota_dematerialize_area(VmAddressState* state, const VmArea* area);
void vm_quota_dematerialize_batch(VmAddressState* state, uint64_t pages);
// Transfer one lazy private commitment into frame-owned COW credit. This does
// not alter the global committed-page pool.
NevaStatus vm_quota_transfer_to_cow(VmAddressState* state,
                                    uintptr_t virtual_address);
NevaStatus vm_quota_transfer_to_cow_area(VmAddressState* state,
                                         const VmArea* area);
NevaStatus vm_quota_transfer_to_cow_batch(VmAddressState* state,
                                          uint64_t pages);
void vm_quota_restore_from_cow(VmAddressState* state,
                               uintptr_t virtual_address);
void vm_quota_restore_from_cow_area(VmAddressState* state, const VmArea* area);
void vm_quota_restore_from_cow_batch(VmAddressState* state, uint64_t pages);

void vm_area_map_init(VmAreaMap* map);
void vm_area_map_destroy(VmAreaMap* map);

void vm_address_state_init(VmAddressState* state);
NevaStatus vm_address_pin(VmAddressState* state);
void vm_address_unpin(VmAddressState* state);

// Starts destruction and rejects all subsequent pins. BUSY means existing
// pins must drain before retrying; the destroying state remains set.
NevaStatus vm_address_begin_destroy(VmAddressState* state);
NevaStatus vm_address_finish_destroy(VmAddressState* state);

uint64_t vm_address_lock(VmAddressState* state);
void vm_address_unlock(VmAddressState* state, uint64_t irq_state);

NevaStatus vm_range_from_length(uintptr_t start, size_t length,
                                uintptr_t* rounded_end);
NevaStatus vm_brk_adjust(uintptr_t current, uintptr_t floor, uintptr_t limit,
                         int64_t increment, uintptr_t* adjusted);
VmLayoutClass vm_layout_classify(uintptr_t start, uintptr_t end);

// Validates the frozen mmap ABI and returns its page-rounded length. It
// currently accepts anonymous private mappings; syntactically valid shared or
// object-backed mappings remain explicitly unsupported.
NevaStatus vm_mmap_validate(size_t length, VmProt prot, uint32_t map_flags,
                            uint32_t object_handle, uint64_t offset,
                            uintptr_t* rounded_length);

// Selects a free page-aligned interval from a bounded arena using only the
// authoritative VMA map. Selection does not reserve or mutate the interval.
NevaStatus vm_area_select_free_range(const VmAreaMap* map,
                                     uintptr_t arena_start,
                                     uintptr_t arena_end,
                                     uintptr_t rounded_length,
                                     VmSearchDirection direction,
                                     uintptr_t* selected_start);

// Selects a free range in the ordinary mmap arena. Non-fixed hints are used
// only when their complete rounded range is free; fallback allocation is
// deterministic and top-down.
NevaStatus vm_mmap_select_range(const VmAreaMap* map, uintptr_t hint,
                                uintptr_t rounded_length, uint32_t map_flags,
                                uintptr_t* selected_start);

// Validates a page-aligned syscall range wholly inside the ordinary mmap arena.
NevaStatus vm_mmap_arena_range(uintptr_t address, size_t length,
                               uintptr_t* rounded_end);
NevaStatus vm_mprotect_range(uintptr_t address, size_t length,
                             uintptr_t* rounded_end);

#define USER_STACK_MAX_BYTES (8U * 1024U * 1024U)

NevaStatus vm_area_insert(VmAreaMap* map, const VmAreaSpec* spec);
NevaStatus vm_area_grow_stack_down(VmAreaMap* map, uintptr_t target_page,
                                   uintptr_t min_stack_base,
                                   const VmArea** grown_area_out);
NevaStatus vm_area_remove_prepare(VmAreaMap* map, uintptr_t start,
                                  uintptr_t end, VmAreaRemoval* removal);
NevaStatus vm_area_remove_owned_prepare(VmAreaMap* map, uintptr_t start,
                                        uintptr_t end, VmAreaKind kind,
                                        uint64_t owner_id,
                                        VmAreaRemoval* removal);
void vm_area_remove_commit(VmAreaRemoval* removal);
void vm_area_remove_cancel(VmAreaRemoval* removal);
NevaStatus vm_area_remove(VmAreaMap* map, uintptr_t start, uintptr_t end);
NevaStatus vm_area_remove_owned(VmAreaMap* map, uintptr_t start, uintptr_t end,
                                VmAreaKind kind, uint64_t owner_id);
NevaStatus vm_area_replace_prepare(VmAreaMap* map, const VmAreaSpec* spec,
                                   int has_src, uintptr_t src_start,
                                   uintptr_t src_end,
                                   VmAreaReplace* replacement);
void vm_area_replace_commit_insert(VmAreaReplace* replacement);
void vm_area_replace_commit_finish(VmAreaReplace* replacement);
void vm_area_replace_commit(VmAreaReplace* replacement);
void vm_area_replace_cancel(VmAreaReplace* replacement);
NevaStatus vm_area_clone_inheritable(VmAreaMap* destination,
                                     const VmAreaMap* source);

const VmArea* vm_area_find(const VmAreaMap* map, uintptr_t address);
const VmArea* vm_area_lower_bound(const VmAreaMap* map, uintptr_t address);
// Authoritative execute permission, independent of resident page-table state.
// Pins the address space and takes its VM lock; does not fault pages in.
int vm_address_executable(VmAddressState* state, uintptr_t address);

NevaStatus vm_area_protect_prepare(VmAreaMap* map, uintptr_t start,
                                   uintptr_t end, VmProt prot,
                                   VmAreaProtection* protection);
void vm_area_protect_commit(VmAreaProtection* protection);
void vm_area_protect_cancel(VmAreaProtection* protection);

NevaStatus vm_retained_reserve(size_t count,
                               VmRetainedReservation* reservation);
void vm_retained_cancel(VmRetainedReservation* reservation);
NevaStatus vm_retained_publish(VmAddressState* state,
                               VmRetainedReservation* reservation,
                               uintptr_t virtual_address,
                               uintptr_t physical_address);
uintptr_t vm_retained_find(const VmAddressState* state,
                           uintptr_t virtual_address);
int vm_retained_has_in_range(const VmAddressState* state,
                             uintptr_t start, uintptr_t end);
uintptr_t vm_retained_take(VmAddressState* state, uintptr_t virtual_address);
NevaStatus vm_fault_page_claim(VmAddressState* state,
                               uintptr_t virtual_address,
                               uint64_t* claim_id);
int vm_fault_page_release(VmAddressState* state, uintptr_t virtual_address,
                          uint64_t claim_id);
size_t vm_fault_page_cancel_range(VmAddressState* state, uintptr_t start,
                                  uintptr_t end);

// Returns zero only when ordering, interval, count, and semantic invariants hold.
int vm_area_check_invariants(const VmAreaMap* map);
