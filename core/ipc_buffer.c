#include "ipc_buffer.h"
#include "cpulocal.h"
#include "mmu.h"
#include "physical_access.h"
#include "pmm.h"
#include "spinlock.h"
#include "thread.h"

extern void* memcpy(void* dest, const void* src, size_t n);
extern void* memset(void* s, int c, size_t n);

typedef struct {
    _Alignas(64) SpinLock lock;
    uint8_t pad[64U - sizeof(SpinLock)];
} IpcAlignedLock;

static IpcAlignedLock g_ipc_rendezvous_lock = { 0 };
static IpcAlignedLock g_ipc_window_lock = { 0 };
static IpcAlignedLock g_ipc_pending_lock = { 0 };

uint64_t ipc_rendezvous_lock(void) {
    return spinlock_acquire_irqsave(&g_ipc_rendezvous_lock.lock);
}

void ipc_rendezvous_release(void) {
    spinlock_release(&g_ipc_rendezvous_lock.lock);
}

void ipc_rendezvous_unlock(uint64_t irq_state) {
    ipc_rendezvous_release();
    spinlock_irq_restore(irq_state);
}

uintptr_t ipc_buffer_allocate(void) {
    uintptr_t paddr = pmm_alloc_user_page();
    if (paddr != 0) (void)pmm_frame_set_kind(paddr, PMM_FRAME_IPC);
    return paddr;
}

void ipc_buffer_release(uintptr_t paddr) {
    if (paddr != 0) (void)pmm_frame_release(paddr);
}

// ============================================================================
// Per-CPU Bounce Page Cache (unmapped ServiceCall payload staging)
// ============================================================================

#define IPC_BOUNCE_PER_CPU_CAP 4U

typedef struct {
    _Alignas(64) SpinLock lock;
    uint32_t count;
    uintptr_t pages[IPC_BOUNCE_PER_CPU_CAP];
} IpcBounceCache;

static IpcBounceCache g_ipc_bounce_caches[MAX_CPUS] = { 0 };

static inline IpcBounceCache* ipc_bounce_local(void) {
    CpuLocal* cl = cpulocal_get();
    uint32_t cpu = (cl && cl->cpu_id < MAX_CPUS) ? cl->cpu_id : 0U;
    return &g_ipc_bounce_caches[cpu];
}

uintptr_t ipc_bounce_allocate(void) {
    IpcBounceCache* cache = ipc_bounce_local();
    uint64_t irq = spinlock_acquire_irqsave(&cache->lock);
    uintptr_t pa = 0;
    if (cache->count > 0U) {
        pa = cache->pages[--cache->count];
        cache->pages[cache->count] = 0;
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(irq);
    return pa ? pa : ipc_buffer_allocate();
}

void ipc_bounce_release(uintptr_t paddr) {
    if (paddr == 0) return;
    IpcBounceCache* cache = ipc_bounce_local();
    uint64_t irq = spinlock_acquire_irqsave(&cache->lock);
    if (cache->count < IPC_BOUNCE_PER_CPU_CAP) {
        cache->pages[cache->count++] = paddr;
        spinlock_release(&cache->lock);
        spinlock_irq_restore(irq);
        return;
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(irq);
    ipc_buffer_release(paddr);
}

// ============================================================================
// Portable Fast Copy (handles misaligned 8-byte offsets without byte loops)
// ============================================================================

typedef uint64_t __attribute__((__may_alias__)) IpcU64Alias;

static void ipc_fast_copy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (n < 16U) {
        while (n--) *d++ = *s++;
        return;
    }
    if ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U) {
        (void)memcpy(dst, src, n);
        return;
    }
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (((uintptr_t)d & 7U) != 0U) {
        *d++ = *s++;
        n--;
    }
    uintptr_t s_addr = (uintptr_t)s;
    unsigned off = (unsigned)(s_addr & 7U);
    unsigned sh_lo = off * 8U;
    unsigned sh_hi = 64U - sh_lo;
    IpcU64Alias* dw = (IpcU64Alias*)(uintptr_t)d;
    const IpcU64Alias* sw = (const IpcU64Alias*)(s_addr & ~(uintptr_t)7U);
    uint64_t prev = *sw++;
    while (n >= 8U) {
        uint64_t cur = *sw++;
        *dw++ = (prev >> sh_lo) | (cur << sh_hi);
        prev = cur;
        n -= 8U;
        s += 8;
    }
    d = (uint8_t*)dw;
#endif
    while (n--) *d++ = *s++;
}

// ============================================================================
// Persistent Per-Thread Receive Windows & O(1) Sibling Slot Cache
// ============================================================================

