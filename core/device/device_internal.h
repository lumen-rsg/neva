#ifndef NEVA_CORE_DEVICE_INTERNAL_H
#define NEVA_CORE_DEVICE_INTERNAL_H

#include "device_resource.h"
#include "device_abi.h"
#include "event.h"
#include "iommu.h"
#include "pmm.h"
#include "spinlock.h"
#include "vm.h"

#include <stddef.h>
#include <stdint.h>

#define DEVICE_MAPPING_MAX NEVA_THREAD_DEVICE_MAPPING_MAX
#define DEVICE_CATALOG_LIMIT NEVA_DEVICE_CATALOG_MAX
#define DEVICE_DMA_BUFFER_LIMIT 64U
#define DEVICE_DMA_IOMMU_IOVA_BASE 0x10000000ULL
#define DEVICE_DMA_IOMMU_IOVA_LIMIT (1ULL << 48)
#define DEVICE_OWNER_DOMAIN_MAX 16U
#define DEVICE_MMIO_MAPPER_MAX 16U
#define DEVICE_NAME_MAX 32U

typedef struct NevaDeviceObject NevaDeviceObject;
typedef struct NevaDmaDomainObject NevaDmaDomainObject;
typedef struct NevaIrqObject NevaIrqObject;
typedef struct NevaIrqHandleObject NevaIrqHandleObject;

typedef struct {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* devices[DEVICE_CATALOG_LIMIT];
    uint32_t generation;
    uint16_t device_count;
    uint16_t published_count;
} NevaDeviceCatalogObject;

struct NevaDeviceObject {
    NevaObject base;
    SpinLock lock;
    char name[DEVICE_NAME_MAX];
    uintptr_t mmio_base;
    size_t mmio_bytes;
    uint32_t mmio_count;
    DeviceMmioRegion mmio_regions[NEVA_DEVICE_MMIO_MAX];
    uint64_t device_id;
    uint32_t vendor_id;
    uint32_t hardware_id;
    uint32_t device_class;
    uint32_t dma_mode;
    uint32_t flags;
    uint32_t reset_generation;
    NevaIrqObject* irq;
    uint8_t present;
    uint8_t has_irq;
    uint8_t has_mmio;
    uint8_t level_irq;
    uint8_t is_usb;
    void* transport_context;
    int (*quiesce)(void* context);
    int (*access)(void* context, uint32_t offset, int write, uint32_t* value);
    NevaObject* owner_domains[DEVICE_OWNER_DOMAIN_MAX];
    uint32_t owner_domain_refs[DEVICE_OWNER_DOMAIN_MAX];
    uint8_t owner_domain_retired[DEVICE_OWNER_DOMAIN_MAX];
    uint32_t active_owner_count;
    uint32_t mmio_map_pids[DEVICE_MMIO_MAPPER_MAX];
    uint32_t mmio_map_refs[DEVICE_MMIO_MAPPER_MAX];
    uint8_t mmio_map_overflow;
    uint8_t aperture_vmo_created;
    uint8_t pending_mapping_retire;
    uint8_t quarantined;
    uint8_t has_iommu_stream;
    uint32_t iommu_stream_id;
};

struct NevaIrqObject {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* device;
    NevaEvent* event;
    NevaObject* owner_domain;
    NevaEvent* retired_event;
    NevaObject* retired_domain;
    uint64_t observed_count;
    uint32_t intid;
    uint32_t generation;
    uint32_t reset_generation;
    uint32_t flags;
    uint8_t registered;
    uint8_t bound;
    uint8_t masked;
    uint8_t quarantined;
};

struct NevaIrqHandleObject {
    NevaObject base;
    NevaIrqObject* source;
    uint32_t reset_generation;
};

typedef struct {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* device;
    NevaObject* owner_domain;
    uintptr_t physical_base;
    uint64_t resource_id;
    uint64_t byte_length;
    uint32_t page_offset;
    uint32_t flags;
    uint32_t mapping_generation;
    uint32_t reset_generation;
} NevaMmioObject;

