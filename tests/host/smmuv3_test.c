#include "iommu.h"
#include "dtb.h"
#include "device/device_internal.h"
#include "kernel_platform.h"
#include "mmu.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Include real core/device/dma.c and core/device/device.c so we test
// end-to-end DEVICE_RPC_OPEN_DMA_DOMAIN gating, SMMU wiring, architecture-
// neutral CPU mapping flags, and quarantine safety.
#define NEVA_USB_SERVICE 0
#include "../../core/device/dma.c"
#include "../../core/device/device.c"

extern IIommu* smmuv3_host_probe(
    uintptr_t mmio_base, size_t mmio_size,
    uint32_t (*read32)(void*, uint32_t),
    void (*write32)(void*, uint32_t, uint32_t),
    void (*write64)(void*, uint32_t, uint64_t),
    void* ctx, uint64_t* strtab, uintptr_t strtab_phys);

extern IIommu* smmuv3_host_probe_full(
    uintptr_t mmio_base, size_t mmio_size,
    uint32_t (*read32)(void*, uint32_t),
    void (*write32)(void*, uint32_t, uint32_t),
    void (*write64)(void*, uint32_t, uint64_t),
    void* bus_ctx,
    uintptr_t (*alloc_page)(void*, void**),
    void (*free_page)(void*, uintptr_t, void*),
    void* (*phys_to_va)(void*, uintptr_t),
    void* mem_ctx,
    uint64_t* strtab, uintptr_t strtab_phys,
    uint64_t* cmdq, uintptr_t cmdq_phys,
    uint64_t* eventq, uintptr_t eventq_phys,
    uint64_t* cd_table, uintptr_t cd_table_phys);

// ============================================================================
// Simulated SMMUv3 MMIO + Command Queue Consumer + Page Pool
// ============================================================================

#define FAKE_POOL_PAGES 64U
#define FAKE_POOL_PHYS_BASE 0x43000000UL

typedef struct {
    uint32_t idr0;
    uint32_t idr1;
    uint32_t idr5;
    uint32_t cr0;
    uint32_t cr0ack;
    uint32_t cr1;
    uint32_t cr2;
    uint32_t gbpa;
    uint32_t gerror;
    uint32_t gerrorn;
    uint64_t strtab_base;
    uint32_t strtab_base_cfg;
    uint64_t cmdq_base;
    uint32_t cmdq_prod;
    uint32_t cmdq_cons;
    uint64_t eventq_base;
    uint32_t eventq_prod;
    uint32_t eventq_cons;
    uint32_t gbpa_writes;
    int      refuse_smmuen;
    uint32_t fail_gerror_after_reads;
    uint32_t gerror_reads;
    uint64_t* cmdq_va;
    uint32_t cmd_cfgi_all_count;
    uint32_t cmd_cfgi_ste_count;
    uint32_t cmd_cfgi_cd_count;
    uint32_t cmd_tlbi_asid_count;
    uint32_t cmd_tlbi_all_count;
    uint32_t cmd_sync_count;
} FakeSmmuRegs;

typedef struct {
    _Alignas(4096) uint8_t pages[FAKE_POOL_PAGES][4096];
    uint8_t used[FAKE_POOL_PAGES];
    uint32_t live_pages;
    int fail_next_alloc;
} FakePagePool;

static uintptr_t fake_alloc_page(void* ctx, void** va_out) {
    FakePagePool* pool = (FakePagePool*)ctx;
    if (pool->fail_next_alloc) {
        pool->fail_next_alloc = 0;
        return 0U;
    }
    for (uint32_t i = 0; i < FAKE_POOL_PAGES; i++) {
        if (!pool->used[i]) {
            pool->used[i] = 1U;
            pool->live_pages++;
            memset(pool->pages[i], 0, 4096);
            if (va_out) *va_out = pool->pages[i];
            return FAKE_POOL_PHYS_BASE + (uintptr_t)i * 4096UL;
        }
    }
    return 0U;
}

static void fake_free_page(void* ctx, uintptr_t phys, void* va) {
    (void)va;
    FakePagePool* pool = (FakePagePool*)ctx;
    assert(phys >= FAKE_POOL_PHYS_BASE);
    uint32_t idx = (uint32_t)((phys - FAKE_POOL_PHYS_BASE) / 4096UL);
    assert(idx < FAKE_POOL_PAGES && pool->used[idx]);
    pool->used[idx] = 0U;
    pool->live_pages--;
}

static void* fake_phys_to_va(void* ctx, uintptr_t phys) {
    FakePagePool* pool = (FakePagePool*)ctx;
    if (phys < FAKE_POOL_PHYS_BASE) return NULL;
    uint32_t idx = (uint32_t)((phys - FAKE_POOL_PHYS_BASE) / 4096UL);
    if (idx >= FAKE_POOL_PAGES) return NULL;
    return pool->pages[idx];
}

