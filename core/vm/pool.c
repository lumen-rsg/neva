#include "vm_internal.h"

#include "spinlock.h"
#include "vm_failure.h"

#ifdef NEVA_HOST_TEST
#include <stdlib.h>
#else
#include "physical_access.h"
#include "pmm.h"
#endif

#define VM_RETAINED_TABLE_POOL_COUNT 64U
#define VM_RETAINED_POOL_NODES 65536U
#define VM_FAULT_CLAIM_POOL_NODES 2048U

#define VM_AREA_STATIC_SEED 128U
#define VM_RETAINED_STATIC_SEED 64U
#define VM_FAULT_CLAIM_STATIC_SEED 32U
#define VM_RETAINED_TABLE_STATIC_SEED 2U

#define VM_NODE_POOL_RETAINED    0U
#define VM_NODE_POOL_FAULT_CLAIM 1U

_Static_assert((USER_PAGE_SIZE & (USER_PAGE_SIZE - 1U)) == 0U,
               "USER_PAGE_SIZE must be a power of two");

typedef struct VmSlabHeader {
    struct VmSlabHeader* partial_prev;
    struct VmSlabHeader* partial_next;
#ifdef NEVA_HOST_TEST
    struct VmSlabHeader* all_prev;
    struct VmSlabHeader* all_next;
#endif
    void* free_head;
    uint32_t in_use;
    uint32_t capacity;
    uint8_t on_partial;
    uint8_t kind;
} VmSlabHeader;

typedef struct VmRetainedTableSlot {
    union {
        VmRetainedPage* buckets[VM_RETAINED_DYNAMIC_BUCKETS];
        struct VmRetainedTableSlot* next;
    };
} VmRetainedTableSlot;

#ifdef NEVA_HOST_TEST
typedef struct VmHostTableRecord {
    VmRetainedPage** table;
    struct VmHostTableRecord* next;
} VmHostTableRecord;
#endif

static VmArea g_vm_area_seed[VM_AREA_STATIC_SEED];
static VmRetainedPage g_vm_retained_seed[VM_RETAINED_STATIC_SEED];
static VmRetainedPage g_vm_fault_claim_seed[VM_FAULT_CLAIM_STATIC_SEED];
static VmRetainedTableSlot g_vm_retained_table_seed[VM_RETAINED_TABLE_STATIC_SEED];

static struct {
    _Alignas(64) SpinLock lock;
    VmArea* static_free;
    VmSlabHeader* partial_slabs;
#ifdef NEVA_HOST_TEST
    VmSlabHeader* all_slabs;
#endif
    size_t in_use;
} g_vm_area_pool;

static struct {
    _Alignas(64) SpinLock lock;
    VmRetainedPage* static_free;
    VmSlabHeader* partial_slabs;
#ifdef NEVA_HOST_TEST
    VmSlabHeader* all_slabs;
#endif
    size_t in_use;
} g_vm_retained_pool;

static struct {
    _Alignas(64) SpinLock lock;
    VmRetainedPage* static_free;
    VmSlabHeader* partial_slabs;
#ifdef NEVA_HOST_TEST
    VmSlabHeader* all_slabs;
#endif
    size_t in_use;
} g_vm_fault_claim_pool;

static struct {
    _Alignas(64) SpinLock lock;
    VmRetainedTableSlot* static_free;
    size_t in_use;
#ifdef NEVA_HOST_TEST
    VmHostTableRecord* host_tables;
#endif
} g_vm_retained_table_pool;

static void* alloc_slab_page(void) {
#ifdef NEVA_HOST_TEST
    return aligned_alloc(USER_PAGE_SIZE, USER_PAGE_SIZE);
#else
    uintptr_t physical = pmm_alloc_page();
    if (physical == 0) return NULL;
    return physical_to_kernel(physical);
#endif
}

static void free_slab_page(void* page) {
    if (!page) return;
#ifdef NEVA_HOST_TEST
    free(page);
#else
    pmm_free_page(kernel_to_physical(page));
#endif
}

static size_t slab_header_aligned_size(void) {
    size_t size = sizeof(VmSlabHeader);
    return (size + 15U) & ~(size_t)15U;
}