#define IPC_WINDOW_SLOT_COUNT ((USER_SIGTRAMP_BASE - USER_IPCBUF_BASE) / USER_PAGE_SIZE)

typedef struct {
    NevaThread* owner;
    AddressSpace* owner_as;
    uint32_t owner_tid;
    uint16_t prev_len;
    uint8_t mapped;
    uint8_t is_sibling;
    uintptr_t vaddr;
    uintptr_t persistent_pa;
} IpcWindowSlot;

static IpcWindowSlot g_ipc_windows[NEVA_MAX_THREADS] = { 0 };

static inline IpcWindowSlot* ipc_window_slot_for(const NevaThread* t) {
    if (!t) return NULL;
    int32_t idx = t->sched_index;
    if (idx < 0 || idx >= NEVA_MAX_THREADS) return NULL;
    return &g_ipc_windows[idx];
}

static uint64_t ipc_window_owner_id_raw(uint32_t tid, int is_sibling) {
    if (!is_sibling) return VM_OWNER_IPC_WINDOW;
    return ((uint64_t)VM_OWNER_IPC_WINDOW << 32) | (uint64_t)tid;
}

static uint64_t ipc_window_owner_id(const NevaThread* receiver) {
    if (!receiver || receiver->thread_group_leader == NULL) {
        return VM_OWNER_IPC_WINDOW;
    }
    return ((uint64_t)VM_OWNER_IPC_WINDOW << 32) | (uint64_t)receiver->id;
}

static uintptr_t ipc_window_find_slot_locked(const AddressSpace* as,
                                             const NevaThread* receiver,
                                             uint64_t owner_id,
                                             const VmArea** area_out) {
    if (area_out) *area_out = NULL;
    if (!receiver || receiver->thread_group_leader == NULL) {
        const VmArea* area = vm_area_find(&as->vm.areas, USER_IPCBUF_BASE);
        if (area_out) *area_out = area;
        return USER_IPCBUF_BASE;
    }
    // O(1) cached sibling VA fast check before falling back to linear VMA scan.
    IpcWindowSlot* cached = ipc_window_slot_for(receiver);
    if (cached && cached->owner == receiver && cached->owner_tid == receiver->id
        && cached->owner_as == as && cached->vaddr >= USER_IPCBUF_BASE
        && cached->vaddr < USER_SIGTRAMP_BASE) {
        const VmArea* area = vm_area_find(&as->vm.areas, cached->vaddr);
        if (area && area->kind == VM_AREA_IPC_WINDOW
            && area->owner_id == owner_id) {
            if (area_out) *area_out = area;
            return cached->vaddr;
        }
    }
    for (uintptr_t slot = 1; slot < IPC_WINDOW_SLOT_COUNT; slot++) {
        uintptr_t va = USER_IPCBUF_BASE + slot * USER_PAGE_SIZE;
        const VmArea* area = vm_area_find(&as->vm.areas, va);
        if (area && area->kind == VM_AREA_IPC_WINDOW
            && area->owner_id == owner_id) {
            if (area_out) *area_out = area;
            return va;
        }
    }
    return 0;
}

static uintptr_t ipc_window_find_free_slot_locked(const AddressSpace* as) {
    for (uintptr_t slot = 1; slot < IPC_WINDOW_SLOT_COUNT; slot++) {
        uintptr_t va = USER_IPCBUF_BASE + slot * USER_PAGE_SIZE;
        if (!vm_area_find(&as->vm.areas, va)) return va;
    }
    return 0;
}

static void ipc_window_teardown_detached(AddressSpace* as, uintptr_t va,
                                         uintptr_t pa, uint32_t owner_tid,
                                         int is_sibling, int had_mapping,
                                         int remove_sibling_area,
                                         int already_pinned) {
    if (as && va != 0U) {
        int pinned = already_pinned;
        if (!pinned) pinned = (vm_address_pin(&as->vm) == NEVA_STATUS_OK);
        if (pinned) {
            uint64_t irq_state = vm_address_lock(&as->vm);
            uint64_t owner_id = ipc_window_owner_id_raw(owner_tid, is_sibling);
            const VmArea* area = vm_area_find(&as->vm.areas, va);
            if (area && area->kind == VM_AREA_IPC_WINDOW
                && area->owner_id == owner_id) {
                if (had_mapping) {
                    (void)mmu_unmap_page(as, va);
                    vm_quota_pin_release(&as->vm, 1);
                }
                if (remove_sibling_area && is_sibling) {
                    (void)vm_area_remove_owned(
                        &as->vm.areas, va, va + USER_PAGE_SIZE,
                        VM_AREA_IPC_WINDOW, owner_id);
                }
            }
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
        }
    } else if (already_pinned && as) {
        vm_address_unpin(&as->vm);
    }
    if (pa != 0U) ipc_buffer_release(pa);
}

