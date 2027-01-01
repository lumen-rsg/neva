// Host unit test covering Wave 1/2 trust-boundary ABIs:
//   - SHM_RPC_QUERY (core/shm.c) fail-closed rights & zeroed page allocation
//   - SERVICE_PORT_RPC_VERIFY_REMOTE & MINT_REMOTE_V2 interface match (core/service/port.c)
//   - cap_rpc_method_rights() enforcement for all new Wave 1/2 RPCs
#define _GNU_SOURCE
#include "shm.h"
#include "service.h"
#include "pager.h"
#include "byte_stream.h"
#include "handle.h"
#include "cap/cap_internal.h"
#include "service/service_internal.h"
#include "physical_access.h"
#include "../../apps/libneva/startup.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// Minimal host stubs for core/shm.c + core/service/port.c + core/cap/rights.c.
static uint8_t g_fake_ram[16][PAGE_SIZE];
static uint8_t g_fake_ram_used[16];
static NevaObject* g_handles[32];
static uint32_t g_handle_rights[32];

NevaServicePort* g_ports[64];
SpinLock g_port_registry_lock;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* ptr) { free(ptr); }

uintptr_t pmm_alloc_user_page(void) {
    for (size_t i = 0; i < 16; i++) {
        if (!g_fake_ram_used[i]) {
            g_fake_ram_used[i] = 1;
            // Poison with non-zero bytes to prove shm_create() zeroes RAM!
            memset(g_fake_ram[i], 0xA5, PAGE_SIZE);
            return (uintptr_t)g_fake_ram[i];
        }
    }
    return 0;
}

int pmm_frame_release(uintptr_t paddr) {
    for (size_t i = 0; i < 16; i++) {
        if ((uintptr_t)g_fake_ram[i] == paddr) {
            g_fake_ram_used[i] = 0;
            return 0;
        }
    }
    return -1;
}

int pmm_frame_acquire(uintptr_t paddr) { (void)paddr; return 0; }
int pmm_frame_pin(uintptr_t paddr) { (void)paddr; return 0; }
int pmm_frame_unpin(uintptr_t paddr) { (void)paddr; return 0; }
int pmm_frame_set_kind(uintptr_t paddr, PmmFrameKind kind) { (void)paddr; (void)kind; return 0; }
NevaStatus vm_address_pin(VmAddressState* s) { (void)s; return NEVA_STATUS_OK; }
void vm_address_unpin(VmAddressState* s) { (void)s; }
uint64_t vm_address_lock(VmAddressState* s) { (void)s; return 0; }
void vm_address_unlock(VmAddressState* s, uint64_t f) { (void)s; (void)f; }
NevaStatus vm_area_select_free_range(const VmAreaMap* m, uintptr_t a, uintptr_t b,
                                     uintptr_t l, VmSearchDirection d, uintptr_t* o) {
    (void)m; (void)a; (void)b; (void)l; (void)d; (void)o; return NEVA_STATUS_NOT_SUPPORTED;
}
NevaStatus vm_area_insert(VmAreaMap* m, const VmAreaSpec* s) {
    (void)m; (void)s; return NEVA_STATUS_NOT_SUPPORTED;
}
NevaStatus vm_area_remove_owned_prepare(VmAreaMap* m, uintptr_t a, uintptr_t b,
                                        VmAreaKind k, uint64_t id, VmAreaRemoval* r) {
    (void)m; (void)a; (void)b; (void)k; (void)id; (void)r; return NEVA_STATUS_NOT_SUPPORTED;
}
void vm_area_remove_commit(VmAreaRemoval* r) { (void)r; }
void vm_area_remove_cancel(VmAreaRemoval* r) { (void)r; }
NevaStatus vm_area_remove_owned(VmAreaMap* m, uintptr_t a, uintptr_t b,
                                VmAreaKind k, uint64_t id) {
    (void)m; (void)a; (void)b; (void)k; (void)id; return NEVA_STATUS_NOT_SUPPORTED;
}
const VmArea* vm_area_find(const VmAreaMap* m, uintptr_t a) {
    (void)m; (void)a; return NULL;
}
int mmu_map_page(AddressSpace* as, uintptr_t va, uintptr_t pa, uint64_t f) {
    (void)as; (void)va; (void)pa; (void)f; return -1;
}
uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t va) { (void)as; (void)va; return 0; }
void mmu_unmap_range(AddressSpace* as, uintptr_t s, uintptr_t e) {
    (void)as; (void)s; (void)e;
}
void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t s, uintptr_t e) {
    (void)as; (void)s; (void)e;
}