static void slab_partial_push(VmSlabHeader** head, VmSlabHeader* slab) {
    slab->partial_prev = NULL;
    slab->partial_next = *head;
    if (*head) (*head)->partial_prev = slab;
    *head = slab;
    slab->on_partial = 1U;
}

static void slab_partial_unlink(VmSlabHeader** head, VmSlabHeader* slab) {
    if (!slab->on_partial) return;
    if (slab->partial_prev) slab->partial_prev->partial_next = slab->partial_next;
    else if (*head == slab) *head = slab->partial_next;
    if (slab->partial_next) slab->partial_next->partial_prev = slab->partial_prev;
    slab->partial_prev = NULL;
    slab->partial_next = NULL;
    slab->on_partial = 0U;
}

#ifdef NEVA_HOST_TEST
static void slab_all_push(VmSlabHeader** head, VmSlabHeader* slab) {
    slab->all_prev = NULL;
    slab->all_next = *head;
    if (*head) (*head)->all_prev = slab;
    *head = slab;
}

static void slab_all_unlink(VmSlabHeader** head, VmSlabHeader* slab) {
    if (slab->all_prev) slab->all_prev->all_next = slab->all_next;
    else if (*head == slab) *head = slab->all_next;
    if (slab->all_next) slab->all_next->all_prev = slab->all_prev;
    slab->all_prev = NULL;
    slab->all_next = NULL;
}

static void slab_all_drain(VmSlabHeader** head) {
    VmSlabHeader* slab = *head;
    *head = NULL;
    while (slab) {
        VmSlabHeader* next = slab->all_next;
        free_slab_page(slab);
        slab = next;
    }
}
#endif

static VmSlabHeader* area_slab_create(void) {
    uint8_t* page = (uint8_t*)alloc_slab_page();
    if (!page) return NULL;
    VmSlabHeader* slab = (VmSlabHeader*)(void*)page;
    *slab = (VmSlabHeader){ 0 };
    size_t offset = slab_header_aligned_size();
    size_t count = (USER_PAGE_SIZE - offset) / sizeof(VmArea);
    VmArea* nodes = (VmArea*)(void*)(page + offset);
    VmArea* free_list = NULL;
    for (size_t i = count; i > 0; i--) {
        VmArea* n = &nodes[i - 1U];
        n->next = free_list;
        n->pool_is_dynamic = 1U;
        free_list = n;
    }
    slab->free_head = free_list;
    slab->capacity = (uint32_t)count;
    return slab;
}

static VmSlabHeader* retained_slab_create(uint8_t pool_kind) {
    uint8_t* page = (uint8_t*)alloc_slab_page();
    if (!page) return NULL;
    VmSlabHeader* slab = (VmSlabHeader*)(void*)page;
    *slab = (VmSlabHeader){ 0 };
    slab->kind = pool_kind;
    size_t offset = slab_header_aligned_size();
    size_t count = (USER_PAGE_SIZE - offset) / sizeof(VmRetainedPage);
    VmRetainedPage* nodes = (VmRetainedPage*)(void*)(page + offset);
    VmRetainedPage* free_list = NULL;
    for (size_t i = count; i > 0; i--) {
        VmRetainedPage* n = &nodes[i - 1U];
        n->claim_id = 0;
        n->pool_kind = pool_kind;
        n->pool_is_dynamic = 1U;
        n->next = free_list;
        free_list = n;
    }
    slab->free_head = free_list;
    slab->capacity = (uint32_t)count;
    return slab;
}

static void init_area_node(VmArea* node) {
    node->prev = NULL;
    node->next = NULL;
    node->rb_parent = NULL;
    node->rb_left = NULL;
    node->rb_right = NULL;
    node->rb_subtree_gap = 0;
    node->rb_color = 0;
    node->rmap_owner = NULL;
    node->rmap_prev = NULL;
    node->rmap_next = NULL;
    node->rmap_linked = 0;
}

static void init_retained_node(VmRetainedPage* node) {
    node->prev = NULL;
    node->next = NULL;
    node->hash_next = NULL;
}