static void fake_process_cmdq(FakeSmmuRegs* r) {
    if (!r->cmdq_va || (r->cr0 & (1U << 3)) == 0U) return;
    uint32_t log2sz = (uint32_t)(r->cmdq_base & 0x1FU);
    uint32_t idx_mask = (1U << log2sz) - 1U;
    uint32_t ptr_mask = (2U << log2sz) - 1U;
    while ((r->cmdq_cons & ptr_mask) != (r->cmdq_prod & ptr_mask)) {
        uint32_t slot = r->cmdq_cons & idx_mask;
        uint64_t op = r->cmdq_va[slot * 2U] & 0xFFULL;
        if (op == 0x03ULL) r->cmd_cfgi_ste_count++;
        else if (op == 0x04ULL) r->cmd_cfgi_all_count++;
        else if (op == 0x05ULL) r->cmd_cfgi_cd_count++;
        else if (op == 0x11ULL) r->cmd_tlbi_asid_count++;
        else if (op == 0x30ULL) r->cmd_tlbi_all_count++;
        else if (op == 0x46ULL) r->cmd_sync_count++;
        r->cmdq_cons = (r->cmdq_cons + 1U) & ptr_mask;
    }
}

static uint32_t fake_read32(void* ctx, uint32_t off) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    switch (off) {
    case 0x0000U: return r->idr0;
    case 0x0004U: return r->idr1;
    case 0x0014U: return r->idr5;
    case 0x0020U: return r->cr0;
    case 0x0024U: return r->cr0ack;
    case 0x0028U: return r->cr1;
    case 0x002CU: return r->cr2;
    case 0x0044U: return r->gbpa;
    case 0x0060U:
        r->gerror_reads++;
        if (r->fail_gerror_after_reads != 0U
            && r->gerror_reads == r->fail_gerror_after_reads) {
            return r->gerror | 1U;
        }
        return r->gerror;
    case 0x0064U: return r->gerrorn;
    case 0x0088U: return r->strtab_base_cfg;
    case 0x0098U: return r->cmdq_prod;
    case 0x009CU: return r->cmdq_cons;
    case 0x00A8U: return r->eventq_prod;
    case 0x00ACU: return r->eventq_cons;
    default: return 0U;
    }
}

static void fake_write32(void* ctx, uint32_t off, uint32_t val) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    switch (off) {
    case 0x0020U:
        r->cr0 = val;
        r->cr0ack = r->refuse_smmuen ? (val & ~1U) : val;
        break;
    case 0x0028U: r->cr1 = val; break;
    case 0x002CU: r->cr2 = val; break;
    case 0x0044U:
        r->gbpa = val & ~(1U << 31); // clear UPDATE bit immediately
        r->gbpa_writes++;
        break;
    case 0x0088U: r->strtab_base_cfg = val; break;
    case 0x0098U:
        r->cmdq_prod = val;
        fake_process_cmdq(r);
        break;
    case 0x009CU: r->cmdq_cons = val; break;
    case 0x00A8U: r->eventq_prod = val; break;
    case 0x00ACU: r->eventq_cons = val; break;
    default: break;
    }
}

static void fake_write64(void* ctx, uint32_t off, uint64_t val) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    if (off == 0x0080U) r->strtab_base = val;
    else if (off == 0x0090U) r->cmdq_base = val;
    else if (off == 0x00A0U) r->eventq_base = val;
}

static uint64_t walk_stage1_pte(FakePagePool* pool, uintptr_t pgd_phys,
                                uint64_t iova) {
    uint64_t* l0 = (uint64_t*)fake_phys_to_va(pool, pgd_phys);
    if (!l0) return 0ULL;
    uint64_t e0 = l0[(iova >> 39) & 0x1FFU];
    if ((e0 & 3ULL) != 3ULL) return 0ULL;
    uint64_t* l1 = (uint64_t*)fake_phys_to_va(
        pool, (uintptr_t)(e0 & 0x000FFFFFFFFFF000ULL));
    if (!l1) return 0ULL;
    uint64_t e1 = l1[(iova >> 30) & 0x1FFU];
    if ((e1 & 3ULL) != 3ULL) return 0ULL;
    uint64_t* l2 = (uint64_t*)fake_phys_to_va(
        pool, (uintptr_t)(e1 & 0x000FFFFFFFFFF000ULL));
    if (!l2) return 0ULL;
    uint64_t e2 = l2[(iova >> 21) & 0x1FFU];
    if ((e2 & 3ULL) != 3ULL) return 0ULL;
    uint64_t* l3 = (uint64_t*)fake_phys_to_va(
        pool, (uintptr_t)(e2 & 0x000FFFFFFFFFF000ULL));
    if (!l3) return 0ULL;
    return l3[(iova >> 12) & 0x1FFU];
}

