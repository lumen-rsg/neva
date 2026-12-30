#include "iommu.h"
#include "dtb.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern IIommu* smmuv3_host_probe(
    uintptr_t mmio_base, size_t mmio_size,
    uint32_t (*read32)(void*, uint32_t),
    void (*write32)(void*, uint32_t, uint32_t),
    void (*write64)(void*, uint32_t, uint64_t),
    void* ctx, uint64_t* strtab, uintptr_t strtab_phys);

typedef struct {
    uint32_t idr0;
    uint32_t idr1;
    uint32_t idr5;
    uint32_t cr0;
    uint32_t cr0ack;
    uint32_t gbpa;
    uint64_t strtab_base;
    uint32_t strtab_base_cfg;
    uint32_t gbpa_writes;
} FakeSmmuRegs;

static uint32_t fake_read32(void* ctx, uint32_t off) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    switch (off) {
    case 0x0000U: return r->idr0;
    case 0x0004U: return r->idr1;
    case 0x0014U: return r->idr5;
    case 0x0020U: return r->cr0;
    case 0x0024U: return r->cr0ack;
    case 0x0044U: return r->gbpa;
    case 0x0088U: return r->strtab_base_cfg;
    default: return 0U;
    }
}

static void fake_write32(void* ctx, uint32_t off, uint32_t val) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    switch (off) {
    case 0x0020U:
        r->cr0 = val;
        r->cr0ack = val;
        break;
    case 0x0044U:
        r->gbpa = val & ~(1U << 31); // clear UPDATE bit immediately
        r->gbpa_writes++;
        break;
    case 0x0088U:
        r->strtab_base_cfg = val;
        break;
    default:
        break;
    }
}

static void fake_write64(void* ctx, uint32_t off, uint64_t val) {
    FakeSmmuRegs* r = (FakeSmmuRegs*)ctx;
    if (off == 0x0080U) {
        r->strtab_base = val;
    }
}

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
    assert(vt->set_default_mode(iommu, IOMMU_MODE_ABORT) == NEVA_STATUS_NOT_SUPPORTED);
}

static void test_probe_and_domains(void) {
    FakeSmmuRegs regs = {
        .idr0 = (1U << 0) | (1U << 1), // S2P | S1P
        .idr1 = 16U,                   // SIDSIZE = 16 bits (clamped to 8 in linear strtab)
        .idr5 = (1U << 4) | 5U,        // GRAN4K | OAS=48-bit
        .cr0 = 1U,                     // Initially enabled so probe disables it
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
    assert(st.stage1_supported == 1U);
    assert(st.stage2_supported == 1U);
    assert(st.granule_4k == 1U);
    assert(st.sid_bits == 16U);
    assert(st.oas_bits == 48U);
    assert(regs.cr0 == 0U);
    assert((regs.strtab_base & ~0x3FULL) == ((1ULL << 62) | 0x41000000ULL));
    assert(regs.strtab_base_cfg == 8U);
    // STE 0 should be valid + bypass (cfg=4 -> (4 << 1) | 1 = 9)
    assert(strtab[0] == ((4ULL << 1) | 1ULL));

    // Switch default policy to fail-closed ABORT
    assert(vt->set_default_mode(iommu, IOMMU_MODE_ABORT) == NEVA_STATUS_OK);
    assert((regs.gbpa & (1U << 20)) != 0U);
    assert(strtab[0] == 1ULL); // Valid + Abort (cfg=0)

    // Create domain, attach stream 7, verify STE transitions to S1_TRANS (cfg=5 -> 11)
    uint32_t dom = 0;
    assert(vt->create_domain(iommu, &dom) == NEVA_STATUS_OK);
    assert(dom >= 1U);
    assert(vt->attach_device(iommu, dom, 7U) == NEVA_STATUS_OK);
    assert(vt->attach_device(iommu, dom, 7U) == NEVA_STATUS_BUSY);
    assert(strtab[7U * 8U] == ((5ULL << 1) | 1ULL));
    assert(vt->destroy_domain(iommu, dom) == NEVA_STATUS_BUSY);

    // Map / overlap / unmap IOVA
    assert(vt->map(iommu, dom, 0x10000ULL, 0x42000000UL, 0x2000U,
                   IOMMU_PROT_READ | IOMMU_PROT_WRITE) == NEVA_STATUS_OK);
    assert(vt->map(iommu, dom, 0x11000ULL, 0x42002000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_ALREADY_EXISTS);
    assert(vt->map(iommu, dom, 0x10001ULL, 0x42002000UL, 0x1000U,
                   IOMMU_PROT_READ) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mapped_pages == 2ULL);

    assert(vt->unmap(iommu, dom, 0x10000ULL, 0x2000U) == NEVA_STATUS_OK);
    assert(vt->unmap(iommu, dom, 0x10000ULL, 0x2000U) == NEVA_STATUS_NOT_FOUND);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.mapped_pages == 0ULL);

    // Detach restores default ABORT STE; destroy succeeds
    assert(vt->detach_device(iommu, dom, 7U) == NEVA_STATUS_OK);
    assert(strtab[7U * 8U] == 1ULL);
    assert(vt->destroy_domain(iommu, dom) == NEVA_STATUS_OK);
    assert(vt->get_status(iommu, &st) == NEVA_STATUS_OK);
    assert(st.active_domains == 0U);
}

int main(void) {
    test_absent_fallback();
    test_probe_and_domains();
    printf("smmuv3_test: PASS\n");
    return 0;
}