VmArea* vm_area_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;

    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool.lock);
    if (g_vm_area_pool.in_use >= VM_GLOBAL_AREA_NODES) {
        spinlock_release(&g_vm_area_pool.lock);
        spinlock_irq_restore(irq_state);
        return NULL;
    }
    VmArea* node = g_vm_area_pool.static_free;
    if (node) {
        g_vm_area_pool.static_free = node->next;
        g_vm_area_pool.in_use++;
        spinlock_release(&g_vm_area_pool.lock);
        spinlock_irq_restore(irq_state);
        init_area_node(node);
        return node;
    }
    if (g_vm_area_pool.partial_slabs) {
        VmSlabHeader* slab = g_vm_area_pool.partial_slabs;
        node = (VmArea*)slab->free_head;
        slab->free_head = node->next;
        slab->in_use++;
        if (!slab->free_head) {
            slab_partial_unlink(&g_vm_area_pool.partial_slabs, slab);
        }
        g_vm_area_pool.in_use++;
        spinlock_release(&g_vm_area_pool.lock);
        spinlock_irq_restore(irq_state);
        init_area_node(node);
        return node;
    }
    spinlock_release(&g_vm_area_pool.lock);
    spinlock_irq_restore(irq_state);

    VmSlabHeader* new_slab = area_slab_create();
    if (!new_slab) return NULL;

    irq_state = spinlock_acquire_irqsave(&g_vm_area_pool.lock);
    if (g_vm_area_pool.in_use >= VM_GLOBAL_AREA_NODES) {
        spinlock_release(&g_vm_area_pool.lock);
        spinlock_irq_restore(irq_state);
        free_slab_page(new_slab);
        return NULL;
    }
    node = (VmArea*)new_slab->free_head;
    new_slab->free_head = node->next;
    new_slab->in_use = 1U;
    if (new_slab->free_head) {
        slab_partial_push(&g_vm_area_pool.partial_slabs, new_slab);
    }
#ifdef NEVA_HOST_TEST
    slab_all_push(&g_vm_area_pool.all_slabs, new_slab);
#endif
    g_vm_area_pool.in_use++;
    spinlock_release(&g_vm_area_pool.lock);
    spinlock_irq_restore(irq_state);
    init_area_node(node);
    return node;
}

void vm_area_node_release(VmArea* node) {
    if (!node) return;
    VmSlabHeader* empty_slab = NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool.lock);
    if (g_vm_area_pool.in_use > 0) g_vm_area_pool.in_use--;
    if (!node->pool_is_dynamic) {
        node->next = g_vm_area_pool.static_free;
        g_vm_area_pool.static_free = node;
    } else {
        VmSlabHeader* slab = (VmSlabHeader*)(void*)(
            (uintptr_t)node & ~(uintptr_t)(USER_PAGE_SIZE - 1U));
        int was_full = (slab->free_head == NULL);
        node->next = (VmArea*)slab->free_head;
        slab->free_head = node;
        if (slab->in_use > 0) slab->in_use--;
        if (slab->in_use == 0) {
            slab_partial_unlink(&g_vm_area_pool.partial_slabs, slab);
#ifdef NEVA_HOST_TEST
            slab_all_unlink(&g_vm_area_pool.all_slabs, slab);
#endif
            empty_slab = slab;
        } else if (was_full) {
            slab_partial_push(&g_vm_area_pool.partial_slabs, slab);
        }
    }
    spinlock_release(&g_vm_area_pool.lock);
    spinlock_irq_restore(irq_state);
    if (empty_slab) free_slab_page(empty_slab);
}