// ============================================================================
// Minimal Host Stubs for core/device/{dma,device}.c Integration Tests
// ============================================================================

NevaDeviceCatalogObject g_device_catalog;
uint64_t g_device_next_domain_id = 1;
uint64_t g_device_next_buffer_id = 1;
const INevaObjectVTable g_device_mmio_vtable = { 0 };
const INevaObjectVTable g_device_irq_vtable = { 0 };

static KernelPlatform g_stub_platform = { 0 };
static _Alignas(4096) uint8_t g_dma_backing[8][4096];
static uint8_t g_dma_backing_used[8];
static uint32_t g_pmm_free_calls;
static uint64_t g_last_cpu_map_pte_flags;
static uint32_t g_dma_warn_logs;
static NevaObject* g_registered_object;

const KernelPlatform* kernel_platform(void) { return &g_stub_platform; }
void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* pointer) { free(pointer); }
void* physical_to_kernel(uintptr_t paddr) { return (void*)paddr; }
void arch_memory_barrier_system(void) {}
void arch_dma_clean_range(uintptr_t va, size_t len) { (void)va; (void)len; }
void arch_dma_invalidate_range(uintptr_t va, size_t len) {
    (void)va;
    (void)len;
}
void kmsg_write(int level, const char* msg) {
    (void)msg;
    if (level >= LOG_WARN) g_dma_warn_logs++;
}

uintptr_t pmm_alloc_pages(int order) {
    assert(order == 0);
    for (uint32_t i = 0; i < 8U; i++) {
        if (!g_dma_backing_used[i]) {
            g_dma_backing_used[i] = 1U;
            return (uintptr_t)g_dma_backing[i];
        }
    }
    return 0U;
}

void pmm_free_pages(uintptr_t paddr, int order) {
    (void)order;
    g_pmm_free_calls++;
    for (uint32_t i = 0; i < 8U; i++) {
        if ((uintptr_t)g_dma_backing[i] == paddr) {
            g_dma_backing_used[i] = 0U;
            return;
        }
    }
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

uint64_t device_allocate_identity(uint64_t* next) { return (*next)++; }

int device_generation_current(const NevaDeviceObject* device,
                              uint32_t generation) {
    return device && device->present && device->reset_generation == generation;
}

int device_reset_transport(NevaDeviceObject* device) {
    return (device && device->quiesce)
        ? device->quiesce(device->transport_context) : -1;
}

void device_retire_mappings(NevaDeviceObject* device) { (void)device; }
void device_mmio_destroy(NevaObject* object) { kfree(object); }
void device_irq_handle_destroy(NevaObject* object) { kfree(object); }
void device_irq_handler(uint32_t intid, void* context) {
    (void)intid;
    (void)context;
}
void device_irq_detach_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                              int defer_release, DetachedIrqRefs* out) {
    (void)irq;
    (void)new_reset_gen;
    (void)defer_release;
    if (out) *out = (DetachedIrqRefs){ 0 };
}
void device_irq_quarantine_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                                  int detach_active, int defer_release,
                                  DetachedIrqRefs* out) {
    (void)irq;
    (void)new_reset_gen;
    (void)detach_active;
    (void)defer_release;
    if (out) *out = (DetachedIrqRefs){ 0 };
}
void device_irq_release_detached(const DetachedIrqRefs* refs) { (void)refs; }
int irq_register(uint32_t intid, irq_handler_fn handler, void* ctx) {
    (void)intid;
    (void)handler;
    (void)ctx;
    return 0;
}

int device_track_owner_domain_locked(NevaDeviceObject* device,
                                     NevaObject* domain) {
    (void)device;
    (void)domain;
    return 0;
}

void device_untrack_owner_domain(NevaDeviceObject* device, NevaObject* domain) {
    (void)device;
    (void)domain;
}

