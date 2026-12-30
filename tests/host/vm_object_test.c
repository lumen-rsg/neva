#include "vm_object.h"
#include "thread.h"

int pmm_frame_acquire(uintptr_t physical_address) {
    return physical_address != 0 ? 0 : -1;
}

int pmm_frame_release(uintptr_t physical_address) {
    return physical_address != 0 ? 0 : -1;
}

uint32_t pmm_frame_refcount(uintptr_t physical_address) {
    return physical_address != 0 ? 1U : 0U;
}

uint32_t pmm_frame_pincount(uintptr_t physical_address) {
    (void)physical_address;
    return 0;
}

#include <stdio.h>
#include <stdlib.h>

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* pointer) {
    free(pointer);
}

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    if (!object || object->ref_count == 0) return;
    object->ref_count--;
}

int copy_to_rpc(const NevaMessage* message, uintptr_t destination,
                const void* source, size_t size) {
    (void)message;
    (void)destination;
    (void)source;
    (void)size;
    return -1;
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static int test_resident_scaling(void) {
    int failed = 0;
    const uint64_t pages = 512;
    VmObject* obj = vm_object_create_anonymous(
        pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    failed += expect(obj != NULL, "scaling object created");
    if (!obj) return failed;

    for (uint64_t i = 0; i < pages; i++) {
        VmObjectResidentPage* node = (VmObjectResidentPage*)kmalloc(
            sizeof(VmObjectResidentPage));
        failed += expect(node != NULL, "scaling node alloc");
        if (!node) break;
        node->physical_address = (uintptr_t)((0x10000ULL + i) * USER_PAGE_SIZE);
        node->object_generation = obj->generation;
        node->page_index = i;
        vm_object_resident_insert_locked(obj, node);
        obj->resident_pages++;
    }
    for (uint64_t i = 0; i < pages; i++) {
        VmObjectResidentPage* found = vm_object_resident_find_locked(
            obj, obj->generation, i);
        failed += expect(
            found != NULL
                && found->physical_address
                       == (uintptr_t)((0x10000ULL + i) * USER_PAGE_SIZE),
            "scaling resident lookup");
    }
    failed += expect(
        vm_object_resident_find_locked(obj, obj->generation, pages) == NULL,
        "scaling resident miss");
    failed += expect(vm_object_resize_anonymous(obj, (pages / 2) * USER_PAGE_SIZE)
                         == NEVA_STATUS_OK,
                     "scaling shrink unlinks upper half");
    failed += expect(obj->resident_pages == pages / 2,
                     "scaling resident count after shrink");
    for (uint64_t i = 0; i < pages / 2; i++) {
        failed += expect(
            vm_object_resident_find_locked(obj, obj->generation, i) != NULL,
            "scaling lower half retained");
    }
    for (uint64_t i = pages / 2; i < pages; i++) {
        failed += expect(
            vm_object_resident_find_locked(obj, obj->generation, i) == NULL,
            "scaling upper half removed");
    }
    obj->base.vtable->destroy(&obj->base);
    return failed;
}

static int test_prefill_validation(void) {
    int failed = 0;
    NevaVmObjectPrefillV1 valid_one = {
        .magic = NEVA_VM_OBJECT_PREFILL_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(valid_one),
        .pager_handle = 3U,
        .flags = 0U,
        .expected_generation = 1ULL,
        .start_page_index = 0ULL,
        .user_buffer = 0x100000ULL,
        .byte_length = USER_PAGE_SIZE,
    };
    failed += expect(vm_object_validate_prefill(&valid_one) == NEVA_STATUS_OK,
                     "prefill accepts 1 page");

    NevaVmObjectPrefillV1 valid_max = valid_one;
    valid_max.byte_length = (uint64_t)NEVA_VM_OBJECT_PREFILL_MAX_PAGES
        * USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&valid_max) == NEVA_STATUS_OK,
                     "prefill accepts max pages");

    NevaVmObjectPrefillV1 bad_magic = valid_one;
    bad_magic.magic = 0U;
    failed += expect(vm_object_validate_prefill(&bad_magic)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects invalid magic");

    NevaVmObjectPrefillV1 zero_len = valid_one;
    zero_len.byte_length = 0U;
    failed += expect(vm_object_validate_prefill(&zero_len)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects zero length");

    NevaVmObjectPrefillV1 too_long = valid_one;
    too_long.byte_length = ((uint64_t)NEVA_VM_OBJECT_PREFILL_MAX_PAGES + 1ULL)
        * USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&too_long)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects >max pages");

    NevaVmObjectPrefillV1 bad_handle = valid_one;
    bad_handle.pager_handle = NEVA_INVALID_HANDLE;
    failed += expect(vm_object_validate_prefill(&bad_handle)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects invalid pager handle");

    NevaVmObjectPrefillV1 overflow_buf = valid_one;
    overflow_buf.user_buffer = UINT64_MAX - 1024ULL;
    overflow_buf.byte_length = USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&overflow_buf)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects overflowing user buffer");
    return failed;
}

static int test_seal_and_revoke(void) {
    int failed = 0;
    VmObject* obj = vm_object_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    failed += expect(obj != NULL, "seal/revoke object created");
    if (!obj) return failed;

    NevaThread fake_caller = { 0 };
    NevaMessage seal_query = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = 0,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &seal_query) == 0ULL,
                     "initial seals are zero");

    // Reject unknown seal bit.
    NevaMessage bad_seal = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = 1U << 16,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &bad_seal)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "unknown seal bit rejected");

    // Seal shrink: shrink denied, grow still allowed.
    NevaMessage add_shrink = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_SHRINK,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &add_shrink)
                         == VM_OBJECT_SEAL_SHRINK,
                     "VM_OBJECT_SEAL_SHRINK applied");
    failed += expect(vm_object_resize_anonymous(obj, USER_PAGE_SIZE)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "shrink blocked by VM_OBJECT_SEAL_SHRINK");
    failed += expect(vm_object_resize_anonymous(obj, 3 * USER_PAGE_SIZE)
                         == NEVA_STATUS_OK,
                     "grow permitted with only shrink seal");

    // Seal grow + write + seal: further seals and resizes denied.
    NevaMessage add_rest = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_GROW | VM_OBJECT_SEAL_WRITE
                | VM_OBJECT_SEAL_SEAL,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &add_rest)
                         == VM_OBJECT_SEAL_MASK,
                     "remaining seals applied via RPC");
    failed += expect(vm_object_resize_anonymous(obj, 4 * USER_PAGE_SIZE)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "grow blocked by VM_OBJECT_SEAL_GROW");
    NevaMessage add_after_seal = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_WRITE,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &add_after_seal)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "VM_OBJECT_SEAL_SEAL blocks further seal mutations");

    NevaVmObjectInfoV1 info = { 0 };
    vm_object_get_info(obj, &info);
    failed += expect((info.flags & (VM_OBJECT_FLAG_SEAL_SEAL
                                    | VM_OBJECT_FLAG_SEAL_SHRINK
                                    | VM_OBJECT_FLAG_SEAL_GROW
                                    | VM_OBJECT_FLAG_SEAL_WRITE))
                         == (VM_OBJECT_FLAG_SEAL_SEAL
                             | VM_OBJECT_FLAG_SEAL_SHRINK
                             | VM_OBJECT_FLAG_SEAL_GROW
                             | VM_OBJECT_FLAG_SEAL_WRITE),
                     "query reports all seal status flags");
    failed += expect((info.flags & VM_OBJECT_FLAG_REVOKED) == 0,
                     "not revoked prior to VM_OBJECT_RPC_REVOKE");

    // Revoke VMO via RPC: marks revoked, increments generation, rejects resize/seal.
    uint64_t prev_gen = info.generation;
    NevaMessage revoke_bad = {
        .method = VM_OBJECT_RPC_REVOKE,
        .arg0 = 1,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &revoke_bad)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "revoke rejects nonzero arguments");
    NevaMessage revoke_msg = {
        .method = VM_OBJECT_RPC_REVOKE,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &revoke_msg)
                         == NEVA_STATUS_OK,
                     "VM_OBJECT_RPC_REVOKE succeeds");
    vm_object_get_info(obj, &info);
    failed += expect((info.flags & VM_OBJECT_FLAG_REVOKED) != 0
                         && info.generation == prev_gen + 1U,
                     "revoke sets VM_OBJECT_FLAG_REVOKED and bumps generation");
    failed += expect(vm_object_resize_anonymous(obj, 2 * USER_PAGE_SIZE)
                         == NEVA_STATUS_STALE,
                     "revoked VMO rejects resize with STALE");
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &add_after_seal)
                         == NEVA_STATUS_STALE,
                     "revoked VMO rejects seal with STALE");

    obj->base.vtable->destroy(&obj->base);
    return failed;
}