static VmRetainedPage* retained_pool_acquire_one(
        SpinLock* lock, VmRetainedPage** static_free,
        VmSlabHeader** partial_slabs,
#ifdef NEVA_HOST_TEST
        VmSlabHeader** all_slabs,
#endif
        size_t* in_use, size_t max_nodes, uint8_t pool_kind) {
    uint64_t irq_state = spinlock_acquire_irqsave(lock);
    if (*in_use >= max_nodes) {
        spinlock_release(lock);
        spinlock_irq_restore(irq_state);
        return NULL;
    }
    VmRetainedPage* node = *static_free;
    if (node) {
        *static_free = node->next;
        (*in_use)++;
        spinlock_release(lock);
        spinlock_irq_restore(irq_state);
        init_retained_node(node);
        return node;
    }
    if (*partial_slabs) {
        VmSlabHeader* slab = *partial_slabs;
        node = (VmRetainedPage*)slab->free_head;
        slab->free_head = node->next;
        slab->in_use++;
        if (!slab->free_head) {
            slab_partial_unlink(partial_slabs, slab);
        }
        (*in_use)++;
        spinlock_release(lock);
        spinlock_irq_restore(irq_state);
        init_retained_node(node);
        return node;
    }
    spinlock_release(lock);
    spinlock_irq_restore(irq_state);

    VmSlabHeader* new_slab = retained_slab_create(pool_kind);
    if (!new_slab) return NULL;

    irq_state = spinlock_acquire_irqsave(lock);
    if (*in_use >= max_nodes) {
        spinlock_release(lock);
        spinlock_irq_restore(irq_state);
        free_slab_page(new_slab);
        return NULL;
    }
    node = (VmRetainedPage*)new_slab->free_head;
    new_slab->free_head = node->next;
    new_slab->in_use = 1U;
    if (new_slab->free_head) {
        slab_partial_push(partial_slabs, new_slab);
    }
#ifdef NEVA_HOST_TEST
    slab_all_push(all_slabs, new_slab);
#endif
    (*in_use)++;
    spinlock_release(lock);
    spinlock_irq_restore(irq_state);
    init_retained_node(node);
    return node;
}

VmRetainedPage* vm_retained_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    return retained_pool_acquire_one(
        &g_vm_retained_pool.lock, &g_vm_retained_pool.static_free,
        &g_vm_retained_pool.partial_slabs,
#ifdef NEVA_HOST_TEST
        &g_vm_retained_pool.all_slabs,
#endif
        &g_vm_retained_pool.in_use, VM_RETAINED_POOL_NODES,
        VM_NODE_POOL_RETAINED);
}

int vm_retained_nodes_acquire_batch(size_t count, VmRetainedPage** head_out) {
    if (!head_out) return 0;
    *head_out = NULL;
    if (count == 0) return 1;

    for (size_t i = 0; i < count; i++) {
        if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return 0;
    }

    VmRetainedPage* head = NULL;
    size_t acquired = 0;
    while (acquired < count) {
        uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool.lock);
        if (g_vm_retained_pool.in_use + (count - acquired)
            > VM_RETAINED_POOL_NODES) {
            spinlock_release(&g_vm_retained_pool.lock);
            spinlock_irq_restore(irq_state);
            vm_retained_nodes_release_list(head);
            return 0;
        }
        while (acquired < count && g_vm_retained_pool.static_free) {
            VmRetainedPage* node = g_vm_retained_pool.static_free;
            g_vm_retained_pool.static_free = node->next;
            g_vm_retained_pool.in_use++;
            node->prev = NULL;
            node->hash_next = NULL;
            node->next = head;
            head = node;
            acquired++;
        }
        while (acquired < count && g_vm_retained_pool.partial_slabs) {
            VmSlabHeader* slab = g_vm_retained_pool.partial_slabs;
            VmRetainedPage* node = (VmRetainedPage*)slab->free_head;
            slab->free_head = node->next;
            slab->in_use++;
            if (!slab->free_head) {
                slab_partial_unlink(&g_vm_retained_pool.partial_slabs, slab);
            }
            g_vm_retained_pool.in_use++;
            node->prev = NULL;
            node->hash_next = NULL;
            node->next = head;
            head = node;
            acquired++;
        }
        spinlock_release(&g_vm_retained_pool.lock);
        spinlock_irq_restore(irq_state);

        if (acquired < count) {
            VmSlabHeader* new_slab = retained_slab_create(VM_NODE_POOL_RETAINED);
            if (!new_slab) {
                vm_retained_nodes_release_list(head);
                return 0;
            }
            irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool.lock);
            if (g_vm_retained_pool.in_use + (count - acquired)
                > VM_RETAINED_POOL_NODES) {
                spinlock_release(&g_vm_retained_pool.lock);
                spinlock_irq_restore(irq_state);
                free_slab_page(new_slab);
                vm_retained_nodes_release_list(head);
                return 0;
            }
            while (acquired < count && new_slab->free_head) {
                VmRetainedPage* node = (VmRetainedPage*)new_slab->free_head;
                new_slab->free_head = node->next;
                new_slab->in_use++;
                g_vm_retained_pool.in_use++;
                node->prev = NULL;
                node->hash_next = NULL;
                node->next = head;
                head = node;
                acquired++;
            }
            if (new_slab->free_head) {
                slab_partial_push(&g_vm_retained_pool.partial_slabs, new_slab);
            }
#ifdef NEVA_HOST_TEST
            slab_all_push(&g_vm_retained_pool.all_slabs, new_slab);
#endif
            spinlock_release(&g_vm_retained_pool.lock);
            spinlock_irq_restore(irq_state);
        }
    }
    *head_out = head;
    return 1;
}

