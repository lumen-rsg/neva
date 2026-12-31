#define NEVA_HOST_TEST 1

#include "service_queue.h"
#include "service/service_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Include real pager-fault enqueue/cancel, cleanup, and reply units so this
// host test verifies end-to-end payload pool isolation without stubbing it out.
#include "../../core/service/call/cleanup.c"
#include "../../core/service/call/pager_fault.c"
#include "../../core/service/syscall/reply.c"

// ============================================================================
// Minimal Host Stubs for Service Pager-Fault Payload Isolation Tests
// ============================================================================

uint32_t g_service_payload_bytes;
static uint8_t g_bounce_pool[16][4096];
static uint8_t g_bounce_used[16];
static uint32_t g_bounce_live_count;
static uint32_t g_event_signals;
static NevaObject* g_stub_binding_obj;
static NevaStatus g_last_completion_status;
static uint32_t g_completion_calls;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* pointer) { free(pointer); }

uint64_t spinlock_acquire_irqsave(SpinLock* lock) {
    assert(lock->lock == 0U);
    lock->lock = 1U;
    return 0ULL;
}

void spinlock_release(SpinLock* lock) {
    assert(lock->lock == 1U);
    lock->lock = 0U;
}

void spinlock_irq_restore(uint64_t flags) { (void)flags; }

void* physical_to_kernel(uintptr_t paddr) { return (void*)paddr; }

uintptr_t ipc_bounce_allocate(void) {
    for (uint32_t i = 0; i < 16U; i++) {
        if (!g_bounce_used[i]) {
            g_bounce_used[i] = 1U;
            g_bounce_live_count++;
            memset(g_bounce_pool[i], 0, sizeof(g_bounce_pool[i]));
            return (uintptr_t)g_bounce_pool[i];
        }
    }
    return 0U;
}

void ipc_bounce_release(uintptr_t paddr) {
    for (uint32_t i = 0; i < 16U; i++) {
        if ((uintptr_t)g_bounce_pool[i] == paddr && g_bounce_used[i]) {
            g_bounce_used[i] = 0U;
            g_bounce_live_count--;
            return;
        }
    }
}

void ipc_window_clear_active_len(NevaThread* thread) { (void)thread; }
void ipc_window_release_nonpersistent(NevaThread* thread) { (void)thread; }

uint64_t ipc_rendezvous_lock(void) { return 0ULL; }
void ipc_rendezvous_unlock(uint64_t flags) { (void)flags; }

uint64_t scheduler_uptime_ms(void) { return 100ULL; }
NevaThread* scheduler_find_by_pid(uint32_t pid) { (void)pid; return NULL; }
NevaThread* scheduler_get_thread(int idx) { (void)idx; return NULL; }
void scheduler_thread_release(NevaThread* thread) { (void)thread; }

int scheduler_unblock_ipc_reply(NevaThread* thread, BlockReason reason,
                                uint64_t x0, uint64_t x1, uint64_t x2,
                                uint8_t result_count) {
    (void)thread;
    (void)reason;
    (void)x0;
    (void)x1;
    (void)x2;
    (void)result_count;
    return 0;
}

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    if (!object || object->ref_count == 0U) return;
    object->ref_count--;
    if (object->ref_count == 0U && object->vtable && object->vtable->destroy) {
        object->vtable->destroy(object);
    }
}

NevaStatus event_signal(NevaEvent* event, uint64_t delta) {
    (void)event;
    (void)delta;
    g_event_signals++;
    return NEVA_STATUS_OK;
}

int process_handle_release(NevaThread* thread, neva_handle_t handle) {
    (void)thread;
    (void)handle;
    return 0;
}

neva_handle_t process_handle_move(NevaThread* source, NevaThread* target,
                                  neva_handle_t handle, uint32_t rights_mask) {
    (void)source;
    (void)target;
    (void)handle;
    (void)rights_mask;
    return NEVA_INVALID_HANDLE;
}

NevaObject* process_handle_acquire_typed(NevaThread* thread,
                                         neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    (void)thread;
    (void)required_rights;
    (void)expected_type;
    (void)rights_out;
    if (handle == 3U && g_stub_binding_obj) {
        return object_acquire(g_stub_binding_obj);
    }
    return NULL;
}

int copy_to_user(AddressSpace* as, uintptr_t dst, const void* src, size_t n) {
    (void)as;
    (void)dst;
    (void)src;
    (void)n;
    return -1;
}

static void stub_pager_completion(void* context, NevaStatus status,
                                  NevaThread* server) {
    (void)context;
    (void)server;
    g_last_completion_status = status;
    g_completion_calls++;
}

typedef struct {
    uint64_t queue_sequence;
    uint32_t payload;
} TestEntry;

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
}

