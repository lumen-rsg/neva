// Run the actual COW resolver and copyout boundary with a contended frame claim.
// MMU/PMM stubs model the peer's unchanged page; section GC drops pager IPC.
#include "../../core/vm_fault.c"
#include "user_access.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static _Alignas(USER_PAGE_SIZE) uint8_t g_source[USER_PAGE_SIZE], g_private[USER_PAGE_SIZE];
static uintptr_t g_mapping;
static int g_writable, g_busy, g_fail_allocation, g_claims;
static uint32_t g_refs;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* ptr) { free(ptr); }
void object_release(NevaObject* object) { (void)object; }
int fault_access_load_u8(const uint8_t* source, uint8_t* value) { *value = *source; return 0; }
int fault_access_store_u8(uint8_t* destination, uint8_t value) { *destination = value; return 0; }
int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    if (!destination || !source) return -1;
    memcpy(destination, source, size);
    return 0;
}
uint32_t pmm_frame_refcount(uintptr_t page) { assert(page == (uintptr_t)g_source); return g_refs; }
int pmm_cow_claim(uintptr_t page) {
    assert(page == (uintptr_t)g_source);
    g_claims++;
    if (g_busy) { g_busy--; return 1; }
    return 0;
}
void pmm_cow_claim_abort(uintptr_t page) { assert(page == (uintptr_t)g_source); }
void pmm_cow_claim_commit(uintptr_t page) { assert(page == (uintptr_t)g_source); g_refs--; }
uintptr_t pmm_alloc_committed_page(void) { return g_fail_allocation ? 0 : (uintptr_t)g_private; }
void pmm_free_page(uintptr_t page) { (void)page; }
int mmu_translate_user(AddressSpace* as, uintptr_t address, int write, uintptr_t* out) {
    (void)as;
    if (page_floor(address) != USER_MMAP_BASE || (write && !g_writable)) return -1;
    *out = g_mapping + address - USER_MMAP_BASE;
    return 0;
}
int mmu_user_executable(AddressSpace* as, uintptr_t address) {
    (void)as; (void)address; return 0;
}
int mmu_get_cow_page(AddressSpace* as, uintptr_t address, uintptr_t* source) {
    (void)as;
    if (address != USER_MMAP_BASE || g_writable) return -1;
    *source = g_mapping; return 0;
}
int mmu_resolve_cow_page(AddressSpace* as, uintptr_t address, uintptr_t source, uintptr_t replacement) {
    (void)as;
    assert(address == USER_MMAP_BASE && source == g_mapping);
    if (replacement) g_mapping = replacement;
    g_writable = 1; return 0;
}
uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t address) { (void)as; (void)address; return g_mapping; }
int mmu_map_page(AddressSpace* as, uintptr_t address, uintptr_t physical, uint64_t flags) {
    (void)as; (void)address; (void)physical; (void)flags; return -1;
}
void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    (void)as; (void)start; (void)end;
}
void mmu_sync_instruction_page(uintptr_t paddr) { (void)paddr; }

static void setup(AddressSpace* as) {
    vm_area_pool_init();
    memset(as, 0, sizeof(*as));
    vm_address_state_init(&as->vm);
    as->vm.areas.quota = NULL;
    VmAreaSpec area = {
        .start = USER_MMAP_BASE, .end = USER_MMAP_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE, .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .kind = VM_AREA_ANONYMOUS,
    };
    assert(vm_area_insert(&as->vm.areas, &area) == NEVA_STATUS_OK);
    memset(g_source, 0x5a, sizeof(g_source));
    memset(g_private, 0, sizeof(g_private));
    g_mapping = (uintptr_t)g_source;
    g_writable = g_fail_allocation = g_claims = 0;
    g_busy = 3; g_refs = 2;
}

int main(void) {
    AddressSpace as;
    setup(&as);
    const uint64_t value = 0x123456789abcdef0ULL;
    assert(copy_to_user(&as, USER_MMAP_BASE + 64, &value, sizeof(value)) == 0);
    assert(g_claims == 4 && g_writable && g_mapping == (uintptr_t)g_private);
    assert(memcmp(g_private + 64, &value, sizeof(value)) == 0);
    for (size_t i = 0; i < sizeof(g_source); i++) assert(g_source[i] == 0x5a);
    assert(copy_to_user(&as, USER_MMAP_BASE + USER_PAGE_SIZE - 4, &value, sizeof(value)) == -1);
    assert(g_private[USER_PAGE_SIZE - 1] == 0x5a);
    setup(&as);
    g_fail_allocation = 1;
    assert(copy_to_user(&as, USER_MMAP_BASE + 64, &value, sizeof(value)) == -1);
    assert(!g_writable && g_mapping == (uintptr_t)g_source && g_refs == 2);
    puts("COW copyout: transient claim contention, private bytes, bounds and allocation failure PASS");
    return 0;
}