VmRetainedPage* vm_fault_claim_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    return retained_pool_acquire_one(
        &g_vm_fault_claim_pool.lock, &g_vm_fault_claim_pool.static_free,
        &g_vm_fault_claim_pool.partial_slabs,
#ifdef NEVA_HOST_TEST
        &g_vm_fault_claim_pool.all_slabs,
#endif
        &g_vm_fault_claim_pool.in_use, VM_FAULT_CLAIM_POOL_NODES,
        VM_NODE_POOL_FAULT_CLAIM);
}

static void retained_pool_release_one_locked(
        VmRetainedPage* node, VmRetainedPage** static_free,
        VmSlabHeader** partial_slabs,
#ifdef NEVA_HOST_TEST
        VmSlabHeader** all_slabs,
#endif
        size_t* in_use, VmSlabHeader** empty_head) {
    if (*in_use > 0) (*in_use)--;
    if (!node->pool_is_dynamic) {
        node->next = *static_free;
        *static_free = node;
        return;
    }
    VmSlabHeader* slab = (VmSlabHeader*)(void*)(
        (uintptr_t)node & ~(uintptr_t)(USER_PAGE_SIZE - 1U));
    int was_full = (slab->free_head == NULL);
    node->next = (VmRetainedPage*)slab->free_head;
    slab->free_head = node;
    if (slab->in_use > 0) slab->in_use--;
    if (slab->in_use == 0) {
        slab_partial_unlink(partial_slabs, slab);
#ifdef NEVA_HOST_TEST
        slab_all_unlink(all_slabs, slab);
#endif
        slab->partial_next = *empty_head;
        *empty_head = slab;
    } else if (was_full) {
        slab_partial_push(partial_slabs, slab);
    }
}

static void free_empty_slab_list(VmSlabHeader* empty) {
    while (empty) {
        VmSlabHeader* next = empty->partial_next;
        free_slab_page(empty);
        empty = next;
    }
}

void vm_retained_node_release(VmRetainedPage* node) {
    if (!node) return;
    node->prev = NULL;
    node->hash_next = NULL;
    VmSlabHeader* empty = NULL;
    if (node->pool_kind == VM_NODE_POOL_FAULT_CLAIM) {
        uint64_t irq_state = spinlock_acquire_irqsave(
            &g_vm_fault_claim_pool.lock);
        retained_pool_release_one_locked(
            node, &g_vm_fault_claim_pool.static_free,
            &g_vm_fault_claim_pool.partial_slabs,
#ifdef NEVA_HOST_TEST
            &g_vm_fault_claim_pool.all_slabs,
#endif
            &g_vm_fault_claim_pool.in_use, &empty);
        spinlock_release(&g_vm_fault_claim_pool.lock);
        spinlock_irq_restore(irq_state);
        free_empty_slab_list(empty);
        return;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool.lock);
    retained_pool_release_one_locked(
        node, &g_vm_retained_pool.static_free,
        &g_vm_retained_pool.partial_slabs,
#ifdef NEVA_HOST_TEST
        &g_vm_retained_pool.all_slabs,
#endif
        &g_vm_retained_pool.in_use, &empty);
    spinlock_release(&g_vm_retained_pool.lock);
    spinlock_irq_restore(irq_state);
    free_empty_slab_list(empty);
}