uintptr_t ipc_window_vaddr(const NevaThread* receiver) {
    if (!receiver || receiver->thread_group_leader == NULL) {
        return USER_IPCBUF_BASE;
    }
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (slot) {
        uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
        uintptr_t cached_va = (slot->owner == receiver
                               && slot->owner_tid == receiver->id
                               && slot->owner_as == receiver->address_space)
            ? slot->vaddr : 0U;
        spinlock_release(&g_ipc_window_lock.lock);
        spinlock_irq_restore(wirq);
        if (cached_va != 0U) return cached_va;
    }
    if (!receiver->address_space) return USER_IPCBUF_BASE;
    AddressSpace* as = receiver->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return USER_IPCBUF_BASE;
    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t va = ipc_window_find_slot_locked(
        as, receiver, ipc_window_owner_id(receiver), NULL);
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return va ? va : USER_IPCBUF_BASE;
}

static void ipc_window_unmap_internal(NevaThread* receiver,
                                      int remove_sibling_area) {
    if (!receiver) return;
    uintptr_t release_persistent = 0U;
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (slot) {
        uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
        if (slot->owner == receiver && slot->owner_tid == receiver->id) {
            release_persistent = slot->persistent_pa;
            slot->persistent_pa = 0U;
            slot->prev_len = 0U;
            __atomic_store_n(&slot->mapped, 0U, __ATOMIC_RELEASE);
            if (remove_sibling_area) {
                slot->owner = NULL;
                slot->owner_as = NULL;
                slot->owner_tid = 0U;
                slot->vaddr = 0U;
                slot->is_sibling = 0U;
            }
        }
        spinlock_release(&g_ipc_window_lock.lock);
        spinlock_irq_restore(wirq);
    }

    int had_mapping = receiver->ipc_window_paddr != 0U;
    if (!had_mapping
        && (!remove_sibling_area || receiver->thread_group_leader == NULL)) {
        if (release_persistent != 0U) ipc_buffer_release(release_persistent);
        return;
    }
    if (receiver->address_space) {
        AddressSpace* as = receiver->address_space;
        if (vm_address_pin(&as->vm) == NEVA_STATUS_OK) {
            uint64_t irq_state = vm_address_lock(&as->vm);
            uint64_t owner_id = ipc_window_owner_id(receiver);
            const VmArea* area = NULL;
            uintptr_t va = ipc_window_find_slot_locked(as, receiver, owner_id,
                                                       &area);
            if (va != 0 && area && area->kind == VM_AREA_IPC_WINDOW
                && area->owner_id == owner_id) {
                if (had_mapping) {
                    (void)mmu_unmap_page(as, va);
                    vm_quota_pin_release(&as->vm, 1);
                }
                if (remove_sibling_area
                    && receiver->thread_group_leader != NULL) {
                    (void)vm_area_remove_owned(
                        &as->vm.areas, va, va + USER_PAGE_SIZE,
                        VM_AREA_IPC_WINDOW, owner_id);
                }
            }
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
        }
    }
    receiver->ipc_window_paddr = 0;
    receiver->ipc_window_len = 0;
    if (release_persistent != 0U) ipc_buffer_release(release_persistent);
}

void ipc_window_unmap(NevaThread* receiver) {
    ipc_window_unmap_internal(receiver, 0);
}

