// Exercise the actual transport with deterministic allocation/publication
// failures. QEMU covers real handle inheritance, scheduler waits, and death.
#include "../../core/byte_stream.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static NevaObject* g_handles[16];
static uint32_t g_rights[16];
static int g_allocations;
static int g_fail_alloc = -1;
static int g_fail_handle = -1;
static int g_locked;
static int g_copy_fault;

void* kmalloc(size_t size) {
    if (g_fail_alloc == 0) return NULL;
    if (g_fail_alloc > 0) g_fail_alloc--;
    void* result = calloc(1, size);
    if (result) g_allocations++;
    return result;
}

void kfree(void* pointer) {
    if (pointer) g_allocations--;
    free(pointer);
}

uint64_t spinlock_acquire_irqsave(SpinLock* lock) {
    assert(!lock->lock && !g_locked);
    lock->lock = 1;
    g_locked++;
    return 0;
}

void spinlock_release(SpinLock* lock) {
    assert(lock->lock && g_locked == 1);
    lock->lock = 0;
    g_locked--;
}

void spinlock_irq_restore(uint64_t flags) { (void)flags; }

NevaObject* object_acquire(NevaObject* object) {
    object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    assert(object->ref_count);
    if (--object->ref_count == 0) object->vtable->destroy(object);
}

neva_handle_t process_handle_register(NevaThread* caller, NevaObject* object, uint32_t rights) {
    (void)caller;
    if (g_fail_handle == 0) return 0;
    if (g_fail_handle > 0) g_fail_handle--;
    for (uint32_t i = 1; i < 16; i++) {
        if (g_handles[i]) continue;
        g_handles[i] = object_acquire(object);
        g_rights[i] = rights;
        return i;
    }
    return 0;
}

int process_handle_release(NevaThread* caller, neva_handle_t handle) {
    (void)caller;
    assert(handle < 16 && g_handles[handle]);
    NevaObject* object = g_handles[handle];
    g_handles[handle] = NULL;
    object_release(object);
    return 0;
}

NevaObject* process_handle_acquire(NevaThread* caller, neva_handle_t handle,
                                   uint32_t required_rights,
                                   uint32_t* rights_out) {
    (void)caller;
    if (handle == 0 || handle >= 16 || !g_handles[handle]) return NULL;
    if ((g_rights[handle] & required_rights) != required_rights) return NULL;
    if (rights_out) *rights_out = g_rights[handle];
    return object_acquire(g_handles[handle]);
}

int copy_to_rpc(const NevaMessage* msg, uintptr_t destination,
                const void* source, size_t size) {
    (void)msg;
    if (!destination || g_copy_fault) return -1;
    memcpy((void*)destination, source, size);
    return 0;
}

static void test_event_destroy(NevaObject* object) { kfree(object); }
static const INevaObjectVTable test_event_vtable = { .destroy = test_event_destroy };

NevaEvent* event_create(uint64_t initial, uint64_t maximum) {
    assert(!initial && maximum == 1);
    NevaEvent* event = kmalloc(sizeof(*event));
    if (event) object_init_typed(&event->base, &test_event_vtable, NEVA_OBJECT_EVENT);
    return event;
}

NevaStatus event_complete(NevaEvent* event, NevaStatus status) {
    assert(!g_locked && status == NEVA_STATUS_OK && !event->completed);
    event->completed = 1;
    return NEVA_STATUS_OK;
}

int rpc_range_accessible(const NevaMessage* msg, uintptr_t address, size_t size, int write) {
    (void)msg; (void)size; (void)write;
    assert(!g_locked);
    return address != 0;
}

int copy_from_rpc(const NevaMessage* msg, void* destination, uintptr_t source, size_t size) {
    (void)msg;
    assert(!g_locked);
    if (!source) return -1;
    memcpy(destination, (void*)source, size);
    return 0;
}

int mmu_translate_user(AddressSpace* as, uintptr_t address, int write, uintptr_t* physical) {
    (void)as; (void)write;
    assert(!g_locked);
    *physical = kernel_to_physical((void*)address);
    return 0;
}

int fault_access_store_u8(uint8_t* destination, uint8_t value) {
    assert(g_locked);
    if (g_copy_fault) return -1;
    *destination = value;
    return 0;
}

