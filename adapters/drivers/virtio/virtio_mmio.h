//
// Shared Virtio-MMIO Transport Layer for Neva OS (ARM64)
//
// Provides common register definitions, virtqueue structures, and helper
// functions used by all virtio device drivers (blk, gpu, input, console).
//
// Each VirtioTransport represents a single virtqueue. Drivers that need
// multiple queues allocate multiple VirtioTransport instances.
//

#pragma once

#include <stdint.h>
#include <stddef.h>
#include "spinlock.h"

// ============================================================================
// Virtio-MMIO Register Offsets
// ============================================================================

#define VIRTIO_MMIO_MAGIC_VALUE       0x000
#define VIRTIO_MMIO_VERSION           0x004
#define VIRTIO_MMIO_DEVICE_ID         0x008
#define VIRTIO_MMIO_VENDOR_ID         0x00c
#define VIRTIO_MMIO_DEVICE_FEATURES   0x010
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIRTIO_MMIO_DRIVER_FEATURES   0x020
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIRTIO_MMIO_GUEST_PAGE_SIZE   0x028
#define VIRTIO_MMIO_QUEUE_SEL         0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX     0x034
#define VIRTIO_MMIO_QUEUE_NUM         0x038
#define VIRTIO_MMIO_QUEUE_ALIGN       0x03C
#define VIRTIO_MMIO_QUEUE_PFN         0x040
#define VIRTIO_MMIO_QUEUE_READY       0x044
#define VIRTIO_MMIO_QUEUE_NOTIFY      0x050
#define VIRTIO_MMIO_INTERRUPT_STATUS  0x060
#define VIRTIO_MMIO_INTERRUPT_ACK     0x064
#define VIRTIO_MMIO_STATUS            0x070
#define VIRTIO_MMIO_QUEUE_DESC_LOW    0x080
#define VIRTIO_MMIO_QUEUE_DESC_HIGH   0x084
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW   0x090
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH  0x094
#define VIRTIO_MMIO_QUEUE_USED_LOW    0x0a0
#define VIRTIO_MMIO_QUEUE_USED_HIGH   0x0a4
#define VIRTIO_MMIO_CONFIG            0x100

// Status register bits (VirtIO 1.x specification)
#define VIRTIO_STATUS_ACKNOWLEDGE     1
#define VIRTIO_STATUS_DRIVER          2
#define VIRTIO_STATUS_DRIVER_OK       4
#define VIRTIO_STATUS_FEATURES_OK     8
#define VIRTIO_STATUS_NEEDS_RESET     64
#define VIRTIO_STATUS_FAILED          128

// Common feature bits
#define VIRTIO_F_VERSION_1            (1ULL << 32)

// Descriptor flags
#define VRING_DESC_F_NEXT             1
#define VRING_DESC_F_WRITE            2

// Expected magic value: "virt" in little-endian
#define VIRTIO_MAGIC                  0x74726976UL

// Virtio device IDs
#define VIRTIO_DEVICE_ID_NET          1
#define VIRTIO_DEVICE_ID_BLK          2
#define VIRTIO_DEVICE_ID_CONSOLE      3
#define VIRTIO_DEVICE_ID_GPU          16
#define VIRTIO_DEVICE_ID_INPUT        18

// Virtio-net feature bits
#define VIRTIO_NET_F_CSUM             (1ULL << 0)
#define VIRTIO_NET_F_GUEST_CSUM       (1ULL << 1)
#define VIRTIO_NET_F_MAC              (1ULL << 5)
#define VIRTIO_NET_F_STATUS           (1ULL << 16)

// ============================================================================
// Virtqueue Structures (Split Format)
// ============================================================================

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} VirtioVringDesc;

_Static_assert(sizeof(VirtioVringDesc) == 16, "VirtioVringDesc must be 16 bytes");

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];  // Flexible array: queue_size entries
} VirtioVringAvail;

typedef struct {
    uint32_t id;
    uint32_t len;
} VirtioVringUsedElem;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    VirtioVringUsedElem ring[];  // Flexible array: queue_size entries
} VirtioVringUsed;

// ============================================================================
// VirtioTransport — represents one virtqueue
// ============================================================================