static int ipc_window_map_core(NevaThread* receiver, uintptr_t paddr,
                               uint32_t length, uintptr_t* vaddr_out,
                               int persistent) {
    if (vaddr_out) *vaddr_out = 0;
    if (!receiver || !receiver->address_space || paddr == 0
        || length > MMU_PAGE_SIZE) {
        return -1;
    }

    // If a persistent page was previously held by this thread slot and we are
    // replacing it with a different (e.g., legacy IPC) mapping, detach it.
    uintptr_t stale_persistent = 0U;
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (slot && !persistent) {
        uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
        if (slot->owner == receiver && slot->owner_tid == receiver->id
            && slot->persistent_pa != 0U) {
            stale_persistent = slot->persistent_pa;
            slot->persistent_pa = 0U;
            __atomic_store_n(&slot->mapped, 0U, __ATOMIC_RELEASE);
        }
        spinlock_release(&g_ipc_window_lock.lock);
        spinlock_irq_restore(wirq);
    }

    AddressSpace* as = receiver->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
        return -1;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);

    uint64_t owner_id = ipc_window_owner_id(receiver);
    const VmArea* area = NULL;
    uintptr_t va = ipc_window_find_slot_locked(as, receiver, owner_id, &area);
    if (receiver->ipc_window_paddr != 0) {
        if (va == 0 || !area || area->kind != VM_AREA_IPC_WINDOW
            || area->owner_id != owner_id) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
            return -1;
        }
        (void)mmu_unmap_page(as, va);
        vm_quota_pin_release(&as->vm, 1);
        receiver->ipc_window_paddr = 0;
        receiver->ipc_window_len = 0;
    }

    int inserted = 0;
    if (!area) {
        if (va == 0) va = ipc_window_find_free_slot_locked(as);
        if (va == 0) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
            return -1;
        }
        VmAreaSpec spec = {
            .start = va,
            .end = va + USER_PAGE_SIZE,
            .prot = VM_PROT_READ | VM_PROT_WRITE,
            .max_prot = VM_PROT_READ | VM_PROT_WRITE,
            .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
            .attributes = VM_AREA_LOCKED | VM_AREA_RESERVED,
            .kind = VM_AREA_IPC_WINDOW,
            .owner_id = owner_id,
        };
        if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
            return -1;
        }
        inserted = 1;
    } else if (area->kind != VM_AREA_IPC_WINDOW || area->owner_id != owner_id) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
        return -1;
    }

    NevaStatus pin_status = vm_quota_pin_acquire(&as->vm, 1);
    if (pin_status != NEVA_STATUS_OK
        || mmu_map_page(as, va, paddr, PTE_USER_IPC_RW) < 0) {
        if (pin_status == NEVA_STATUS_OK) vm_quota_pin_release(&as->vm, 1);
        if (inserted != 0) {
            (void)vm_area_remove_owned(
                &as->vm.areas, va, va + USER_PAGE_SIZE, VM_AREA_IPC_WINDOW,
                owner_id);
        }
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);
        return -1;
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    if (stale_persistent != 0U) ipc_buffer_release(stale_persistent);

    receiver->ipc_window_paddr = paddr;
    receiver->ipc_window_len = length;
    if (slot) {
        uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
        slot->owner = receiver;
        slot->owner_as = as;
        slot->owner_tid = receiver->id;
        slot->is_sibling = receiver->thread_group_leader != NULL ? 1U : 0U;
        slot->vaddr = va;
        if (persistent) {
            slot->persistent_pa = paddr;
            __atomic_store_n(&slot->mapped, 1U, __ATOMIC_RELEASE);
        }
        spinlock_release(&g_ipc_window_lock.lock);
        spinlock_irq_restore(wirq);
    }
    if (vaddr_out) *vaddr_out = va;
    return 0;
}

int ipc_window_map_at(NevaThread* receiver, uintptr_t paddr, uint32_t length,
                      uintptr_t* vaddr_out) {
    return ipc_window_map_core(receiver, paddr, length, vaddr_out, 0);
}

int ipc_window_map(NevaThread* receiver, uintptr_t paddr, uint32_t length) {
    return ipc_window_map_core(receiver, paddr, length, NULL, 0);
}