NevaObject* object_acquire(NevaObject* obj) {
    if (obj) obj->ref_count++;
    return obj;
}

void object_release(NevaObject* obj) {
    if (!obj) return;
    assert(obj->ref_count > 0);
    if (--obj->ref_count == 0 && obj->vtable && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }
}

neva_handle_t process_handle_register(NevaThread* caller, NevaObject* obj,
                                      uint32_t rights) {
    (void)caller;
    for (uint32_t i = 1; i < 32; i++) {
        if (!g_handles[i]) {
            g_handles[i] = object_acquire(obj);
            g_handle_rights[i] = rights;
            return i;
        }
    }
    return NEVA_INVALID_HANDLE;
}

int process_handle_release(NevaThread* caller, neva_handle_t handle) {
    (void)caller;
    if (handle == 0 || handle >= 32 || !g_handles[handle]) return -1;
    NevaObject* obj = g_handles[handle];
    g_handles[handle] = NULL;
    g_handle_rights[handle] = 0;
    object_release(obj);
    return 0;
}

NevaObject* process_handle_acquire(NevaThread* caller, neva_handle_t handle,
                                   uint32_t required_rights,
                                   uint32_t* rights_out) {
    (void)caller;
    if (handle == 0 || handle >= 32 || !g_handles[handle]) return NULL;
    if ((g_handle_rights[handle] & required_rights) != required_rights) return NULL;
    if (rights_out) *rights_out = g_handle_rights[handle];
    return object_acquire(g_handles[handle]);
}

NevaObject* process_handle_acquire_typed(NevaThread* caller,
                                         neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    NevaObject* obj = process_handle_acquire(caller, handle, required_rights,
                                             rights_out);
    if (!obj) return NULL;
    if (obj->type != expected_type) {
        object_release(obj);
        return NULL;
    }
    return obj;
}

int copy_from_rpc(const NevaMessage* msg, void* dst, uintptr_t src, size_t len) {
    (void)msg;
    if (!src) return -1;
    memcpy(dst, (const void*)src, len);
    return 0;
}

int copy_to_rpc(const NevaMessage* msg, uintptr_t dst, const void* src, size_t len) {
    (void)msg;
    if (!dst) return -1;
    memcpy((void*)dst, src, len);
    return 0;
}

// ServicePort dependency stubs (for testing port.c RPCs directly).
static void dummy_remote_destroy(NevaObject* obj) {
    NevaRemoteObject* r = (NevaRemoteObject*)obj;
    if (r->port) {
        if (r->prev) r->prev->next = r->next;
        else if (r->port->remotes == r) r->port->remotes = r->next;
        if (r->next) r->next->prev = r->prev;
        object_release(&r->port->base);
    }
    kfree(r);
}
const INevaObjectVTable g_remote_vtable = { .destroy = dummy_remote_destroy };
const INevaObjectVTable g_binding_vtable = { .destroy = NULL };
NevaEvent* event_create(uint64_t i, uint64_t m) { (void)i; (void)m; return NULL; }
NevaStatus event_complete(NevaEvent* e, NevaStatus s) { (void)e; (void)s; return NEVA_STATUS_OK; }
void service_retire_binding(NevaServiceBinding* b) { (void)b; }
void service_release_call_resources(NevaServicePort* p, const ServiceCall* c) { (void)p; (void)c; }
void service_notify_kernel_completion(const ServiceCall* c, NevaStatus s, NevaThread* t) {
    (void)c; (void)s; (void)t;
}
void service_wake_sync_caller(uint32_t pid, NevaStatus s, neva_handle_t h) {
    (void)pid; (void)s; (void)h;
}
NevaThread* scheduler_find_by_pid(uint32_t pid) { (void)pid; return NULL; }
void scheduler_thread_release(NevaThread* t) { (void)t; }
void service_try_wake_async_waiter(NevaServicePort* p, NevaThread* t, uint64_t inv, uint8_t slot) {
    (void)p; (void)t; (void)inv; (void)slot;
}