int main(void) {
    int failed = 0;
    failed += expect(vm_object_validate_anonymous(
        0, VM_PROT_READ, 0) == NEVA_STATUS_INVALID_ARGUMENT,
        "zero size rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE - 1, VM_PROT_READ, 0)
        == NEVA_STATUS_INVALID_ARGUMENT, "unaligned size rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC, 0)
        == NEVA_STATUS_ACCESS_DENIED, "anonymous execute rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_WRITE, 0)
        == NEVA_STATUS_INVALID_ARGUMENT, "write without read rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ, VM_OBJECT_FLAG_PAGER_BACKED)
        == NEVA_STATUS_INVALID_ARGUMENT, "pager flag rejected");

    VmObject* first = vm_object_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    VmObject* second = vm_object_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ, 0);
    failed += expect(first != NULL && second != NULL, "objects created");
    if (first && second) {
        NevaVmObjectInfoV1 info = { 0 };
        vm_object_get_info(first, &info);
        failed += expect(first->base.type == NEVA_OBJECT_VM_OBJECT,
                         "typed object");
        failed += expect(info.magic == NEVA_VM_OBJECT_INFO_MAGIC
                         && info.version == NEVA_PAGER_ABI_VERSION
                         && info.size == sizeof(info), "query header");
        failed += expect(info.flags
                         == (VM_OBJECT_FLAG_ANONYMOUS
                             | VM_OBJECT_FLAG_RESIZABLE), "query flags");
        failed += expect(info.max_prot == (VM_PROT_READ | VM_PROT_WRITE)
                         && info.size_bytes == 2 * USER_PAGE_SIZE,
                         "query bounds");
        failed += expect(info.object_id != 0
                         && second->object_id == info.object_id + 1,
                         "stable unique identity");
        failed += expect(info.generation == 1 && info.resident_pages == 0
                         && info.pager_id == 0, "initial state");
        failed += expect(vm_object_resize_anonymous(first, 3 * USER_PAGE_SIZE)
                             == NEVA_STATUS_OK, "anonymous grow");
        vm_object_get_info(first, &info);
        failed += expect(info.size_bytes == 3 * USER_PAGE_SIZE, "grown size");
        failed += expect(vm_object_resize_anonymous(second, 2 * USER_PAGE_SIZE)
                             == NEVA_STATUS_INVALID_ARGUMENT,
                         "non-resizable rejected");
    }
    if (first) first->base.vtable->destroy(&first->base);
    if (second) second->base.vtable->destroy(&second->base);
    failed += test_resident_scaling();
    failed += test_prefill_validation();
    failed += test_seal_and_revoke();

    if (failed != 0) return 1;
    puts("vm_object_test: PASS");
    return 0;
}