int ipc_window_deliver_payload(NevaThread* receiver, const void* src,
                               uint32_t length, uintptr_t* vaddr_out) {
    if (vaddr_out) *vaddr_out = 0;
    if (!receiver || !receiver->address_space || length > MMU_PAGE_SIZE) {
        return -1;
    }
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (!slot) return -1;

    // Steady-state fast path: receiver's persistent page is already mapped at
    // slot->vaddr — zero VM locks, zero page-table mutations, zero TLB shootdowns.
    if (__atomic_load_n(&slot->mapped, __ATOMIC_ACQUIRE) != 0U
        && slot->owner == receiver
        && slot->owner_tid == receiver->id
        && slot->owner_as == receiver->address_space
        && slot->persistent_pa != 0U
        && receiver->ipc_window_paddr == slot->persistent_pa) {
        uint8_t* dst = (uint8_t*)physical_to_kernel(slot->persistent_pa);
        if (length > 0U && src) {
            ipc_fast_copy(dst, src, length);
        }
        uint32_t prev = slot->prev_len;
        if (length < prev) {
            (void)memset(dst + length, 0, prev - length);
        } else if (length < MMU_PAGE_SIZE) {
            dst[length] = 0;
        }
        slot->prev_len = (uint16_t)length;
        receiver->ipc_window_len = length;
        if (vaddr_out) *vaddr_out = slot->vaddr;
        return 0;
    }

    // Cold path: reclaim any stale sibling slot previously occupying this
    // scheduler index before installing receiver's persistent receive window.
    AddressSpace* stale_as = NULL;
    uintptr_t stale_va = 0U;
    uintptr_t stale_pa = 0U;
    uint32_t stale_tid = 0U;
    int stale_sibling = 0;
    int stale_had_map = 0;
    int stale_pinned = 0;
    uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
    if (slot->owner != NULL
        && (slot->owner != receiver || slot->owner_tid != receiver->id
            || slot->owner_as != receiver->address_space)) {
        stale_as = slot->owner_as;
        stale_va = slot->vaddr;
        stale_pa = slot->persistent_pa;
        stale_tid = slot->owner_tid;
        stale_sibling = slot->is_sibling;
        stale_had_map = slot->mapped;
        if (stale_as && vm_address_pin(&stale_as->vm) == NEVA_STATUS_OK) {
            stale_pinned = 1;
        } else {
            stale_as = NULL;
        }
        slot->owner = NULL;
        slot->owner_as = NULL;
        slot->owner_tid = 0U;
        slot->vaddr = 0U;
        slot->persistent_pa = 0U;
        slot->is_sibling = 0U;
        __atomic_store_n(&slot->mapped, 0U, __ATOMIC_RELEASE);
    }
    spinlock_release(&g_ipc_window_lock.lock);
    spinlock_irq_restore(wirq);
    if (stale_as || stale_pa) {
        ipc_window_teardown_detached(stale_as, stale_va, stale_pa, stale_tid,
                                     stale_sibling, stale_had_map, 1,
                                     stale_pinned);
    }

    if (receiver->ipc_window_paddr != 0U) {
        ipc_window_unmap(receiver);
    }

    uintptr_t pa = ipc_buffer_allocate();
    if (pa == 0U) return -1;
    void* kva = physical_to_kernel(pa);
    (void)memset(kva, 0, MMU_PAGE_SIZE);
    if (length > 0U && src) {
        ipc_fast_copy(kva, src, length);
    }
    uintptr_t va = 0U;
    if (ipc_window_map_core(receiver, pa, length, &va, 1) < 0) {
        ipc_buffer_release(pa);
        return -1;
    }
    slot->prev_len = (uint16_t)length;
    if (vaddr_out) *vaddr_out = va;
    return 0;
}

void ipc_window_release_nonpersistent(NevaThread* receiver) {
    if (!receiver || receiver->ipc_window_paddr == 0U) return;
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (slot
        && __atomic_load_n(&slot->mapped, __ATOMIC_ACQUIRE) != 0U
        && slot->owner == receiver
        && slot->owner_tid == receiver->id
        && slot->owner_as == receiver->address_space
        && slot->persistent_pa == receiver->ipc_window_paddr) {
        receiver->ipc_window_len = 0U;
        return;
    }
    ipc_window_unmap(receiver);
}

void ipc_window_clear_active_len(NevaThread* receiver) {
    if (!receiver || receiver->ipc_window_paddr == 0U) return;
    IpcWindowSlot* slot = ipc_window_slot_for(receiver);
    if (slot
        && __atomic_load_n(&slot->mapped, __ATOMIC_ACQUIRE) != 0U
        && slot->owner == receiver
        && slot->owner_tid == receiver->id
        && slot->owner_as == receiver->address_space
        && slot->persistent_pa == receiver->ipc_window_paddr) {
        receiver->ipc_window_len = 0U;
        return;
    }
    ipc_window_unmap(receiver);
}

// ============================================================================
// O(1) Intrusive Pending-Sender Queues for Legacy IPC (NV-C13)
// ============================================================================

#define IPC_PENDING_NONE (-1)

typedef struct {
    int16_t sync_head;
    int16_t sync_tail;
    int16_t async_head;
    int16_t async_tail;
} IpcPendingHead;

typedef struct {
    int16_t prev;
    int16_t next;
    int16_t receiver_slot;
    uint8_t queued;
    uint8_t async_slot;
    NevaThread* sender;
} IpcPendingNode;

static uint8_t g_ipc_pending_inited = 0;
static IpcPendingHead g_ipc_pending_heads[NEVA_MAX_THREADS];
static IpcPendingNode g_ipc_sync_nodes[NEVA_MAX_THREADS];
static IpcPendingNode g_ipc_async_nodes[NEVA_MAX_THREADS * IPC_ASYNC_SLOTS];