void vm_retained_nodes_release_list(VmRetainedPage* head) {
    if (!head) return;
    VmSlabHeader* empty = NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool.lock);
    while (head) {
        VmRetainedPage* next = head->next;
        head->prev = NULL;
        head->hash_next = NULL;
        retained_pool_release_one_locked(
            head, &g_vm_retained_pool.static_free,
            &g_vm_retained_pool.partial_slabs,
#ifdef NEVA_HOST_TEST
            &g_vm_retained_pool.all_slabs,
#endif
            &g_vm_retained_pool.in_use, &empty);
        head = next;
    }
    spinlock_release(&g_vm_retained_pool.lock);
    spinlock_irq_restore(irq_state);
    free_empty_slab_list(empty);
}

VmRetainedPage** vm_retained_table_acquire(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(
        &g_vm_retained_table_pool.lock);
    if (g_vm_retained_table_pool.in_use >= VM_RETAINED_TABLE_POOL_COUNT) {
        spinlock_release(&g_vm_retained_table_pool.lock);
        spinlock_irq_restore(irq_state);
        return NULL;
    }
    VmRetainedTableSlot* slot = g_vm_retained_table_pool.static_free;
    if (slot) {
        g_vm_retained_table_pool.static_free = slot->next;
        g_vm_retained_table_pool.in_use++;
        spinlock_release(&g_vm_retained_table_pool.lock);
        spinlock_irq_restore(irq_state);
        for (size_t i = 0; i < VM_RETAINED_DYNAMIC_BUCKETS; i++) {
            slot->buckets[i] = NULL;
        }
        return slot->buckets;
    }
    g_vm_retained_table_pool.in_use++;
    spinlock_release(&g_vm_retained_table_pool.lock);
    spinlock_irq_restore(irq_state);

    VmRetainedPage** table = (VmRetainedPage**)alloc_slab_page();
    if (!table) {
        irq_state = spinlock_acquire_irqsave(&g_vm_retained_table_pool.lock);
        if (g_vm_retained_table_pool.in_use > 0) {
            g_vm_retained_table_pool.in_use--;
        }
        spinlock_release(&g_vm_retained_table_pool.lock);
        spinlock_irq_restore(irq_state);
        return NULL;
    }
    for (size_t i = 0; i < VM_RETAINED_DYNAMIC_BUCKETS; i++) {
        table[i] = NULL;
    }
#ifdef NEVA_HOST_TEST
    VmHostTableRecord* rec = (VmHostTableRecord*)malloc(sizeof(*rec));
    if (rec) {
        rec->table = table;
        irq_state = spinlock_acquire_irqsave(&g_vm_retained_table_pool.lock);
        rec->next = g_vm_retained_table_pool.host_tables;
        g_vm_retained_table_pool.host_tables = rec;
        spinlock_release(&g_vm_retained_table_pool.lock);
        spinlock_irq_restore(irq_state);
    }
#endif
    return table;
}

void vm_retained_table_release(VmRetainedPage** table) {
    if (!table) return;
    VmRetainedTableSlot* slot = (VmRetainedTableSlot*)(void*)table;
    int is_static = (slot >= g_vm_retained_table_seed
                     && slot < g_vm_retained_table_seed
                                   + VM_RETAINED_TABLE_STATIC_SEED);
    uint64_t irq_state = spinlock_acquire_irqsave(
        &g_vm_retained_table_pool.lock);
    if (g_vm_retained_table_pool.in_use > 0) {
        g_vm_retained_table_pool.in_use--;
    }
    if (is_static) {
        slot->next = g_vm_retained_table_pool.static_free;
        g_vm_retained_table_pool.static_free = slot;
    }
#ifdef NEVA_HOST_TEST
    else {
        VmHostTableRecord** link = &g_vm_retained_table_pool.host_tables;
        while (*link) {
            if ((*link)->table == table) {
                VmHostTableRecord* dead = *link;
                *link = dead->next;
                free(dead);
                break;
            }
            link = &(*link)->next;
        }
    }
#endif
    spinlock_release(&g_vm_retained_table_pool.lock);
    spinlock_irq_restore(irq_state);
    if (!is_static) free_slab_page(table);
}