int service_remote_type_valid(uint32_t type) {
    return type == NEVA_OBJECT_REMOTE_OBJECT || type == NEVA_OBJECT_DIRECTORY
        || type == NEVA_OBJECT_REMOTE_FILE;
}

int service_remote_type_matches_interface(uint32_t type, uint64_t interface_id) {
    if (type == NEVA_OBJECT_REMOTE_OBJECT) return interface_id != 0;
    if (type == NEVA_OBJECT_DIRECTORY) {
        return interface_id == NEVA_DIRECTORY_INTERFACE_ID;
    }
    return 0;
}

static void test_shm_rpc_query(void) {
    NevaThread caller = { .id = 11U, .tgid = 11U };
    ShmRegion* shm = shm_create(2U * PAGE_SIZE);
    assert(shm != NULL && shm->page_count == 2U);

    // NV-SEC-04: verify shm_create zeroed the poisoned pages completely.
    for (uint32_t p = 0; p < shm->page_count; p++) {
        const uint8_t* ptr = (const uint8_t*)physical_to_kernel(shm->pages[p]);
        for (size_t b = 0; b < PAGE_SIZE; b++) {
            assert(ptr[b] == 0U);
        }
    }

    neva_handle_t rw_h = process_handle_register(
        &caller, &shm->base, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
    neva_handle_t ro_h = process_handle_register(
        &caller, &shm->base, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
    ShmRegion* other = shm_create(PAGE_SIZE);
    neva_handle_t other_h = process_handle_register(
        &caller, &other->base, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);

    // 1. arg2 == 0 fails closed to HANDLE_RIGHT_READ.
    NevaShmInfoV1 info = { 0 };
    NevaMessage msg = {
        .method = SHM_RPC_QUERY,
        .arg0 = (uint64_t)(uintptr_t)&info,
        .arg1 = sizeof(info),
        .arg2 = 0,
        .caller = &caller,
    };
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg) == NEVA_STATUS_OK);
    assert(info.magic == NEVA_SHM_INFO_MAGIC && info.version == NEVA_SHM_ABI_VERSION);
    assert(info.size == sizeof(info) && info.page_count == 2U
           && info.byte_size == 2U * PAGE_SIZE);
    assert(info.rights == HANDLE_RIGHT_READ);

    // 2. arg2 == rw_h reports full READ|WRITE rights.
    msg.arg2 = rw_h;
    memset(&info, 0, sizeof(info));
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg) == NEVA_STATUS_OK);
    assert((info.rights & (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE))
           == (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE));

    // 3. arg2 == ro_h reports READ without WRITE.
    msg.arg2 = ro_h;
    memset(&info, 0, sizeof(info));
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg) == NEVA_STATUS_OK);
    assert((info.rights & HANDLE_RIGHT_READ) != 0
           && (info.rights & HANDLE_RIGHT_WRITE) == 0);

    // 4. arg2 == mismatched SHM handle rejected with BAD_HANDLE.
    msg.arg2 = other_h;
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg)
           == NEVA_STATUS_BAD_HANDLE);

    // 5. Wrong buffer size & unsupported method rejected.
    msg.arg2 = rw_h;
    msg.arg1 = sizeof(info) - 1U;
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg)
           == NEVA_STATUS_INVALID_ARGUMENT);
    msg.method = 99U;
    msg.arg1 = sizeof(info);
    assert((NevaStatus)(int64_t)shm->base.vtable->rpc(&shm->base, &msg)
           == NEVA_STATUS_NOT_SUPPORTED);

    process_handle_release(&caller, rw_h);
    process_handle_release(&caller, ro_h);
    process_handle_release(&caller, other_h);
}