static void ipc_pending_ensure_init_locked(void) {
    if (__builtin_expect(g_ipc_pending_inited != 0U, 1)) return;
    for (int i = 0; i < NEVA_MAX_THREADS; i++) {
        g_ipc_pending_heads[i].sync_head = IPC_PENDING_NONE;
        g_ipc_pending_heads[i].sync_tail = IPC_PENDING_NONE;
        g_ipc_pending_heads[i].async_head = IPC_PENDING_NONE;
        g_ipc_pending_heads[i].async_tail = IPC_PENDING_NONE;
        g_ipc_sync_nodes[i].prev = IPC_PENDING_NONE;
        g_ipc_sync_nodes[i].next = IPC_PENDING_NONE;
        g_ipc_sync_nodes[i].receiver_slot = IPC_PENDING_NONE;
        g_ipc_sync_nodes[i].queued = 0U;
        g_ipc_sync_nodes[i].sender = NULL;
    }
    for (int i = 0; i < NEVA_MAX_THREADS * IPC_ASYNC_SLOTS; i++) {
        g_ipc_async_nodes[i].prev = IPC_PENDING_NONE;
        g_ipc_async_nodes[i].next = IPC_PENDING_NONE;
        g_ipc_async_nodes[i].receiver_slot = IPC_PENDING_NONE;
        g_ipc_async_nodes[i].queued = 0U;
        g_ipc_async_nodes[i].sender = NULL;
    }
    g_ipc_pending_inited = 1U;
}

static void ipc_pending_unlink_sync_locked(int16_t node_idx) {
    IpcPendingNode* node = &g_ipc_sync_nodes[node_idx];
    if (!node->queued) return;
    int16_t rslot = node->receiver_slot;
    if (rslot >= 0 && rslot < NEVA_MAX_THREADS) {
        IpcPendingHead* h = &g_ipc_pending_heads[rslot];
        if (node->prev != IPC_PENDING_NONE) {
            g_ipc_sync_nodes[node->prev].next = node->next;
        } else if (h->sync_head == node_idx) {
            h->sync_head = node->next;
        }
        if (node->next != IPC_PENDING_NONE) {
            g_ipc_sync_nodes[node->next].prev = node->prev;
        } else if (h->sync_tail == node_idx) {
            h->sync_tail = node->prev;
        }
    }
    node->prev = IPC_PENDING_NONE;
    node->next = IPC_PENDING_NONE;
    node->receiver_slot = IPC_PENDING_NONE;
    node->queued = 0U;
    node->sender = NULL;
}

static void ipc_pending_unlink_async_locked(int16_t node_idx) {
    IpcPendingNode* node = &g_ipc_async_nodes[node_idx];
    if (!node->queued) return;
    int16_t rslot = node->receiver_slot;
    if (rslot >= 0 && rslot < NEVA_MAX_THREADS) {
        IpcPendingHead* h = &g_ipc_pending_heads[rslot];
        if (node->prev != IPC_PENDING_NONE) {
            g_ipc_async_nodes[node->prev].next = node->next;
        } else if (h->async_head == node_idx) {
            h->async_head = node->next;
        }
        if (node->next != IPC_PENDING_NONE) {
            g_ipc_async_nodes[node->next].prev = node->prev;
        } else if (h->async_tail == node_idx) {
            h->async_tail = node->prev;
        }
    }
    node->prev = IPC_PENDING_NONE;
    node->next = IPC_PENDING_NONE;
    node->receiver_slot = IPC_PENDING_NONE;
    node->queued = 0U;
    node->sender = NULL;
}

void ipc_pending_enqueue_sync(NevaThread* receiver, NevaThread* sender) {
    if (!receiver || !sender) return;
    int32_t rslot = receiver->sched_index;
    int32_t sslot = sender->sched_index;
    if (rslot < 0 || rslot >= NEVA_MAX_THREADS
        || sslot < 0 || sslot >= NEVA_MAX_THREADS) {
        return;
    }
    uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
    ipc_pending_ensure_init_locked();
    if (g_ipc_sync_nodes[sslot].queued) {
        ipc_pending_unlink_sync_locked((int16_t)sslot);
    }
    IpcPendingHead* h = &g_ipc_pending_heads[rslot];
    IpcPendingNode* node = &g_ipc_sync_nodes[sslot];
    node->sender = sender;
    node->receiver_slot = (int16_t)rslot;
    node->prev = h->sync_tail;
    node->next = IPC_PENDING_NONE;
    node->queued = 1U;
    if (h->sync_tail != IPC_PENDING_NONE) {
        g_ipc_sync_nodes[h->sync_tail].next = (int16_t)sslot;
    } else {
        h->sync_head = (int16_t)sslot;
    }
    h->sync_tail = (int16_t)sslot;
    spinlock_release(&g_ipc_pending_lock.lock);
    spinlock_irq_restore(irq);
}