int fault_access_copy(void* destination, const void* source, size_t size) {
    assert(g_locked);
    if (g_copy_fault) return -1;
    if (size > 0) memcpy(destination, source, size);
    return 0;
}

static int64_t call(uint32_t handle, uint32_t method, void* buffer, uint64_t size) {
    NevaThread caller = { 0 };
    NevaMessage msg = { .method = method, .arg0 = (uintptr_t)buffer, .arg1 = size, .caller = &caller };
    return (int64_t)stream_rpc(g_handles[handle], &msg);
}

static void run_suite(void) {
    uint32_t reader, writer;
    for (int fail = 0; fail < 3; fail++) {
        g_fail_alloc = fail;
        assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_NO_MEMORY);
        assert(!reader && !writer && !g_allocations);
    }
    g_fail_alloc = -1;
    for (int fail = 0; fail < 2; fail++) {
        g_fail_handle = fail;
        assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_NO_MEMORY);
        assert(!reader && !writer && !g_allocations);
    }
    g_fail_handle = -1;
    assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_OK);
    assert(g_rights[reader] == (HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER));
    assert(g_rights[writer] == (HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER));
    uint8_t bytes[NEVA_BYTE_STREAM_IO_MAX];
    memset(bytes, 0x5a, sizeof(bytes));
    assert(call(reader, BYTE_STREAM_RPC_WRITE, bytes, 1) == NEVA_STATUS_NOT_SUPPORTED);
    assert(call(writer, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0) == NEVA_STATUS_NOT_SUPPORTED);
    assert(call(reader, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0) == 0);
    assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, sizeof(bytes) + 1) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(call(reader, BYTE_STREAM_RPC_READ, NULL, 1) == NEVA_STATUS_FAULT);
    assert(call(reader, BYTE_STREAM_RPC_READ, bytes, 1) == NEVA_STATUS_WOULD_BLOCK);
    g_fail_alloc = 0;
    assert(call(reader, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, NULL, 0) == NEVA_STATUS_NO_MEMORY);
    g_fail_alloc = -1;
    uint32_t event1 = (uint32_t)call(reader, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, NULL, 0);
    uint32_t event2 = (uint32_t)call(reader, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, NULL, 0);
    assert(event1 && event2 && g_handles[event1] == g_handles[event2]);
    assert(g_rights[event1] == HANDLE_RIGHT_READ);
    assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, sizeof(bytes)) == sizeof(bytes));
    assert(call(reader, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0) == sizeof(bytes));
    assert(((NevaEvent*)g_handles[event1])->completed);
    process_handle_release(NULL, event1);
    process_handle_release(NULL, event2);
    g_copy_fault = 1;
    assert(call(reader, BYTE_STREAM_RPC_READ, bytes, sizeof(bytes)) == NEVA_STATUS_FAULT);
    g_copy_fault = 0;
    assert(call(reader, BYTE_STREAM_RPC_READ, bytes, sizeof(bytes)) == sizeof(bytes));
    assert(call(reader, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0) == 0);
    for (int i = 0; i < 8; i++) {
        assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, sizeof(bytes)) == sizeof(bytes));
    }
    assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, 1) == NEVA_STATUS_WOULD_BLOCK);
    assert(call(reader, BYTE_STREAM_RPC_READ, bytes, 1) == 1);
    assert(call(reader, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0)
           == (int64_t)(8U * sizeof(bytes) - 1U));
    assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, 2) == NEVA_STATUS_WOULD_BLOCK);
    uint32_t duplicate = process_handle_register(NULL, g_handles[writer], g_rights[writer]);
    process_handle_release(NULL, writer);
    assert(call(writer = duplicate, BYTE_STREAM_RPC_WRITE, bytes, 1) == 1);
    event1 = (uint32_t)call(reader, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, NULL, 0);
    process_handle_release(NULL, writer);
    assert(((NevaEvent*)g_handles[event1])->completed);
    for (int i = 0; i < 8; i++) {
        assert(call(reader, BYTE_STREAM_RPC_READ, bytes, sizeof(bytes)) == sizeof(bytes));
    }
    assert(call(reader, BYTE_STREAM_RPC_READ, bytes, 1) == 0);
    assert(call(reader, BYTE_STREAM_RPC_READABLE_BYTES, NULL, 0) == 0);
    process_handle_release(NULL, reader);
    assert(g_allocations == 1); // Event outlives both endpoints without retaining either.
    process_handle_release(NULL, event1);
    assert(!g_allocations);
    assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_OK);
    event1 = (uint32_t)call(writer, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, NULL, 0);
    process_handle_release(NULL, reader);
    assert(((NevaEvent*)g_handles[event1])->completed);
    assert(call(writer, BYTE_STREAM_RPC_WRITE, bytes, 1) == NEVA_STATUS_PEER_CLOSED);
    process_handle_release(NULL, event1);
    process_handle_release(NULL, writer);
    assert(!g_allocations);
}