NevaStatus device_copy_request(const NevaMessage* message, void* request,
                               size_t size) {
    if (!message || message->arg1 != size || message->arg0 == 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memcpy(request, (const void*)(uintptr_t)message->arg0, size);
    return NEVA_STATUS_OK;
}

NevaStatus device_copy_result(const NevaMessage* message, const void* result,
                              size_t size) {
    if (!message || message->arg1 != size || message->arg0 == 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memcpy((void*)(uintptr_t)message->arg0, result, size);
    return NEVA_STATUS_OK;
}

uintptr_t device_map_resource(NevaThread* thread, NevaObject* object,
                              uint64_t owner_id, uintptr_t physical_base,
                              uint32_t page_count, uint64_t pte_flags,
                              VmProt protection, NevaStatus* status_out) {
    (void)thread;
    (void)object;
    (void)owner_id;
    (void)physical_base;
    (void)page_count;
    (void)protection;
    g_last_cpu_map_pte_flags = pte_flags;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return 0x20000000UL;
}

NevaStatus device_unmap_resource(NevaThread* thread, NevaObject* object) {
    (void)thread;
    (void)object;
    return NEVA_STATUS_OK;
}

neva_handle_t process_handle_register(NevaThread* thread, NevaObject* object,
                                      uint32_t rights) {
    (void)thread;
    (void)rights;
    g_registered_object = object_acquire(object);
    return 42U;
}

// ============================================================================
// Tests
// ============================================================================

static void test_absent_fallback(void) {
    DeviceInfo info = { 0 };
    assert(platform_iommu_init(&info) == 0);
    IIommu* iommu = iommu_default();
    assert(iommu != NULL);
    const IIommuVTable* vt = iommu_vtable(iommu);
    assert(vt != NULL);

    IommuStatus st = { 0 };
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.present == 0U);
    assert(st.mode == IOMMU_MODE_ABSENT);
    uint32_t dom = 0;
    assert(vt->create_domain(iommu, &dom) == NEVA_STATUS_NOT_SUPPORTED);
    assert(vt->set_default_mode(iommu, IOMMU_MODE_ABORT)
           == NEVA_STATUS_NOT_SUPPORTED);
}

static void test_bypass_only_honest_state(void) {
    // Probe without CMDQ/CD/page-allocator: SMMUEN MUST remain 0 and the
    // adapter must NEVER report IOMMU_MODE_TRANSLATE or create fake domains.
    FakeSmmuRegs regs = {
        .idr0 = (1U << 0) | (1U << 1) | (1U << 3), // S2P | S1P | TTF_AARCH64
        .idr1 = 16U,
        .idr5 = (1U << 4) | 5U,                    // GRAN4K | OAS=48-bit
        .cr0 = 1U,                                 // Initially enabled
        .cr0ack = 1U,
    };
    uint64_t strtab[256U * 8U];
    memset(strtab, 0, sizeof(strtab));

    IIommu* iommu = smmuv3_host_probe(
        0x09050000UL, 0x20000U, fake_read32, fake_write32, fake_write64,
        &regs, strtab, 0x41000000UL);
    assert(iommu != NULL);
    const IIommuVTable* vt = iommu_vtable(iommu);

    IommuStatus st = { 0 };
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.present == 1U);
    assert(st.mode == IOMMU_MODE_BYPASS);
    assert(regs.cr0 == 0U); // SMMUEN == 0!
    assert((regs.strtab_base & ~0x3FULL) == ((1ULL << 62) | 0x41000000ULL));
    assert(regs.strtab_base_cfg == 8U);
    assert(strtab[0] == ((4ULL << 1) | 1ULL)); // Valid + BYPASS

    // Switching unmatched policy to ABORT updates GBPA and STEs honestly.
    assert(vt->set_default_mode(iommu, IOMMU_MODE_ABORT) == NEVA_STATUS_OK);
    assert((regs.gbpa & (1U << 20)) != 0U);
    assert(strtab[0] == 1ULL); // Valid + ABORT
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mode == IOMMU_MODE_ABORT);

    // Must refuse domain creation/attach/map when SMMUEN == 0 (no fake isolation).
    uint32_t dom = 0;
    assert(vt->create_domain(iommu, &dom) == NEVA_STATUS_NOT_SUPPORTED);
    assert(vt->attach_device(iommu, 1U, 7U) == NEVA_STATUS_NOT_SUPPORTED);
    assert(vt->map(iommu, 1U, 0x10000ULL, 0x42000000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_NOT_SUPPORTED);
}

