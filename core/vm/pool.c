#include "vm_internal.h"

#include "spinlock.h"
#include "vm_failure.h"

#define VM_RETAINED_TABLE_POOL_COUNT 64U
#define VM_RETAINED_POOL_NODES 65536U
#define VM_FAULT_CLAIM_POOL_NODES 2048U

typedef struct VmRetainedTableSlot {
    union {
        VmRetainedPage* buckets[VM_RETAINED_DYNAMIC_BUCKETS];
        struct VmRetainedTableSlot* next;
    };
} VmRetainedTableSlot;

static VmArea g_vm_area_nodes[VM_GLOBAL_AREA_NODES];
static VmArea* g_vm_area_free;
static size_t g_vm_area_free_count;
static SpinLock g_vm_area_pool_lock;
static VmRetainedPage g_vm_retained_nodes[VM_RETAINED_POOL_NODES];
static VmRetainedPage* g_vm_retained_free;
static size_t g_vm_retained_free_count;
static SpinLock g_vm_retained_pool_lock;
static VmRetainedPage g_vm_fault_claim_nodes[VM_FAULT_CLAIM_POOL_NODES];
static VmRetainedPage* g_vm_fault_claim_free;
static SpinLock g_vm_fault_claim_pool_lock;
static VmRetainedTableSlot g_vm_retained_tables[VM_RETAINED_TABLE_POOL_COUNT];
static VmRetainedTableSlot* g_vm_retained_table_free;
static SpinLock g_vm_retained_table_lock;

VmArea* vm_area_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    VmArea* node = g_vm_area_free;
    if (node) {
        g_vm_area_free = node->next;
        g_vm_area_free_count--;
        node->next = NULL;
        node->rmap_owner = NULL;
        node->rmap_prev = NULL;
        node->rmap_next = NULL;
        node->rmap_linked = 0;
    }
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
    return node;
}

void vm_area_node_release(VmArea* node) {
    if (!node) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    node->next = g_vm_area_free;
    g_vm_area_free = node;
    g_vm_area_free_count++;
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
}

VmRetainedPage* vm_retained_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    VmRetainedPage* node = g_vm_retained_free;
    if (node) {
        g_vm_retained_free = node->next;
        g_vm_retained_free_count--;
        node->prev = NULL;
        node->next = NULL;
        node->hash_next = NULL;
    }
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
    return node;
}

VmRetainedPage* vm_fault_claim_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_fault_claim_pool_lock);
    VmRetainedPage* node = g_vm_fault_claim_free;
    if (node) {
        g_vm_fault_claim_free = node->next;
        node->prev = NULL;
        node->next = NULL;
        node->hash_next = NULL;
    }
    spinlock_release(&g_vm_fault_claim_pool_lock);
    spinlock_irq_restore(irq_state);
    return node;
}

void vm_retained_node_release(VmRetainedPage* node) {
    if (!node) return;
    node->prev = NULL;
    node->hash_next = NULL;
    if (node >= g_vm_fault_claim_nodes
        && node < g_vm_fault_claim_nodes + VM_FAULT_CLAIM_POOL_NODES) {
        uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_fault_claim_pool_lock);
        node->next = g_vm_fault_claim_free;
        g_vm_fault_claim_free = node;
        spinlock_release(&g_vm_fault_claim_pool_lock);
        spinlock_irq_restore(irq_state);
        return;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    node->next = g_vm_retained_free;
    g_vm_retained_free = node;
    g_vm_retained_free_count++;
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
}

VmRetainedPage** vm_retained_table_acquire(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_table_lock);
    VmRetainedTableSlot* slot = g_vm_retained_table_free;
    if (slot) {
        g_vm_retained_table_free = slot->next;
    }
    spinlock_release(&g_vm_retained_table_lock);
    spinlock_irq_restore(irq_state);
    if (!slot) return NULL;
    for (size_t i = 0; i < VM_RETAINED_DYNAMIC_BUCKETS; i++) {
        slot->buckets[i] = NULL;
    }
    return slot->buckets;
}

void vm_retained_table_release(VmRetainedPage** table) {
    if (!table) return;
    VmRetainedTableSlot* slot = (VmRetainedTableSlot*)(void*)table;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_table_lock);
    slot->next = g_vm_retained_table_free;
    g_vm_retained_table_free = slot;
    spinlock_release(&g_vm_retained_table_lock);
    spinlock_irq_restore(irq_state);
}

void vm_area_pool_init(void) {
    spinlock_init(&g_vm_area_pool_lock);
    g_vm_area_free = NULL;
    g_vm_area_free_count = 0;
    for (size_t i = 0; i < VM_GLOBAL_AREA_NODES; i++) {
        g_vm_area_nodes[i].next = g_vm_area_free;
        g_vm_area_free = &g_vm_area_nodes[i];
        g_vm_area_free_count++;
    }
    spinlock_init(&g_vm_retained_pool_lock);
    spinlock_init(&g_vm_fault_claim_pool_lock);
    spinlock_init(&g_vm_retained_table_lock);
    vm_backing_pool_init();
    g_vm_retained_free = NULL;
    g_vm_retained_free_count = 0;
    for (size_t i = 0; i < VM_RETAINED_POOL_NODES; i++) {
        g_vm_retained_nodes[i].next = g_vm_retained_free;
        g_vm_retained_free = &g_vm_retained_nodes[i];
        g_vm_retained_free_count++;
    }
    g_vm_fault_claim_free = NULL;
    for (size_t i = 0; i < VM_FAULT_CLAIM_POOL_NODES; i++) {
        g_vm_fault_claim_nodes[i].next = g_vm_fault_claim_free;
        g_vm_fault_claim_free = &g_vm_fault_claim_nodes[i];
    }
    g_vm_retained_table_free = NULL;
    for (size_t i = 0; i < VM_RETAINED_TABLE_POOL_COUNT; i++) {
        g_vm_retained_tables[i].next = g_vm_retained_table_free;
        g_vm_retained_table_free = &g_vm_retained_tables[i];
    }
}

size_t vm_area_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    size_t count = g_vm_area_free_count;
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
    return count;
}

size_t vm_retained_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    size_t count = g_vm_retained_free_count;
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
    return count;
}