int main(void) {
    physical_access_init(0);
    run_suite();
    physical_access_init(0x100000000UL);
    run_suite();

    uint32_t reader, writer;
    assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_OK);
    _Alignas(MMU_PAGE_SIZE) uint8_t pages[2 * MMU_PAGE_SIZE] = { 0 };
    const uint8_t input[32] = "physical addresses are not KVA";
    assert(call(writer, BYTE_STREAM_RPC_WRITE, (void*)input, sizeof(input)) == sizeof(input));
    uint8_t* crossing = pages + MMU_PAGE_SIZE - 16;
    assert(call(reader, BYTE_STREAM_RPC_READ, crossing, sizeof(input)) == sizeof(input));
    assert(memcmp(input, crossing, sizeof(input)) == 0);

    // Kernel RPC callers already supply a KVA; do not apply the RAM offset twice.
    assert(call(writer, BYTE_STREAM_RPC_WRITE, (void*)input, sizeof(input)) == sizeof(input));
    NevaMessage msg = { .method = BYTE_STREAM_RPC_READ,
        .arg0 = (uintptr_t)pages, .arg1 = sizeof(input) };
    assert(stream_rpc(g_handles[reader], &msg) == sizeof(input));
    assert(memcmp(input, pages, sizeof(input)) == 0);

    // Handle transfer (SCM_RIGHTS) and reader-death cleanup.
    uint32_t pass_r, pass_w;
    assert(byte_stream_create(NULL, &pass_r, &pass_w) == NEVA_STATUS_OK);
    NevaThread caller = { 0 };
    NevaMessage send_h = {
        .method = BYTE_STREAM_RPC_SEND_HANDLE,
        .arg0 = pass_r,
        .arg1 = 0x123456789ABCDEF0ULL,
        .caller = &caller,
    };
    assert(stream_rpc(g_handles[writer], &send_h) == NEVA_STATUS_OK);
    assert(call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
           == NEVA_BYTE_STREAM_HANDLE_READY);
    uint64_t recv_tag = 0;
    NevaMessage recv_h = {
        .method = BYTE_STREAM_RPC_RECV_HANDLE,
        .arg0 = (uintptr_t)&recv_tag,
        .caller = &caller,
    };
    uint32_t dup_r = (uint32_t)stream_rpc(g_handles[reader], &recv_h);
    assert(dup_r > 0 && recv_tag == 0x123456789ABCDEF0ULL);
    process_handle_release(NULL, dup_r);
    // Queue another handle and close reader to verify drained release.
    assert(stream_rpc(g_handles[writer], &send_h) == NEVA_STATUS_OK);
    process_handle_release(NULL, reader);
    assert((int64_t)stream_rpc(g_handles[writer], &send_h) == NEVA_STATUS_PEER_CLOSED);
    process_handle_release(NULL, pass_r);
    process_handle_release(NULL, pass_w);
    process_handle_release(NULL, writer);
    // Staged handle commits on write, discards on rollback, and preserves byte boundaries.
    assert(byte_stream_create(NULL, &reader, &writer) == NEVA_STATUS_OK);
    assert(byte_stream_create(NULL, &pass_r, &pass_w) == NEVA_STATUS_OK);
    NevaMessage stage_h2 = {
        .method = BYTE_STREAM_RPC_STAGE_HANDLE,
        .arg0 = pass_r,
        .arg1 = 0x2222ULL,
        .caller = &caller,
    };
    NevaMessage stage_h3 = {
        .method = BYTE_STREAM_RPC_STAGE_HANDLE,
        .arg0 = pass_w,
        .arg1 = 0x3333ULL,
        .caller = &caller,
    };
    assert(stream_rpc(g_handles[writer], &stage_h2) == NEVA_STATUS_OK);
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) == 0);
    assert((int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_WOULD_BLOCK);
    assert((int64_t)stream_rpc(g_handles[writer], &send_h) == NEVA_STATUS_BUSY);
    assert(call(writer, BYTE_STREAM_RPC_DISCARD_STAGED, NULL, 0) == NEVA_STATUS_OK);
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) == 0);

    uint8_t msg1[16], msg2[20], msg3[24], rbuf[NEVA_BYTE_STREAM_IO_MAX];
    memset(msg1, 0x11, sizeof(msg1));
    memset(msg2, 0x22, sizeof(msg2));
    memset(msg3, 0x33, sizeof(msg3));
    assert(call(writer, BYTE_STREAM_RPC_WRITE, msg1, sizeof(msg1))
           == (int64_t)sizeof(msg1));
    assert(stream_rpc(g_handles[writer], &stage_h2) == NEVA_STATUS_OK);
    assert(call(writer, BYTE_STREAM_RPC_WRITE, msg2, sizeof(msg2))
           == (int64_t)sizeof(msg2));
    assert(stream_rpc(g_handles[writer], &stage_h3) == NEVA_STATUS_OK);
    assert(call(writer, BYTE_STREAM_RPC_WRITE, msg3, sizeof(msg3))
           == (int64_t)sizeof(msg3));

    assert(call(reader, BYTE_STREAM_RPC_READ, rbuf, sizeof(rbuf))
           == (int64_t)sizeof(msg1));
    assert(memcmp(rbuf, msg1, sizeof(msg1)) == 0);
    int64_t q1 = call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0);
    assert((q1 & NEVA_BYTE_STREAM_HANDLE_READY) == 0);
    assert((q1 & NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY) != 0);
    assert((int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_WOULD_BLOCK);

    assert(call(reader, BYTE_STREAM_RPC_READ, rbuf, sizeof(rbuf))
           == (int64_t)sizeof(msg2));
    assert(memcmp(rbuf, msg2, sizeof(msg2)) == 0);
    int64_t q2 = call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0);
    assert((q2 & NEVA_BYTE_STREAM_HANDLE_READY) != 0);
    assert((q2 & NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY) == 0);
    recv_tag = 0;
    uint32_t got_h2 = (uint32_t)stream_rpc(g_handles[reader], &recv_h);
    assert(got_h2 > 0 && recv_tag == 0x2222ULL);
    process_handle_release(NULL, got_h2);
    assert((int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_WOULD_BLOCK);

    assert(call(reader, BYTE_STREAM_RPC_READ, rbuf, sizeof(rbuf))
           == (int64_t)sizeof(msg3));
    assert(memcmp(rbuf, msg3, sizeof(msg3)) == 0);
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) != 0);
    recv_tag = 0;
    uint32_t got_h3 = (uint32_t)stream_rpc(g_handles[reader], &recv_h);
    assert(got_h3 > 0 && recv_tag == 0x3333ULL);
    process_handle_release(NULL, got_h3);

    // Verify kernel-recorded peer credentials (BYTE_STREAM_RPC_PEER_CRED).
    NevaThread cred_caller = {
        .id = 77U,
        .tgid = 77U,
        .uid = 1000U,
        .gid = 100U,
        .euid = 1000U,
        .egid = 100U,
    };
    neva_handle_t cred_r = 0, cred_w = 0;
    assert(byte_stream_create(&cred_caller, &cred_r, &cred_w) == NEVA_STATUS_OK);
    NevaByteStreamPeerCredV1 pc_r = { 0 };
    NevaByteStreamPeerCredV1 pc_w = { 0 };
    NevaMessage cred_msg_r = {
        .method = BYTE_STREAM_RPC_PEER_CRED,
        .arg0 = (uint64_t)(uintptr_t)&pc_r,
        .arg1 = sizeof(pc_r),
        .caller = &cred_caller,
    };
    NevaMessage cred_msg_w = {
        .method = BYTE_STREAM_RPC_PEER_CRED,
        .arg0 = (uint64_t)(uintptr_t)&pc_w,
        .arg1 = sizeof(pc_w),
        .caller = &cred_caller,
    };
    assert(stream_rpc(g_handles[cred_r], &cred_msg_r) == NEVA_STATUS_OK);
    assert(stream_rpc(g_handles[cred_w], &cred_msg_w) == NEVA_STATUS_OK);
    assert(pc_r.magic == NEVA_BYTE_STREAM_PEER_CRED_MAGIC
           && pc_r.version == NEVA_BYTE_STREAM_PEER_CRED_VERSION
           && pc_r.size == sizeof(pc_r)
           && pc_r.pid == 77U && pc_r.uid == 1000U && pc_r.gid == 100U
           && pc_r.euid == 1000U && pc_r.egid == 100U);
    assert(pc_w.magic == NEVA_BYTE_STREAM_PEER_CRED_MAGIC
           && pc_w.pid == 77U && pc_w.euid == 1000U && pc_w.egid == 100U);
    // Reject wrong output size or nonzero arg2.
    NevaMessage cred_bad_size = cred_msg_r;
    cred_bad_size.arg1 = sizeof(pc_r) - 1U;
    assert((NevaStatus)(int64_t)stream_rpc(g_handles[cred_r], &cred_bad_size)
           == NEVA_STATUS_INVALID_ARGUMENT);
    NevaMessage cred_bad_arg2 = cred_msg_r;
    cred_bad_arg2.arg2 = 1U;
    assert((NevaStatus)(int64_t)stream_rpc(g_handles[cred_r], &cred_bad_arg2)
           == NEVA_STATUS_INVALID_ARGUMENT);
    process_handle_release(NULL, cred_r);
    process_handle_release(NULL, cred_w);

    // Verify RECV_HANDLE preserves queued handle on FAULT and NO_MEMORY.
    NevaMessage stage_fault_h = {
        .method = BYTE_STREAM_RPC_STAGE_HANDLE,
        .arg0 = pass_r,
        .arg1 = 0xCAFEBABEULL,
        .caller = &caller,
    };
    assert(stream_rpc(g_handles[writer], &stage_fault_h) == NEVA_STATUS_OK);
    const char keep_msg[] = "keep";
    assert(call(writer, BYTE_STREAM_RPC_WRITE, (void*)keep_msg, sizeof(keep_msg))
           == (int64_t)sizeof(keep_msg));
    assert(call(reader, BYTE_STREAM_RPC_READ, rbuf, sizeof(rbuf))
           == (int64_t)sizeof(keep_msg));
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) != 0);

    // 1) Tag copy fault must NOT pop or destroy the queued handle.
    uint32_t refs_before = g_handles[pass_r]->ref_count;
    g_copy_fault = 1;
    recv_tag = 0;
    assert((NevaStatus)(int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_FAULT);
    g_copy_fault = 0;
    assert(g_handles[pass_r]->ref_count == refs_before);
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) != 0);

    // 2) Handle table full (NO_MEMORY) must NOT pop or destroy the queued handle.
    g_fail_handle = 0;
    assert((NevaStatus)(int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_NO_MEMORY);
    g_fail_handle = -1;
    assert(g_handles[pass_r]->ref_count == refs_before);
    assert((call(reader, BYTE_STREAM_RPC_QUERY, NULL, 0)
            & NEVA_BYTE_STREAM_HANDLE_READY) != 0);

    // 3) Retry succeeds with exact handle and tag intact!
    recv_tag = 0;
    uint32_t got_kept = (uint32_t)stream_rpc(g_handles[reader], &recv_h);
    assert(got_kept > 0 && recv_tag == 0xCAFEBABEULL);
    assert(g_handles[got_kept] == g_handles[pass_r]);
    process_handle_release(NULL, got_kept);
    assert((int64_t)stream_rpc(g_handles[reader], &recv_h)
           == NEVA_STATUS_WOULD_BLOCK);

    // Writer death with uncommitted staged handles drains cleanly.
    assert(stream_rpc(g_handles[writer], &stage_h2) == NEVA_STATUS_OK);
    process_handle_release(NULL, pass_r);
    process_handle_release(NULL, pass_w);
    process_handle_release(NULL, writer);
    process_handle_release(NULL, reader);
    assert(!g_allocations);
    puts("Byte stream lifetime, readiness, atomic I/O, handle transfer, non-identity/cross-page reads: PASS");
    return 0;
}