static void test_service_port_verify_and_mint_v2(void) {
    NevaThread caller = { .id = 22U, .tgid = 22U };
    NevaServicePort* port_a = (NevaServicePort*)kmalloc(sizeof(*port_a));
    NevaServicePort* port_b = (NevaServicePort*)kmalloc(sizeof(*port_b));
    assert(port_a && port_b);
    object_init_typed(&port_a->base, &g_port_vtable, NEVA_OBJECT_SERVICE_PORT);
    object_init_typed(&port_b->base, &g_port_vtable, NEVA_OBJECT_SERVICE_PORT);
    object_acquire(&port_a->base);
    object_acquire(&port_b->base);
    port_a->port_id = 101ULL;
    port_a->interface_id = NEVA_AUTH_INTERFACE_ID;
    port_a->generation = 3U;
    port_b->port_id = 202ULL;
    port_b->interface_id = NEVA_DIRECTORY_INTERFACE_ID;
    port_b->generation = 5U;

    // 1. MINT_REMOTE_V2 rejects mismatched interface_id (SYS-01).
    NevaRemoteMintV2 bad_mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bad_mint),
        .rights = 1U,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = NEVA_DIRECTORY_INTERFACE_ID, // mismatch vs port_a!
        .object_id = 42ULL,
    };
    NevaMessage mint_msg = {
        .method = SERVICE_PORT_RPC_MINT_REMOTE_V2,
        .arg0 = (uint64_t)(uintptr_t)&bad_mint,
        .arg1 = sizeof(bad_mint),
        .caller = &caller,
    };
    assert((NevaStatus)(int64_t)g_port_vtable.rpc(&port_a->base, &mint_msg)
           == NEVA_STATUS_INVALID_ARGUMENT);

    // 2. MINT_REMOTE_V2 succeeds for matching interface_id.
    NevaRemoteMintV2 good_mint = bad_mint;
    good_mint.interface_id = NEVA_AUTH_INTERFACE_ID;
    mint_msg.arg0 = (uint64_t)(uintptr_t)&good_mint;
    int64_t remote_a = (int64_t)g_port_vtable.rpc(&port_a->base, &mint_msg);
    assert(remote_a > 0 && remote_a < 32);

    // 3. SERVICE_PORT_RPC_VERIFY_REMOTE succeeds on owning port_a and returns port_id.
    NevaRemoteObjectInfoV2 vinfo = { 0 };
    NevaMessage verify_msg = {
        .method = SERVICE_PORT_RPC_VERIFY_REMOTE,
        .arg0 = (uint64_t)remote_a,
        .arg1 = (uint64_t)(uintptr_t)&vinfo,
        .arg2 = sizeof(vinfo),
        .caller = &caller,
    };
    assert((NevaStatus)(int64_t)g_port_vtable.rpc(&port_a->base, &verify_msg)
           == NEVA_STATUS_OK);
    assert(vinfo.magic == NEVA_REMOTE_INFO_MAGIC
           && vinfo.port_id == 101ULL
           && vinfo.interface_id == NEVA_AUTH_INTERFACE_ID
           && vinfo.object_id == 42ULL
           && vinfo.generation == 3U
           && vinfo.rights == 1U);

    // 4. Forged cross-port remote fails closed with ACCESS_DENIED on port_b!
    assert((NevaStatus)(int64_t)g_port_vtable.rpc(&port_b->base, &verify_msg)
           == NEVA_STATUS_ACCESS_DENIED);

    // 5. Non-remote handle fails with BAD_HANDLE.
    neva_handle_t port_handle = process_handle_register(
        &caller, &port_a->base, HANDLE_RIGHT_ALL);
    verify_msg.arg0 = port_handle;
    assert((NevaStatus)(int64_t)g_port_vtable.rpc(&port_a->base, &verify_msg)
           == NEVA_STATUS_BAD_HANDLE);

    process_handle_release(&caller, (neva_handle_t)remote_a);
    process_handle_release(&caller, port_handle);
    object_release(&port_a->base);
    object_release(&port_b->base);
}

static void test_cap_method_rights(void) {
    assert(cap_rpc_method_rights(NEVA_OBJECT_SHM, SHM_RPC_QUERY)
           == HANDLE_RIGHT_READ);
    assert(cap_rpc_method_rights(NEVA_OBJECT_VM_OBJECT, VM_OBJECT_RPC_SEAL)
           == HANDLE_RIGHT_WRITE);
    assert(cap_rpc_method_rights(NEVA_OBJECT_VM_OBJECT, VM_OBJECT_RPC_REVOKE)
           == HANDLE_RIGHT_WRITE);
    assert(cap_rpc_method_rights(NEVA_OBJECT_SERVICE_PORT,
                                 SERVICE_PORT_RPC_VERIFY_REMOTE)
           == HANDLE_RIGHT_ADMIN);
    assert(cap_rpc_method_rights(NEVA_OBJECT_BYTE_STREAM_READER,
                                 BYTE_STREAM_RPC_PEER_CRED)
           == HANDLE_RIGHT_READ);
    assert(cap_rpc_method_rights(NEVA_OBJECT_BYTE_STREAM_WRITER,
                                 BYTE_STREAM_RPC_PEER_CRED)
           == HANDLE_RIGHT_WRITE);
}