void vm_area_pool_init(void) {
#ifdef NEVA_HOST_TEST
    slab_all_drain(&g_vm_area_pool.all_slabs);
    slab_all_drain(&g_vm_retained_pool.all_slabs);
    slab_all_drain(&g_vm_fault_claim_pool.all_slabs);
    while (g_vm_retained_table_pool.host_tables) {
        VmHostTableRecord* rec = g_vm_retained_table_pool.host_tables;
        g_vm_retained_table_pool.host_tables = rec->next;
        free_slab_page(rec->table);
        free(rec);
    }
#endif
    spinlock_init(&g_vm_area_pool.lock);
    g_vm_area_pool.static_free = NULL;
    g_vm_area_pool.partial_slabs = NULL;
    g_vm_area_pool.in_use = 0;
    for (size_t i = 0; i < VM_AREA_STATIC_SEED; i++) {
        g_vm_area_seed[i].pool_is_dynamic = 0U;
        g_vm_area_seed[i].next = g_vm_area_pool.static_free;
        g_vm_area_pool.static_free = &g_vm_area_seed[i];
    }

    spinlock_init(&g_vm_retained_pool.lock);
    g_vm_retained_pool.static_free = NULL;
    g_vm_retained_pool.partial_slabs = NULL;
    g_vm_retained_pool.in_use = 0;
    for (size_t i = 0; i < VM_RETAINED_STATIC_SEED; i++) {
        g_vm_retained_seed[i].pool_kind = VM_NODE_POOL_RETAINED;
        g_vm_retained_seed[i].pool_is_dynamic = 0U;
        g_vm_retained_seed[i].next = g_vm_retained_pool.static_free;
        g_vm_retained_pool.static_free = &g_vm_retained_seed[i];
    }

    spinlock_init(&g_vm_fault_claim_pool.lock);
    g_vm_fault_claim_pool.static_free = NULL;
    g_vm_fault_claim_pool.partial_slabs = NULL;
    g_vm_fault_claim_pool.in_use = 0;
    for (size_t i = 0; i < VM_FAULT_CLAIM_STATIC_SEED; i++) {
        g_vm_fault_claim_seed[i].pool_kind = VM_NODE_POOL_FAULT_CLAIM;
        g_vm_fault_claim_seed[i].pool_is_dynamic = 0U;
        g_vm_fault_claim_seed[i].next = g_vm_fault_claim_pool.static_free;
        g_vm_fault_claim_pool.static_free = &g_vm_fault_claim_seed[i];
    }

    spinlock_init(&g_vm_retained_table_pool.lock);
    g_vm_retained_table_pool.static_free = NULL;
    g_vm_retained_table_pool.in_use = 0;
    for (size_t i = 0; i < VM_RETAINED_TABLE_STATIC_SEED; i++) {
        g_vm_retained_table_seed[i].next = g_vm_retained_table_pool.static_free;
        g_vm_retained_table_pool.static_free = &g_vm_retained_table_seed[i];
    }

    vm_backing_pool_init();
}

size_t vm_area_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool.lock);
    size_t count = g_vm_area_pool.in_use <= VM_GLOBAL_AREA_NODES
        ? VM_GLOBAL_AREA_NODES - g_vm_area_pool.in_use : 0U;
    spinlock_release(&g_vm_area_pool.lock);
    spinlock_irq_restore(irq_state);
    return count;
}

size_t vm_retained_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool.lock);
    size_t count = g_vm_retained_pool.in_use <= VM_RETAINED_POOL_NODES
        ? VM_RETAINED_POOL_NODES - g_vm_retained_pool.in_use : 0U;
    spinlock_release(&g_vm_retained_pool.lock);
    spinlock_irq_restore(irq_state);
    return count;
}