static void test_stage1_hardware_translation_and_dma_wiring(void) {
    static _Alignas(4096) uint64_t strtab[256U * 8U];
    static _Alignas(4096) uint64_t cmdq[256U * 2U];
    static _Alignas(4096) uint64_t eventq[128U * 4U];
    static _Alignas(4096) uint64_t cd_table[64U * 8U];
    static FakePagePool pool;

    memset(strtab, 0, sizeof(strtab));
    memset(cmdq, 0, sizeof(cmdq));
    memset(eventq, 0, sizeof(eventq));
    memset(cd_table, 0, sizeof(cd_table));
    memset(&pool, 0, sizeof(pool));

    FakeSmmuRegs regs = {
        .idr0 = (1U << 0) | (1U << 1) | (1U << 3) | (1U << 4), // S2P|S1P|AA64|COHACC
        .idr1 = 16U | (19U << 16) | (19U << 21),               // SID16|EVQS19|CMDQS19
        .idr5 = (1U << 4) | 5U,                                // GRAN4K|OAS=48
        .cr0 = 1U,
        .cr0ack = 1U,
        .cmdq_va = cmdq,
    };

    IIommu* iommu = smmuv3_host_probe_full(
        0x09050000UL, 0x20000U, fake_read32, fake_write32, fake_write64, &regs,
        fake_alloc_page, fake_free_page, fake_phys_to_va, &pool,
        strtab, 0x41000000UL, cmdq, 0x41010000UL,
        eventq, 0x41020000UL, cd_table, 0x41030000UL);
    assert(iommu != NULL);
    const IIommuVTable* vt = iommu_vtable(iommu);

    // 1. SMMUEN | CMDQEN | EVENTQEN must be enabled and acknowledged in hardware.
    assert((regs.cr0 & 0xDU) == 0xDU);
    assert((regs.cr0ack & 0xDU) == 0xDU);
    assert(regs.cmd_cfgi_all_count == 1U);
    assert(regs.cmd_tlbi_all_count == 1U);
    assert(regs.cmd_sync_count >= 2U);

    IommuStatus st = { 0 };
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.present == 1U);
    assert(st.mode == IOMMU_MODE_TRANSLATE);
    assert(st.stage1_supported == 1U);
    assert(st.granule_4k == 1U);
    assert(st.oas_bits == 48U);

    // Switch unmatched streams to ABORT while keeping active Stage-1 translation.
    assert(vt->set_default_mode(iommu, IOMMU_MODE_ABORT) == NEVA_STATUS_OK);
    assert(strtab[0] == 1ULL); // Unattached stream 0 is Valid + ABORT
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mode == IOMMU_MODE_TRANSLATE);

    // 2. Create domain -> real CD + L0 root table allocated; attach stream 7.
    uint32_t dom = 0;
    assert(vt->create_domain(iommu, &dom) == NEVA_STATUS_OK);
    assert(dom == 1U);
    assert(pool.live_pages == 1U); // L0 root PGD

    uint64_t* cd = &cd_table[(dom - 1U) * 8U];
    assert((cd[0] & (1ULL << 31)) != 0ULL); // Valid
    assert((cd[0] & (1ULL << 41)) != 0ULL); // AA64
    assert((cd[0] & (1ULL << 30)) != 0ULL); // EPD1
    assert(((cd[0] >> 48) & 0xFFFFULL) == dom);
    uintptr_t pgd_phys = (uintptr_t)(cd[1] & 0x000FFFFFFFFFF000ULL);
    assert(pgd_phys == FAKE_POOL_PHYS_BASE);

    // Verify P2 CMDQ prod rollback when second command push (CFGI_CD) fails
    // before SMMU_REG_CMDQ_PROD is rung.
    // attach_device calls:
    //   (a) break-before-make CFGI_STE + SYNC: 3 gerror reads (push STE, push SYNC, sync poll)
    //   (b) post-write CFGI_STE + CFGI_CD + SYNC: read 4 = push STE, read 5 = push CD (fail!)
    uint32_t prod_before_fail = regs.cmdq_prod;
    regs.gerror_reads = 0U;
    regs.fail_gerror_after_reads = 5U;
    assert(vt->attach_device(iommu, dom, 9U) == NEVA_STATUS_IO);
    regs.fail_gerror_after_reads = 0U;
    // Break-before-make submitted 2 cmds (CFGI_STE + SYNC), then post-write
    // CFGI_STE pushed 1 cmd and CFGI_CD failed -> software cmdq_prod rolled
    // back to regs.cmdq_prod instead of drifting by +1!
    assert(regs.cmdq_prod == ((prod_before_fail + 2U) & 0x1FFU));
    assert(regs.cmdq_cons == regs.cmdq_prod);

    // Subsequent attach on stream 7 succeeds and keeps prod/cons in lockstep.
    uint32_t prod_before_ok = regs.cmdq_prod;
    assert(vt->attach_device(iommu, dom, 7U) == NEVA_STATUS_OK);
    // 2 cmds (break-before-make CFGI_STE+SYNC) + 3 cmds (CFGI_STE+CFGI_CD+SYNC) = 5.
    assert(regs.cmdq_prod == ((prod_before_ok + 5U) & 0x1FFU));
    assert(regs.cmdq_cons == regs.cmdq_prod);
    assert(vt->attach_device(iommu, dom, 7U) == NEVA_STATUS_BUSY);
    uintptr_t expected_cd_phys = 0x41030000UL;
    assert((strtab[7U * 8U] & 0xFULL) == ((5ULL << 1) | 1ULL)); // V | S1_TRANS
    assert((strtab[7U * 8U] & 0x000FFFFFFFFFFFC0ULL) == expected_cd_phys);
    assert(regs.cmd_cfgi_ste_count >= 2U);
    assert(regs.cmd_cfgi_cd_count >= 1U);
    assert(vt->destroy_domain(iommu, dom) == NEVA_STATUS_BUSY);

    // 3. Map RW and RO ranges and verify actual 4-level VMSAv8-64 PTEs,
    //    explicitly checking AP[1]=1 (unprivileged PCIe/VirtIO DMA access):
    //    AP[2:1] == 0b01 for RW, 0b11 for RO, plus PXN/UXN/AF/SH_IS/Attr1.
    assert(vt->map(iommu, dom, 0x10000ULL, 0x42000000UL, 0x2000U,
                   IOMMU_PROT_READ | IOMMU_PROT_WRITE) == NEVA_STATUS_OK);
    assert(vt->map(iommu, dom, 0x20000ULL, 0x42010000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_OK);

    uint64_t pte_rw0 = walk_stage1_pte(&pool, pgd_phys, 0x10000ULL);
    uint64_t pte_rw1 = walk_stage1_pte(&pool, pgd_phys, 0x11000ULL);
    uint64_t pte_ro = walk_stage1_pte(&pool, pgd_phys, 0x20000ULL);
    assert((pte_rw0 & 0x000FFFFFFFFFF000ULL) == 0x42000000ULL);
    assert((pte_rw1 & 0x000FFFFFFFFFF000ULL) == 0x42001000ULL);
    assert((pte_rw0 & 3ULL) == 3ULL);                 // VALID | PAGE
    assert(((pte_rw0 >> 2) & 7ULL) == 1ULL);          // MAIR Attr1 (Normal WB)
    assert(((pte_rw0 >> 6) & 3ULL) == 1ULL);          // AP[2:1]=0b01 (EL0/1 RW)
    assert(((pte_rw0 >> 8) & 3ULL) == 3ULL);          // Inner Shareable
    assert((pte_rw0 & (1ULL << 10)) != 0ULL);         // AF=1
    assert((pte_rw0 & (1ULL << 53)) != 0ULL);         // PXN=1
    assert((pte_rw0 & (1ULL << 54)) != 0ULL);         // UXN=1
    assert((pte_ro & 0x000FFFFFFFFFF000ULL) == 0x42010000ULL);
    assert(((pte_ro >> 6) & 3ULL) == 3ULL);           // AP[2:1]=0b11 (EL0/1 RO)
    assert((pte_ro & (1ULL << 53)) != 0ULL);          // PXN=1
    assert((pte_ro & (1ULL << 54)) != 0ULL);          // UXN=1

    // Overlap, alignment, and OOM rollback checks.
    assert(vt->map(iommu, dom, 0x11000ULL, 0x42002000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_ALREADY_EXISTS);
    assert(vt->map(iommu, dom, 0x10001ULL, 0x42002000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_INVALID_ARGUMENT);
    pool.fail_next_alloc = 1;
    assert(vt->map(iommu, dom, 0x0000008000000000ULL, 0x42020000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_NO_MEMORY);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mapped_pages == 3ULL);

    // 4. Unmap clears actual L3 PTEs and issues TLBI_NH_ASID.
    uint32_t tlbi_before = regs.cmd_tlbi_asid_count;
    assert(vt->unmap(iommu, dom, 0x10000ULL, 0x2000U) == NEVA_STATUS_OK);
    assert(walk_stage1_pte(&pool, pgd_phys, 0x10000ULL) == 0ULL);
    assert(walk_stage1_pte(&pool, pgd_phys, 0x11000ULL) == 0ULL);
    assert(regs.cmd_tlbi_asid_count == tlbi_before + 1U);
    assert(vt->unmap(iommu, dom, 0x10000ULL, 0x2000U) == NEVA_STATUS_NOT_FOUND);

    // 5. Live CR0ACK honesty check: if SMMUEN drops to 0 in hardware, status
    //    MUST NOT claim IOMMU_MODE_TRANSLATE and new ops must fail closed.
    regs.cr0ack &= ~1U;
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mode == IOMMU_MODE_ABORT);
    assert(vt->map(iommu, dom, 0x30000ULL, 0x42030000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_NOT_SUPPORTED);
    regs.cr0ack |= 1U;

    // Detach and destroy test domain 1 so active_domains & live_pages reset to 0.
    assert(vt->detach_device(iommu, dom, 7U) == NEVA_STATUS_OK);
    assert(strtab[7U * 8U] == 1ULL); // Restored to Valid + ABORT
    assert(vt->destroy_domain(iommu, dom) == NEVA_STATUS_OK);
    assert(cd[0] == 0ULL);
    assert(pool.live_pages == 0U);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 0U);
    assert(st.mapped_pages == 0ULL);

    // 6. Test REAL device_rpc_open_dma_domain() gating against live SMMUv3:
    NevaThread caller = { 0 };
    NevaDmaDomainCreateV1 create_req = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_req),
        .mode_ceiling = NEVA_DMA_IOMMU,
        .maximum_buffers = 8U,
        .maximum_bytes = 64U * 4096U,
    };
    NevaMessage open_msg = {
        .caller = &caller,
        .method = DEVICE_RPC_OPEN_DMA_DOMAIN,
        .arg0 = (uint64_t)(uintptr_t)&create_req,
        .arg1 = sizeof(create_req),
    };

    // 6a. Unattached device (has_iommu_stream == 0) MUST NOT consume an SMMU
    //     domain or allocate unused page tables, even with mode_ceiling=IOMMU.
    NevaDeviceObject unattached_dev = { 0 };
    object_init_typed(&unattached_dev.base, &g_device_vtable,
                      NEVA_OBJECT_DEVICE);
    object_acquire(&unattached_dev.base);
    spinlock_init(&unattached_dev.lock);
    unattached_dev.present = 1U;
    unattached_dev.reset_generation = 1U;
    unattached_dev.dma_mode = NEVA_DMA_BOUNCE;
    unattached_dev.has_iommu_stream = 0U;

    g_registered_object = NULL;
    assert(device_rpc(&unattached_dev.base, &open_msg) == 42U);
    NevaDmaDomainObject* unattached_dom =
        (NevaDmaDomainObject*)g_registered_object;
    assert(unattached_dom != NULL);
    assert(unattached_dom->iommu == NULL);
    assert(unattached_dom->iommu_attached == 0U);
    assert(unattached_dom->dma_mode == NEVA_DMA_BOUNCE);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 0U);
    assert(pool.live_pages == 0U);

    NevaDmaAllocateV1 alloc_req = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(alloc_req),
        .byte_length = 4096U,
        .alignment = 4096U,
        .flags = NEVA_DMA_FLAG_CPU_READ | NEVA_DMA_FLAG_DEVICE_READ,
    };
    NevaMessage amsg = {
        .caller = &caller,
        .method = DMA_DOMAIN_RPC_ALLOCATE,
        .arg0 = (uint64_t)(uintptr_t)&alloc_req,
        .arg1 = sizeof(alloc_req),
    };
    g_registered_object = NULL;
    assert(dma_domain_rpc(&unattached_dom->base, &amsg) == 42U);
    NevaDmaBufferObject* ubuf = (NevaDmaBufferObject*)g_registered_object;
    assert(ubuf->iommu_mapped == 0U);
    assert(ubuf->device_address == (uint64_t)ubuf->physical_base);
    assert(pool.live_pages == 0U);
    object_release(&ubuf->base);
    object_release(&unattached_dom->base);

    // 6b. Attached device (has_iommu_stream == 1) with mode_ceiling ==
    //     NEVA_DMA_BOUNCE MUST honor the ceiling and NOT allocate SMMU domain.
    NevaDeviceObject attached_dev = { 0 };
    object_init_typed(&attached_dev.base, &g_device_vtable, NEVA_OBJECT_DEVICE);
    object_acquire(&attached_dev.base);
    spinlock_init(&attached_dev.lock);
    attached_dev.present = 1U;
    attached_dev.reset_generation = 1U;
    attached_dev.dma_mode = NEVA_DMA_IOMMU;
    attached_dev.has_iommu_stream = 1U;
    attached_dev.iommu_stream_id = 7U;

    create_req.mode_ceiling = NEVA_DMA_BOUNCE;
    g_registered_object = NULL;
    assert(device_rpc(&attached_dev.base, &open_msg) == 42U);
    NevaDmaDomainObject* bounce_capped_dom =
        (NevaDmaDomainObject*)g_registered_object;
    assert(bounce_capped_dom->iommu == NULL);
    assert(bounce_capped_dom->iommu_attached == 0U);
    assert(bounce_capped_dom->dma_mode == NEVA_DMA_BOUNCE);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 0U);
    assert(pool.live_pages == 0U);
    object_release(&bounce_capped_dom->base);

    // 6c. Attached device with mode_ceiling == NEVA_DMA_IOMMU creates SMMU
    //     domain, attaches stream 7, reports NEVA_DMA_IOMMU, and maps IOVA!=PA!
    create_req.mode_ceiling = NEVA_DMA_IOMMU;
    g_registered_object = NULL;
    assert(device_rpc(&attached_dev.base, &open_msg) == 42U);
    NevaDmaDomainObject* dma_dom = (NevaDmaDomainObject*)g_registered_object;
    assert(dma_dom->iommu == iommu);
    assert(dma_dom->iommu_attached == 1U);
    assert(dma_dom->dma_mode == NEVA_DMA_IOMMU);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 1U);

    uint64_t* dom_cd = &cd_table[(dma_dom->iommu_domain_id - 1U) * 8U];
    uintptr_t dom_pgd = (uintptr_t)(dom_cd[1] & 0x000FFFFFFFFFF000ULL);

    NevaDmaDomainInfoV1 dom_info = { 0 };
    NevaMessage qmsg = {
        .caller = &caller,
        .method = DMA_DOMAIN_RPC_QUERY,
        .arg0 = (uint64_t)(uintptr_t)&dom_info,
        .arg1 = sizeof(dom_info),
    };
    assert(dma_domain_rpc(&dma_dom->base, &qmsg) == NEVA_STATUS_OK);
    assert(dom_info.mode == NEVA_DMA_IOMMU);

    g_registered_object = NULL;
    assert(dma_domain_rpc(&dma_dom->base, &amsg) == 42U);
    NevaDmaBufferObject* buf = (NevaDmaBufferObject*)g_registered_object;
    assert(buf->iommu_mapped == 1U);
    assert(buf->device_address == DEVICE_DMA_IOMMU_IOVA_BASE);
    assert(buf->device_address != (uint64_t)buf->physical_base);
    uint64_t buf_pte = walk_stage1_pte(&pool, dom_pgd, buf->device_address);
    assert((buf_pte & 0x000FFFFFFFFFF000ULL)
           == ((uint64_t)buf->physical_base & 0x000FFFFFFFFFF000ULL));
    assert(((buf_pte >> 6) & 3ULL) == 3ULL); // AP[2:1]=0b11 (unpriv RO)
    assert((buf_pte & (1ULL << 53)) != 0ULL && (buf_pte & (1ULL << 54)) != 0ULL);

    // Verify DMA_BUFFER_RPC_MAP_CPU uses architecture-neutral RO+DEVICE flags.
    NevaMessage mmsg = {
        .caller = &caller,
        .method = DMA_BUFFER_RPC_MAP_CPU,
        .arg0 = 0,
        .arg1 = 0,
    };
    assert(dma_buffer_rpc(&buf->base, &mmsg) == 0x20000000UL);
    assert(g_last_cpu_map_pte_flags == (PTE_USER_RO | PTE_BACKING_DEVICE));

    // Destroy buffer -> must unmap SMMU PTE and free PMM frame cleanly.
    g_pmm_free_calls = 0U;
    uint64_t mapped_iova = buf->device_address;
    object_release(&buf->base);
    assert(walk_stage1_pte(&pool, dom_pgd, mapped_iova) == 0ULL);
    assert(g_pmm_free_calls == 1U);

    // Destroy DMA domain -> detaches stream 7, destroys SMMU domain, frees all PTs!
    object_release(&dma_dom->base);
    assert(strtab[7U * 8U] == 1ULL); // Restored to Valid + ABORT
    assert(dom_cd[0] == 0ULL);       // CD cleared
    assert(pool.live_pages == 0U);   // Zero page table leaks
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 0U);
    assert(st.mapped_pages == 0ULL);

    // 7. Verify unisolated bounce buffer on quarantined device is NOT returned to PMM.
    NevaDeviceObject qdev = { 0 };
    object_init_typed(&qdev.base, &g_device_vtable, NEVA_OBJECT_DEVICE);
    object_acquire(&qdev.base);
    spinlock_init(&qdev.lock);
    qdev.present = 1U;
    qdev.reset_generation = 1U;
    qdev.dma_mode = NEVA_DMA_BOUNCE;

    create_req.mode_ceiling = NEVA_DMA_BOUNCE;
    g_registered_object = NULL;
    assert(device_rpc(&qdev.base, &open_msg) == 42U);
    NevaDmaDomainObject* bdom = (NevaDmaDomainObject*)g_registered_object;

    alloc_req.flags = NEVA_DMA_FLAG_CPU_READ | NEVA_DMA_FLAG_CPU_WRITE
        | NEVA_DMA_FLAG_DEVICE_READ | NEVA_DMA_FLAG_DEVICE_WRITE;
    g_registered_object = NULL;
    assert(dma_domain_rpc(&bdom->base, &amsg) == 42U);
    NevaDmaBufferObject* qbuf = (NevaDmaBufferObject*)g_registered_object;
    assert(dma_buffer_rpc(&qbuf->base, &mmsg) == 0x20000000UL);
    assert(g_last_cpu_map_pte_flags == (PTE_USER_RW | PTE_BACKING_DEVICE));

    // Simulate quiesce failure quarantining the device before buffer teardown.
    qdev.quarantined = 1U;
    g_pmm_free_calls = 0U;
    g_dma_warn_logs = 0U;
    object_release(&qbuf->base);
    assert(g_pmm_free_calls == 0U); // Physical pages quarantined, NOT freed!
    assert(g_dma_warn_logs >= 1U);
    object_release(&bdom->base);
}

int main(void) {
    test_absent_fallback();
    test_bypass_only_honest_state();
    test_stage1_hardware_translation_and_dma_wiring();
    printf("smmuv3_test: PASS\n");
    return 0;
}