static void test_startup_extended_types_and_tgid_meta(void) {
    // Verify caller_tgid unpacking & legacy fallback in ports/service.h.
    uint64_t meta_with_tgid = ((uint64_t)77U << NEVA_SERVICE_META_TGID_SHIFT)
        | ((uint64_t)1000U << NEVA_SERVICE_META_EUID_SHIFT) | 1000ULL;
    assert(neva_service_meta_caller_tgid(meta_with_tgid, 88U) == 77U);
    uint64_t meta_legacy = ((uint64_t)1000U << NEVA_SERVICE_META_EUID_SHIFT)
        | 1000ULL;
    assert(neva_service_meta_caller_tgid(meta_legacy, 88U) == 88U);

    // Map a host page at USER_STARTUP_INFO_BASE and test neva_startup_find()
    // for object types 43..46 (BYTE_STREAM_READER/WRITER, USB_HOST, WAITSET).
    void* page = mmap((void*)(uintptr_t)USER_STARTUP_INFO_BASE, USER_PAGE_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(page == (void*)(uintptr_t)USER_STARTUP_INFO_BASE);

    const char* names[4] = { "bs.rd", "bs.wr", "usb.host", "waitset" };
    const uint32_t types[4] = {
        NEVA_OBJECT_TYPE_BYTE_STREAM_READER,
        NEVA_OBJECT_TYPE_BYTE_STREAM_WRITER,
        NEVA_OBJECT_TYPE_USB_HOST,
        NEVA_OBJECT_TYPE_WAITSET,
    };
    memset(page, 0, USER_PAGE_SIZE);
    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    info->magic = NEVA_STARTUP_INFO_MAGIC;
    info->version = NEVA_SERVICE_ABI_VERSION;
    info->header_size = sizeof(*info);
    info->process_id = 42U;
    info->domain_id = 1U;
    info->handles_offset = sizeof(*info);
    info->handle_count = 4U;
    info->strings_offset = info->handles_offset
        + (uint32_t)(4U * sizeof(NevaStartupHandleV1));

    NevaStartupHandleV1* recs = (NevaStartupHandleV1*)(
        (uint8_t*)page + info->handles_offset);
    uint8_t* str_buf = (uint8_t*)page + info->strings_offset;
    uint16_t str_pos = 0U;
    for (uint16_t i = 0; i < 4U; i++) {
        uint16_t len = (uint16_t)strlen(names[i]);
        memcpy(str_buf + str_pos, names[i], len);
        recs[i] = (NevaStartupHandleV1){
            .handle = 10U + i,
            .rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
            .name_offset = str_pos,
            .name_length = len,
            .object_type = types[i],
        };
        str_pos = (uint16_t)(str_pos + len);
    }
    info->string_bytes = str_pos;
    info->total_size = info->strings_offset + info->string_bytes;

    for (uint16_t i = 0; i < 4U; i++) {
        NevaStartupHandleV1 found = { 0 };
        assert(neva_startup_find(names[i], &found) == NEVA_STATUS_OK);
        assert(found.handle == 10U + i && found.object_type == types[i]);
    }

    // Type above NEVA_OBJECT_TYPE_WAITSET (46) must still fail closed.
    recs[3].object_type = NEVA_OBJECT_TYPE_WAITSET + 1U;
    NevaStartupHandleV1 bad = { 0 };
    assert(neva_startup_find("waitset", &bad) == NEVA_STATUS_BAD_STATE);

    assert(munmap(page, USER_PAGE_SIZE) == 0);
}

int main(void) {
    physical_access_init(0);
    test_shm_rpc_query();
    test_service_port_verify_and_mint_v2();
    test_cap_method_rights();
    test_startup_extended_types_and_tgid_meta();
    puts("wave2_abi_test: PASS");
    return 0;
}