void ipc_pending_dequeue_sync(NevaThread* sender) {
    if (!sender) return;
    int32_t sslot = sender->sched_index;
    if (sslot < 0 || sslot >= NEVA_MAX_THREADS) return;
    uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
    if (g_ipc_pending_inited && g_ipc_sync_nodes[sslot].queued) {
        ipc_pending_unlink_sync_locked((int16_t)sslot);
    }
    spinlock_release(&g_ipc_pending_lock.lock);
    spinlock_irq_restore(irq);
}

NevaThread* ipc_pending_pop_sync(NevaThread* receiver) {
    if (!receiver) return NULL;
    int32_t rslot = receiver->sched_index;
    if (rslot < 0 || rslot >= NEVA_MAX_THREADS) return NULL;

    for (;;) {
        NevaThread* candidate = NULL;
        uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
        if (g_ipc_pending_inited) {
            int16_t head = g_ipc_pending_heads[rslot].sync_head;
            if (head != IPC_PENDING_NONE) {
                candidate = g_ipc_sync_nodes[head].sender;
                ipc_pending_unlink_sync_locked(head);
            }
        }
        spinlock_release(&g_ipc_pending_lock.lock);
        spinlock_irq_restore(irq);
        if (!candidate) return NULL;

        if ((candidate->state == THREAD_BLOCKED
             || candidate->state == THREAD_STOPPED)
            && candidate->wait.reason == BLOCK_REASON_IPC_CALL
            && candidate->ipc_state == IPC_CALLING
            && candidate->ipc_peer == receiver->id
            && candidate->ipc_msg.caller == NULL
            && scheduler_thread_acquire(candidate) == NEVA_STATUS_OK) {
            return candidate;
        }
    }
}

void ipc_pending_enqueue_async(NevaThread* receiver, NevaThread* sender,
                               int slot_idx) {
    if (!receiver || !sender || slot_idx < 0 || slot_idx >= IPC_ASYNC_SLOTS) {
        return;
    }
    int32_t rslot = receiver->sched_index;
    int32_t sslot = sender->sched_index;
    if (rslot < 0 || rslot >= NEVA_MAX_THREADS
        || sslot < 0 || sslot >= NEVA_MAX_THREADS) {
        return;
    }
    int16_t nidx = (int16_t)(sslot * IPC_ASYNC_SLOTS + slot_idx);
    uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
    ipc_pending_ensure_init_locked();
    if (g_ipc_async_nodes[nidx].queued) {
        ipc_pending_unlink_async_locked(nidx);
    }
    IpcPendingHead* h = &g_ipc_pending_heads[rslot];
    IpcPendingNode* node = &g_ipc_async_nodes[nidx];
    node->sender = sender;
    node->receiver_slot = (int16_t)rslot;
    node->async_slot = (uint8_t)slot_idx;
    node->prev = h->async_tail;
    node->next = IPC_PENDING_NONE;
    node->queued = 1U;
    if (h->async_tail != IPC_PENDING_NONE) {
        g_ipc_async_nodes[h->async_tail].next = nidx;
    } else {
        h->async_head = nidx;
    }
    h->async_tail = nidx;
    spinlock_release(&g_ipc_pending_lock.lock);
    spinlock_irq_restore(irq);
}

void ipc_pending_dequeue_async(NevaThread* sender, int slot_idx) {
    if (!sender || slot_idx < 0 || slot_idx >= IPC_ASYNC_SLOTS) return;
    int32_t sslot = sender->sched_index;
    if (sslot < 0 || sslot >= NEVA_MAX_THREADS) return;
    int16_t nidx = (int16_t)(sslot * IPC_ASYNC_SLOTS + slot_idx);
    uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
    if (g_ipc_pending_inited && g_ipc_async_nodes[nidx].queued) {
        ipc_pending_unlink_async_locked(nidx);
    }
    spinlock_release(&g_ipc_pending_lock.lock);
    spinlock_irq_restore(irq);
}

NevaThread* ipc_pending_pop_async(NevaThread* receiver, int* out_slot) {
    if (!receiver || !out_slot) return NULL;
    int32_t rslot = receiver->sched_index;
    if (rslot < 0 || rslot >= NEVA_MAX_THREADS) return NULL;

    for (;;) {
        NevaThread* candidate = NULL;
        int slot_idx = -1;
        uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
        if (g_ipc_pending_inited) {
            int16_t head = g_ipc_pending_heads[rslot].async_head;
            if (head != IPC_PENDING_NONE) {
                candidate = g_ipc_async_nodes[head].sender;
                slot_idx = (int)g_ipc_async_nodes[head].async_slot;
                ipc_pending_unlink_async_locked(head);
            }
        }
        spinlock_release(&g_ipc_pending_lock.lock);
        spinlock_irq_restore(irq);
        if (!candidate) return NULL;

        if (slot_idx >= 0 && slot_idx < IPC_ASYNC_SLOTS
            && candidate->async_slots[slot_idx].target_pid == receiver->id
            && !candidate->async_slots[slot_idx].completed
            && candidate->async_slots[slot_idx].msg.caller == NULL
            && scheduler_thread_acquire(candidate) == NEVA_STATUS_OK) {
            *out_slot = slot_idx;
            return candidate;
        }
    }
}