struct NevaDmaDomainObject {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* device;
    NevaObject* owner_domain;
    IIommu* iommu;
    uint64_t domain_id;
    uint64_t maximum_bytes;
    uint64_t charged_bytes;
    uint64_t next_iova;
    uint32_t iommu_domain_id;
    uint32_t dma_mode;
    uint32_t maximum_buffers;
    uint32_t buffer_count;
    uint32_t reset_generation;
    uint8_t iommu_attached;
};

typedef struct {
    NevaObject base;
    SpinLock lock;
    NevaDmaDomainObject* domain;
    NevaObject* owner_domain;
    uintptr_t physical_base;
    uint64_t device_address;
    uint64_t buffer_id;
    uint64_t byte_length;
    uint64_t allocated_bytes;
    uint32_t flags;
    uint32_t sync_generation;
    int allocation_order;
    uint8_t iommu_mapped;
} NevaDmaBufferObject;

typedef struct DetachedIrqRefs {
    NevaEvent* event;
    NevaObject* domain;
    NevaEvent* retired_event;
    NevaObject* retired_domain;
} DetachedIrqRefs;

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

// catalog.c globals
extern NevaDeviceCatalogObject g_device_catalog;
extern NevaDeviceObject g_device_table[DEVICE_CATALOG_LIMIT];
extern NevaIrqObject g_device_irqs[DEVICE_CATALOG_LIMIT];
extern SpinLock g_device_identity_lock;
extern uint64_t g_device_next_domain_id;
extern uint64_t g_device_next_buffer_id;

// vtables
extern const INevaObjectVTable g_device_irq_vtable;
extern const INevaObjectVTable g_device_irq_source_vtable;
extern const INevaObjectVTable g_device_mmio_vtable;
extern const INevaObjectVTable g_device_dma_domain_vtable;
extern const INevaObjectVTable g_device_vtable;

// mapping.c
uint64_t device_allocate_identity(uint64_t* next);
int device_generation_current(const NevaDeviceObject* device,
                              uint32_t generation);
int device_reset_transport(NevaDeviceObject* device);
NevaStatus device_copy_request(const NevaMessage* message, void* request,
                               size_t size);
NevaStatus device_copy_result(const NevaMessage* message, const void* result,
                              size_t size);
int device_track_owner_domain_locked(NevaDeviceObject* device,
                                     NevaObject* domain);
void device_untrack_owner_domain(NevaDeviceObject* device,
                                 NevaObject* domain);
int device_owner_domain_active_locked(const NevaDeviceObject* device,
                                      const NevaObject* domain);
void device_owner_domain_mark_retired_locked(NevaDeviceObject* device,
                                             const NevaObject* domain);
void device_retire_mappings(NevaDeviceObject* device);
int device_track_mmio_mapper(NevaDeviceObject* device,
                             uint32_t expected_generation, uint32_t pid);
void device_untrack_mmio_mapper(NevaDeviceObject* device, uint32_t pid);
int device_mark_aperture_vmo(NevaDeviceObject* device,
                             uint32_t expected_generation);
uintptr_t device_map_resource(NevaThread* thread, NevaObject* object,
                              uint64_t owner_id, uintptr_t physical_base,
                              uint32_t page_count, uint64_t pte_flags,
                              VmProt protection, NevaStatus* status_out);
NevaStatus device_unmap_resource(NevaThread* thread, NevaObject* object);

static inline int device_is_quarantined(const NevaDeviceObject* device) {
    return device
        && __atomic_load_n(&device->quarantined, __ATOMIC_ACQUIRE) != 0U;
}

static inline int device_irq_is_quarantined(const NevaIrqObject* irq) {
    return !irq
        || __atomic_load_n(&irq->quarantined, __ATOMIC_ACQUIRE) != 0U
        || device_is_quarantined(irq->device);
}

// irq.c
void device_irq_handler(uint32_t intid, void* context);
void device_irq_handle_destroy(NevaObject* object);
void device_irq_detach_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                              int defer_release, DetachedIrqRefs* out);
void device_irq_quarantine_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                                  int detach_active, int defer_release,
                                  DetachedIrqRefs* out);
void device_irq_release_detached(const DetachedIrqRefs* refs);

// mmio.c
void device_mmio_destroy(NevaObject* object);

// dma.c
void device_dma_domain_destroy(NevaObject* object);

#endif
