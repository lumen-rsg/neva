#pragma once

#include "device_info.h"
#include "neva_abi.h"
#include "object.h"
#include <stddef.h>
#include <stdint.h>

// ============================================================================
// Platformless IOMMU Port Contract (NI-SEC-P13)
// ============================================================================

typedef enum {
    IOMMU_MODE_ABSENT = 0,    // No hardware IOMMU present; graceful no-op fallback
    IOMMU_MODE_BYPASS,        // Hardware present, unmatched streams pass through
    IOMMU_MODE_ABORT,         // Hardware present, unmatched streams fail-closed
    IOMMU_MODE_TRANSLATE,     // Hardware present, stream-table translation active
} IommuMode;

#define IOMMU_PROT_READ  (1U << 0)
#define IOMMU_PROT_WRITE (1U << 1)
#define IOMMU_PROT_MASK  (IOMMU_PROT_READ | IOMMU_PROT_WRITE)

typedef struct {
    IommuMode mode;
    uint8_t   present;
    uint8_t   stage1_supported;
    uint8_t   stage2_supported;
    uint8_t   granule_4k;
    uint32_t  sid_bits;
    uint32_t  oas_bits;
    uint32_t  active_domains;
    uint64_t  mapped_pages;
    uintptr_t mmio_base;
    size_t    mmio_size;
} IommuStatus;

typedef struct IIommu IIommu;

typedef struct {
    INevaObjectVTable base_vtable;
    NevaStatus (*get_status)(IIommu* self, IommuStatus* out);
    NevaStatus (*set_default_mode)(IIommu* self, IommuMode mode);
    NevaStatus (*create_domain)(IIommu* self, uint32_t* domain_id_out);
    NevaStatus (*destroy_domain)(IIommu* self, uint32_t domain_id);
    NevaStatus (*attach_device)(IIommu* self, uint32_t domain_id,
                                uint32_t stream_id);
    NevaStatus (*detach_device)(IIommu* self, uint32_t domain_id,
                                uint32_t stream_id);
    NevaStatus (*map)(IIommu* self, uint32_t domain_id, uint64_t iova,
                      uintptr_t paddr, size_t size, uint32_t prot);
    NevaStatus (*unmap)(IIommu* self, uint32_t domain_id, uint64_t iova,
                        size_t size);
} IIommuVTable;

struct IIommu {
    NevaObject base;
};

static inline const IIommuVTable* iommu_vtable(const IIommu* iommu) {
    return iommu ? (const IIommuVTable*)iommu->base.vtable : NULL;
}

// Platform boot initialization and default IOMMU accessor.
// Returns 0 when an IOMMU was initialized or gracefully fell back to absent mode.
int platform_iommu_init(const DeviceInfo* info);
IIommu* iommu_default(void);