void ipc_pending_cleanup_thread(NevaThread* thread) {
    if (!thread) return;
    int32_t tslot = thread->sched_index;
    if (tslot < 0 || tslot >= NEVA_MAX_THREADS) return;
    uint64_t irq = spinlock_acquire_irqsave(&g_ipc_pending_lock.lock);
    if (g_ipc_pending_inited) {
        if (g_ipc_sync_nodes[tslot].queued) {
            ipc_pending_unlink_sync_locked((int16_t)tslot);
        }
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            int16_t nidx = (int16_t)(tslot * IPC_ASYNC_SLOTS + s);
            if (g_ipc_async_nodes[nidx].queued) {
                ipc_pending_unlink_async_locked(nidx);
            }
        }
        while (g_ipc_pending_heads[tslot].sync_head != IPC_PENDING_NONE) {
            ipc_pending_unlink_sync_locked(g_ipc_pending_heads[tslot].sync_head);
        }
        while (g_ipc_pending_heads[tslot].async_head != IPC_PENDING_NONE) {
            ipc_pending_unlink_async_locked(g_ipc_pending_heads[tslot].async_head);
        }
    }
    spinlock_release(&g_ipc_pending_lock.lock);
    spinlock_irq_restore(irq);
}

// ============================================================================
// Process Teardown
// ============================================================================

void ipc_buffer_cleanup_thread(NevaThread* thread) {
    if (!thread) return;
    ipc_pending_cleanup_thread(thread);
    ipc_window_unmap_internal(thread, 1);

    // When a process leader tears down or execs (never on a live multi-threaded
    // leader recovering from a send-side map error), sweep any dead/exiting
    // sibling persistent windows still referencing this AddressSpace.
    if (thread->thread_group_leader == NULL && thread->address_space != NULL
        && (thread->state >= THREAD_DYING || thread->tg_live_threads <= 1U)) {
        AddressSpace* target_as = thread->address_space;
        for (int i = 0; i < NEVA_MAX_THREADS; i++) {
            IpcWindowSlot* slot = &g_ipc_windows[i];
            if (__atomic_load_n(&slot->owner_as, __ATOMIC_ACQUIRE) != target_as) {
                continue;
            }
            uintptr_t va = 0U;
            uintptr_t pa = 0U;
            uint32_t tid = 0U;
            int is_sib = 0;
            int had_map = 0;
            uint64_t wirq = spinlock_acquire_irqsave(&g_ipc_window_lock.lock);
            if (slot->owner_as == target_as && slot->owner != thread) {
                va = slot->vaddr;
                pa = slot->persistent_pa;
                tid = slot->owner_tid;
                is_sib = slot->is_sibling;
                had_map = slot->mapped;
                slot->owner = NULL;
                slot->owner_as = NULL;
                slot->owner_tid = 0U;
                slot->vaddr = 0U;
                slot->persistent_pa = 0U;
                slot->prev_len = 0U;
                slot->is_sibling = 0U;
                __atomic_store_n(&slot->mapped, 0U, __ATOMIC_RELEASE);
            }
            spinlock_release(&g_ipc_window_lock.lock);
            spinlock_irq_restore(wirq);
            if (va != 0U || pa != 0U) {
                ipc_window_teardown_detached(target_as, va, pa, tid, is_sib,
                                             had_map, 1, 0);
            }
        }
    }

    if (thread->ipc_buf_paddr != 0) {
        ipc_buffer_release(thread->ipc_buf_paddr);
        thread->ipc_buf_paddr = 0;
    }
    thread->ipc_buf_len = 0;
    thread->ipc_buf_caller_va = 0;
    for (int slot = 0; slot < IPC_ASYNC_SLOTS; slot++) {
        if (thread->async_slots[slot].buf_paddr != 0) {
            ipc_buffer_release(thread->async_slots[slot].buf_paddr);
            thread->async_slots[slot].buf_paddr = 0;
        }
        thread->async_slots[slot].buf_len = 0;
    }
}