typedef struct {
    uintptr_t         mmio_base;      // MMIO register base for the device
    uint32_t          version;        // 1=legacy, 2=modern
    uint32_t          transport_idx;  // Index in the transport scan array
    uint32_t          device_id;      // Device type (blk=2, gpu=16, etc.)
    uint32_t          queue_sel;      // Which queue this transport represents
    uint64_t          requested_features;
    uint64_t          negotiated_features;

    // Virtqueue memory (single contiguous allocation)
    void*             vring_mem;
    size_t            vring_mem_size;
    int                vring_order;   // PMM order; allocation is physically contiguous

    // Pointers into vring_mem
    VirtioVringDesc*  desc;
    VirtioVringAvail* avail;
    VirtioVringUsed*  used;

    uint16_t          avail_idx;      // Next slot to fill (driver increments)
    uint16_t          used_idx;       // Last processed used entry
    uint32_t          queue_size;     // Actual queue size negotiated with device
    SpinLock          queue_lock;     // Serializes descriptors and queue indices
    int               failed;         // Reset/offline after an unrecoverable timeout
} VirtioTransport;

// ============================================================================
// MMIO Register Access (inline)
// ============================================================================

#if defined(NEVA_HOST_TEST)
uint32_t virtio_read(uintptr_t base, uint32_t offset);
void virtio_write(uintptr_t base, uint32_t offset, uint32_t val);
#else
static inline uint32_t virtio_read(uintptr_t base, uint32_t offset) {
    return *(volatile uint32_t*)(base + offset);
}

static inline void virtio_write(uintptr_t base, uint32_t offset, uint32_t val) {
    *(volatile uint32_t*)(base + offset) = val;
}
#endif

static inline void virtio_dma_barrier(void) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    __asm__ volatile("dmb ish" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

// ============================================================================
// Public API (implemented in virtio_mmio.c)
// ============================================================================

// Calculate virtqueue memory size for a given queue size.
size_t virtio_vring_mem_size(uint32_t num);

// Set up vring pointers into contiguous memory and zero it.
void virtio_vring_setup(void* vring_mem, uint32_t num,
                         VirtioVringDesc** out_desc,
                         VirtioVringAvail** out_avail,
                         VirtioVringUsed** out_used);

// Allocate/free an owned, page-aligned, physically contiguous DMA buffer.
// The returned PMM order must be retained for virtio_dma_free().
void* virtio_dma_alloc(size_t size, int* out_order);
void virtio_dma_free(void* buffer, int order);

// Scan virtio-mmio transports for the (skip_count+1)th device of the given type.
// Fills in vt->mmio_base, vt->version, vt->transport_idx, vt->device_id.
// Returns 0 on success, -1 if not found.
int virtio_scan(uint32_t target_device_id, int skip_count, VirtioTransport* vt);

// Perform device initialization: reset, acknowledge, negotiate features.
// driver_features: bitmask of feature bits the driver accepts.
// Does NOT set up queues or set DRIVER_OK.
// Returns 0 on success, -1 on failure.
int virtio_device_init(VirtioTransport* vt, uint32_t target_device_id,
                       uint64_t driver_features);

// Stop DMA and wait for the device to report reset. Returns -1 if reset does
// not complete within timeout_cycles. A successful reset marks vt offline.
int virtio_device_reset(VirtioTransport* vt, int timeout_cycles);

// Set up a single virtqueue at the given queue selector.
// Allocates vring memory, writes addresses to MMIO.
// Returns 0 on success, -1 on failure.
int virtio_setup_queue(VirtioTransport* vt, uint32_t queue_sel, uint32_t desired_size);

// Submit a descriptor chain to the avail ring and ring the doorbell.
// Caller must fill descriptor(s) before calling.
void virtio_submit(VirtioTransport* vt, uint16_t desc_idx);

// Poll the used ring for completion. Returns the descriptor index from
// the used ring, or -1 on timeout.
int virtio_poll_completion(VirtioTransport* vt, int timeout_cycles);

// Recover a single-queue device after timeout using its existing contiguous
// vring allocation. The caller must hold queue_lock. Returns the device to
// DRIVER_OK or leaves it failed/offline.
int virtio_recover_queue(VirtioTransport* vt);

// Set DRIVER_OK on the device, completing initialization.
void virtio_driver_ok(VirtioTransport* vt);

// Register an IRQ handler for a virtio transport using DTB-derived SPI base.
// Uses GIC SPI = spi_base + transport_idx.
// Returns 0 on success, -1 on failure.
int virtio_register_irq(VirtioTransport* vt, uint32_t spi_base,
                         void (*handler)(uint32_t intid, void* ctx), void* ctx);

// Acknowledge a virtio interrupt on the given transport.
// Call this from the IRQ handler after checking VIRTIO_MMIO_INTERRUPT_STATUS.
void virtio_ack_interrupt(VirtioTransport* vt);

// Check if a virtio interrupt is pending (used-ring notification).
// Returns non-zero if the interrupt is a used-buffer notification.
uint32_t virtio_interrupt_status(VirtioTransport* vt);