static int test_pager_fault_payload_pool_isolation(void) {
    int failed = 0;

    __atomic_store_n(&g_service_payload_bytes, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_service_pager_payload_bytes, 0U, __ATOMIC_RELEASE);
    g_bounce_live_count = 0U;
    g_event_signals = 0U;
    g_completion_calls = 0U;

    ServiceCall call_slots[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    NevaEvent recv_event = { 0 };
    object_init_typed(&recv_event.base, NULL, NEVA_OBJECT_EVENT);
    object_acquire(&recv_event.base);

    NevaServicePort port = { 0 };
    object_init_typed(&port.base, NULL, NEVA_OBJECT_SERVICE_PORT);
    object_acquire(&port.base);
    spinlock_init(&port.lock);
    port.generation = 1U;
    port.queue_limit = NEVA_SERVICE_QUEUE_MAX;
    port.inflight_limit = NEVA_SERVICE_INFLIGHT_MAX;
    port.next_queue_sequence = 1ULL;
    port.next_invocation = 1ULL;
    port.calls = call_slots;

    NevaServiceBinding binding = { 0 };
    object_init_typed(&binding.base, NULL, NEVA_OBJECT_SERVICE_BINDING);
    object_acquire(&binding.base);
    binding.port = &port;
    binding.receive_event = &recv_event;
    binding.generation = 1U;
    binding.state = NEVA_SERVICE_BINDING_CURRENT;
    port.current_binding = &binding;
    g_stub_binding_obj = &binding.base;

    NevaObject grant = { 0 };
    object_init_typed(&grant, NULL, NEVA_OBJECT_FRAME_GRANT);
    object_acquire(&grant);

    NevaPagerFaultV1 fault = {
        .magic = NEVA_PAGER_FAULT_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(fault),
        .request = PAGER_REQUEST_PAGE_IN,
        .access = PAGER_ACCESS_READ,
        .fault_cookie = 0x101ULL,
        .pager_id = 11ULL,
        .pager_generation = 1ULL,
        .object_id = 22ULL,
        .object_generation = 1ULL,
        .page_index = 0ULL,
        .frame_handle = 0ULL,
        .reserved0 = 0ULL,
    };
    int dummy_ctx = 1;

    // 1. Completely saturate the unprivileged userspace IPC payload pool.
    failed += expect(
        service_global_payload_reserve(NEVA_SERVICE_GLOBAL_PAYLOAD_MAX) == 0,
        "userspace global payload pool can be saturated");
    failed += expect(
        service_global_payload_reserve(1U) < 0,
        "saturated userspace global pool rejects further user calls");

    // 2. Kernel pager fault delivery MUST still succeed despite full user pool.
    NevaStatus enq = service_port_enqueue_pager_fault(
        &port.base, 1U, &fault, &grant, stub_pager_completion, &dummy_ctx);
    failed += expect(enq == NEVA_STATUS_OK,
                     "pager fault enqueues while userspace payload pool is full");
    failed += expect(
        __atomic_load_n(&g_service_pager_payload_bytes, __ATOMIC_ACQUIRE)
            == sizeof(fault),
        "pager fault charges dedicated pager payload pool");
    failed += expect(
        __atomic_load_n(&g_service_payload_bytes, __ATOMIC_ACQUIRE)
            == NEVA_SERVICE_GLOBAL_PAYLOAD_MAX,
        "pager fault does not disturb userspace payload pool");
    failed += expect(g_event_signals == 1U && port.queued_calls == 1U,
                     "pager fault queued and signaled receive event");

    // 3. Cancel the queued pager fault and verify matching pool release.
    NevaStatus cancel_st = service_port_cancel_pager_fault(
        &port.base, fault.fault_cookie);
    failed += expect(cancel_st == NEVA_STATUS_OK,
                     "pager fault cancellation succeeds");
    failed += expect(
        __atomic_load_n(&g_service_pager_payload_bytes, __ATOMIC_ACQUIRE) == 0U,
        "cancellation releases pager payload pool back to zero");
    failed += expect(
        __atomic_load_n(&g_service_payload_bytes, __ATOMIC_ACQUIRE)
            == NEVA_SERVICE_GLOBAL_PAYLOAD_MAX,
        "cancellation does not decrement userspace payload pool");
    failed += expect(
        port.payload_bytes == 0U && g_bounce_live_count == 0U
            && g_completion_calls == 1U
            && g_last_completion_status == NEVA_STATUS_CANCELLED,
        "cancellation releases bounce buffer and notifies completion");

    // 4. Enqueue another pager fault while user pool is STILL saturated,
    //    simulate dispatch to server, and complete via service_syscall_reply().
    fault.fault_cookie = 0x202ULL;
    enq = service_port_enqueue_pager_fault(
        &port.base, 1U, &fault, &grant, stub_pager_completion, &dummy_ctx);
    failed += expect(enq == NEVA_STATUS_OK,
                     "second pager fault enqueues under full user pool");
    uint32_t slot = service_port_dequeue_slot_locked(&port);
    failed += expect(slot != SERVICE_QUEUE_INDEX_NONE, "dequeued pager slot");
    ServiceCall* dispatched = &port.calls[slot];
    dispatched->state = SERVICE_CALL_DISPATCHED;
    dispatched->binding_generation = binding.generation;
    port.queued_calls--;
    port.inflight_calls++;

    NevaThread server = { 0 };
    server.service_binding = &binding;
    server.service_invocation_id = dispatched->invocation_id;

    TrapFrame frame = { 0 };
    frame.x[0] = 3U; // binding handle
    frame.x[1] = dispatched->invocation_id;
    frame.x[2] = (uint64_t)(int64_t)NEVA_STATUS_OK;
    frame.x[3] = NEVA_INVALID_HANDLE;

    (void)service_syscall_reply(&frame, &server);
    failed += expect((NevaStatus)(int64_t)frame.x[0] == NEVA_STATUS_OK,
                     "service_syscall_reply completes pager fault");
    failed += expect(
        __atomic_load_n(&g_service_pager_payload_bytes, __ATOMIC_ACQUIRE) == 0U,
        "reply releases dedicated pager payload pool");
    failed += expect(
        __atomic_load_n(&g_service_payload_bytes, __ATOMIC_ACQUIRE)
            == NEVA_SERVICE_GLOBAL_PAYLOAD_MAX,
        "reply leaves userspace payload pool intact");
    failed += expect(
        port.payload_bytes == 0U && g_bounce_live_count == 0U
            && g_completion_calls == 2U
            && g_last_completion_status == NEVA_STATUS_OK,
        "reply notifies pager completion and frees bounce page");

    // 5. Verify dedicated pager cap enforces its own ceiling cleanly.
    failed += expect(
        service_pager_payload_reserve(NEVA_SERVICE_PAGER_GLOBAL_PAYLOAD_MAX)
            == 0,
        "dedicated pager pool can reach its own cap");
    fault.fault_cookie = 0x303ULL;
    failed += expect(
        service_port_enqueue_pager_fault(
            &port.base, 1U, &fault, &grant, stub_pager_completion, &dummy_ctx)
            == NEVA_STATUS_LIMIT_REACHED,
        "pager pool cap enforced when pager pool itself is full");
    service_pager_payload_release(NEVA_SERVICE_PAGER_GLOBAL_PAYLOAD_MAX);

    // 6. Verify user-call release decrements only the userspace pool.
    ServiceCall user_call = {
        .pager_delivery = 0U,
        .payload_length = 4096U,
    };
    service_release_call_resources_no_port_lock(&user_call);
    failed += expect(
        __atomic_load_n(&g_service_payload_bytes, __ATOMIC_ACQUIRE)
            == NEVA_SERVICE_GLOBAL_PAYLOAD_MAX - 4096U,
        "user-call cleanup decrements userspace global payload pool");
    failed += expect(
        __atomic_load_n(&g_service_pager_payload_bytes, __ATOMIC_ACQUIRE) == 0U,
        "user-call cleanup never underflows pager payload pool");
    service_global_payload_release(NEVA_SERVICE_GLOBAL_PAYLOAD_MAX - 4096U);

    return failed;
}

int main(void) {
    int failed = 0;
    TestEntry entries[4] = { 0 };

    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4)
            == SERVICE_QUEUE_INDEX_NONE,
        "empty queue has no selected slot");

    // A later admission reuses a lower array slot. Receive must still select
    // the older sequence in the higher slot.
    entries[3] = (TestEntry){ .queue_sequence = 41, .payload = 1 };
    entries[0] = (TestEntry){ .queue_sequence = 42, .payload = 2 };
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 3,
        "slot reuse cannot overtake an older admission");

    entries[3].queue_sequence = 0;
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 0,
        "dispatch exposes the next admitted call");

    entries[2] = (TestEntry){
        .queue_sequence = UINT64_MAX,
        .payload = 3,
    };
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 0,
        "large sequence does not wrap ahead of an older call");
    failed += expect(
        service_queue_oldest_index(NULL, sizeof(entries[0]), 4)
            == SERVICE_QUEUE_INDEX_NONE
            && service_queue_oldest_index(entries, 1, 4)
                   == SERVICE_QUEUE_INDEX_NONE,
        "invalid storage fails closed");

    failed += test_pager_fault_payload_pool_isolation();

    if (failed) return 1;
    puts("service_queue_test: PASS");
    return 0;
}
