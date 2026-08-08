//
// Virtio-Net Driver for Neva OS (QEMU virt, ARM64)
//
// Interrupt-driven driver for virtio-net (device_id=1).
// Two virtqueues:
//   - receiveq (queue 0): device -> driver (IRQ-driven)
//   - transmitq (queue 1): driver -> device (polling)
//
// Raw packet RPC interface via INetDevice.
//

#include "net.h"
#include "debug.h"
#include "virtio_mmio.h"
#include "nameserver.h"
#include "handle.h"
#include "irq.h"
#include "user_access.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// ============================================================================
// Driver Constants
// ============================================================================

#define VIRTIO_NET_QUEUE_SIZE      16
#define VIRTIO_NET_MAX_PKT_SIZE    1524  // 10-byte hdr + 1514 max Ethernet frame
#define VIRTIO_NET_ETH_MAX_MTU     1514
#define VIRTIO_NET_RX_RING_CAP     16    // kernel-side received packet ring

// SPI base for virtio interrupts
#define VIRTIO_NET_SPI_BASE        48

// ============================================================================
// Received Packet Ring Buffer
// ============================================================================

typedef struct {
    uint16_t len;     // packet length (Ethernet frame only, no virtio hdr)
    uint8_t  data[VIRTIO_NET_ETH_MAX_MTU];
} NetPktSlot;

// ============================================================================
// Driver State
// ============================================================================

typedef struct {
    INetDevice      interface;
    VirtioTransport rx_vt;      // receiveq (queue 0)
    VirtioTransport tx_vt;      // transmitq (queue 1)

    uint8_t         mac[6];     // MAC address from config space
    uint8_t         link_status;

    // Per-descriptor RX packet buffers (queue_size * VIRTIO_NET_MAX_PKT_SIZE)
    uint8_t*        rx_desc_bufs;

    // Virtio-net header for TX (reused, 12 bytes zeroed)
    VirtioNetHdr    tx_hdr;

    // Kernel-side ring of received packets
    NetPktSlot*     rx_ring;
    uint32_t        rx_ring_head;
    uint32_t        rx_ring_tail;
    uint32_t        rx_ring_count;
} VirtioNetDev;

// ============================================================================
// IRQ Handler (receiveq)
// ============================================================================

static void virtio_net_irq_handler(uint32_t intid, void* ctx) {
    (void)intid;
    VirtioNetDev* dev = (VirtioNetDev*)ctx;

    uint32_t istatus = virtio_interrupt_status(&dev->rx_vt);
    if (!(istatus & 1)) return;
    virtio_ack_interrupt(&dev->rx_vt);

    // Drain all completed RX descriptors from the used ring
    VirtioTransport* vt = &dev->rx_vt;
    while (vt->used_idx != vt->used->idx) {
        uint16_t slot = vt->used_idx % vt->queue_size;
        uint16_t desc_idx = (uint16_t)vt->used->ring[slot].id;
        uint32_t total_len = vt->used->ring[slot].len;

        // Packet = virtio_net_hdr (12 bytes) + Ethernet frame
        // Skip the header, copy only the Ethernet frame
        uint8_t* pkt = &dev->rx_desc_bufs[desc_idx * VIRTIO_NET_MAX_PKT_SIZE];
        uint32_t eth_len = 0;
        if (total_len > VIRTIO_NET_HDR_SIZE) {
            eth_len = total_len - VIRTIO_NET_HDR_SIZE;
            if (eth_len > VIRTIO_NET_ETH_MAX_MTU)
                eth_len = VIRTIO_NET_ETH_MAX_MTU;
        }

        // Store in kernel RX ring if space available
        if (eth_len > 0 && dev->rx_ring_count < VIRTIO_NET_RX_RING_CAP) {
            NetPktSlot* s = &dev->rx_ring[dev->rx_ring_tail];
            s->len = (uint16_t)eth_len;
            uint8_t* eth_data = pkt + VIRTIO_NET_HDR_SIZE;
            for (uint32_t i = 0; i < eth_len; i++)
                s->data[i] = eth_data[i];
            dev->rx_ring_tail = (dev->rx_ring_tail + 1) % VIRTIO_NET_RX_RING_CAP;
            dev->rx_ring_count++;
        }

        // Recycle descriptor: re-add to avail ring
        vt->desc[desc_idx].flags = VRING_DESC_F_WRITE;
        vt->desc[desc_idx].len = VIRTIO_NET_MAX_PKT_SIZE;
        vt->avail->ring[vt->avail_idx % vt->queue_size] = desc_idx;
        vt->avail_idx++;

        vt->used_idx++;
    }

    // Notify device that buffers are available again
    __asm__ volatile("dmb ish" ::: "memory");
    vt->avail->idx = vt->avail_idx;
    __asm__ volatile("dmb ish" ::: "memory");
    virtio_write(vt->mmio_base, VIRTIO_MMIO_QUEUE_NOTIFY, vt->queue_sel);
}

// ============================================================================
// INetDevice VTable Implementation
// ============================================================================

static int virtio_net_send(INetDevice* self, const uint8_t* buf, uint32_t len) {
    VirtioNetDev* dev = (VirtioNetDev*)self;
    VirtioTransport* vt = &dev->tx_vt;

    if (len == 0 || len > VIRTIO_NET_ETH_MAX_MTU) return -1;

    // Two-descriptor chain: [virtio_net_hdr] + [Ethernet frame]
    // Descriptor 0: virtio header (device-readable)
    dev->tx_hdr.flags = 0;
    dev->tx_hdr.gso_type = 0;
    dev->tx_hdr.hdr_len = 0;
    dev->tx_hdr.gso_size = 0;
    dev->tx_hdr.csum_start = 0;
    dev->tx_hdr.csum_offset = 0;

    vt->desc[0].addr = (uint64_t)(uintptr_t)&dev->tx_hdr;
    vt->desc[0].len = VIRTIO_NET_HDR_SIZE;
    vt->desc[0].flags = VRING_DESC_F_NEXT;
    vt->desc[0].next = 1;

    // Descriptor 1: Ethernet frame (device-readable)
    vt->desc[1].addr = (uint64_t)(uintptr_t)buf;
    vt->desc[1].len = len;
    vt->desc[1].flags = 0;  // end of chain
    vt->desc[1].next = 0;

    irq_disable();
    virtio_submit(vt, 0);
    int result = virtio_poll_completion(vt, 10000000);
    irq_enable();

    return (result >= 0) ? 0 : -1;
}

static int virtio_net_recv(INetDevice* self, uint8_t* buf, uint32_t buf_size) {
    VirtioNetDev* dev = (VirtioNetDev*)self;

    if (dev->rx_ring_count == 0) return 0;

    NetPktSlot* s = &dev->rx_ring[dev->rx_ring_head];
    uint16_t pkt_len = s->len;
    if (pkt_len > buf_size) pkt_len = (uint16_t)buf_size;

    for (uint32_t i = 0; i < pkt_len; i++)
        buf[i] = s->data[i];

    dev->rx_ring_head = (dev->rx_ring_head + 1) % VIRTIO_NET_RX_RING_CAP;
    dev->rx_ring_count--;

    return (int)pkt_len;
}

static int virtio_net_get_mac(INetDevice* self, uint8_t* mac_out) {
    VirtioNetDev* dev = (VirtioNetDev*)self;
    for (int i = 0; i < 6; i++) mac_out[i] = dev->mac[i];
    return 0;
}

static uint8_t virtio_net_get_status(INetDevice* self) {
    VirtioNetDev* dev = (VirtioNetDev*)self;
    return dev->link_status;
}

// RPC dispatch
static uint64_t virtio_net_rpc(NevaObject* self, const NevaMessage* msg) {
    VirtioNetDev* dev = (VirtioNetDev*)self;

    switch (msg->method) {
    case NET_RPC_SEND: {
        uint32_t len = (uint32_t)msg->arg1;
        uint8_t packet[VIRTIO_NET_ETH_MAX_MTU];
        if (len == 0 || len > sizeof(packet)
            || copy_from_rpc(msg, packet, (uintptr_t)msg->arg0, len) < 0) {
            return (uint64_t)-1;
        }
        return (uint64_t)virtio_net_send(&dev->interface, packet, len);
    }
    case NET_RPC_RECV: {
        uint32_t capacity = (uint32_t)msg->arg1;
        if (capacity == 0) return 0;
        if (capacity > VIRTIO_NET_ETH_MAX_MTU) capacity = VIRTIO_NET_ETH_MAX_MTU;
        if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, capacity, 1)) {
            return (uint64_t)-1;
        }

        uint8_t packet[VIRTIO_NET_ETH_MAX_MTU];
        int received = virtio_net_recv(&dev->interface, packet, capacity);
        if (received <= 0) return (uint64_t)received;
        if (copy_to_rpc(msg, (uintptr_t)msg->arg0, packet, (size_t)received) < 0) {
            return (uint64_t)-1;
        }
        return (uint64_t)received;
    }
    case NET_RPC_GET_MAC: {
        uint8_t mac[6];
        if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, sizeof(mac), 1)) {
            return (uint64_t)-1;
        }
        if (virtio_net_get_mac(&dev->interface, mac) < 0
            || copy_to_rpc(msg, (uintptr_t)msg->arg0, mac, sizeof(mac)) < 0) {
            return (uint64_t)-1;
        }
        return 0;
    }
    case NET_RPC_GET_STATUS:
        return (uint64_t)virtio_net_get_status(&dev->interface);
    }
    return (uint64_t)-1;
}

static const INetDeviceVTable virtio_net_vtable = {
    .base_vtable = {
        .rpc = virtio_net_rpc,
        .get_type = NULL,
        .destroy = NULL,
    },
    .send = virtio_net_send,
    .recv = virtio_net_recv,
    .get_mac = virtio_net_get_mac,
    .get_status = virtio_net_get_status,
};

// ============================================================================
// Initialization
// ============================================================================

INetDevice* virtio_net_init(void) {
    VirtioTransport base_vt;

    if (virtio_scan(VIRTIO_DEVICE_ID_NET, 0, &base_vt) < 0) {
        LOG_INFO0("virtio-net: no device found\n");
        return NULL;
    }

    LOG_INFO0("virtio-net: device found\n");

    // Negotiate MAC feature so we can read MAC from config space
    uint32_t features = VIRTIO_NET_F_MAC;
    if (virtio_device_init(&base_vt, VIRTIO_DEVICE_ID_NET, features) < 0) {
        LOG_ERROR0("virtio-net: device init failed\n");
        return NULL;
    }

    // Allocate device struct
    VirtioNetDev* dev = (VirtioNetDev*)kmalloc(sizeof(VirtioNetDev));
    if (!dev) return NULL;
    uint8_t* dp = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioNetDev); i++) dp[i] = 0;

    // Read MAC address from config space (6 bytes at offset 0)
    // Config space is at VIRTIO_MMIO_CONFIG, read as two 32-bit words
    uintptr_t base = base_vt.mmio_base;
    uint32_t mac_lo = virtio_read(base, VIRTIO_MMIO_CONFIG);
    uint32_t mac_hi = virtio_read(base, VIRTIO_MMIO_CONFIG + 4);
    dev->mac[0] = (uint8_t)(mac_lo & 0xFF);
    dev->mac[1] = (uint8_t)((mac_lo >> 8) & 0xFF);
    dev->mac[2] = (uint8_t)((mac_lo >> 16) & 0xFF);
    dev->mac[3] = (uint8_t)((mac_lo >> 24) & 0xFF);
    dev->mac[4] = (uint8_t)(mac_hi & 0xFF);
    dev->mac[5] = (uint8_t)((mac_hi >> 8) & 0xFF);

    // Read link status (byte 6 in config space, if VIRTIO_NET_F_STATUS negotiated)
    dev->link_status = (uint8_t)((mac_hi >> 16) & 0xFF);

    // Log MAC address
    LOG_INFO0("virtio-net: initialized\n");

    // Setup receiveq (queue 0)
    dev->rx_vt = base_vt;
    if (virtio_setup_queue(&dev->rx_vt, 0, VIRTIO_NET_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-net: receiveq setup failed\n");
        kfree(dev);
        return NULL;
    }

    // Setup transmitq (queue 1)
    dev->tx_vt = base_vt;
    if (virtio_setup_queue(&dev->tx_vt, 1, VIRTIO_NET_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-net: transmitq setup failed\n");
        kfree(dev);
        return NULL;
    }

    // Allocate per-descriptor RX packet buffers
    size_t rx_buf_total = (size_t)dev->rx_vt.queue_size * VIRTIO_NET_MAX_PKT_SIZE;
    dev->rx_desc_bufs = (uint8_t*)kmalloc(rx_buf_total);
    if (!dev->rx_desc_bufs) {
        kfree(dev);
        return NULL;
    }
    for (size_t i = 0; i < rx_buf_total; i++) dev->rx_desc_bufs[i] = 0;

    // Pre-populate ALL RX descriptors with writable buffers
    for (uint32_t i = 0; i < dev->rx_vt.queue_size; i++) {
        dev->rx_vt.desc[i].addr =
            (uint64_t)(uintptr_t)&dev->rx_desc_bufs[i * VIRTIO_NET_MAX_PKT_SIZE];
        dev->rx_vt.desc[i].len = VIRTIO_NET_MAX_PKT_SIZE;
        dev->rx_vt.desc[i].flags = VRING_DESC_F_WRITE;
        dev->rx_vt.desc[i].next = 0;
        dev->rx_vt.avail->ring[i] = (uint16_t)i;
    }
    dev->rx_vt.avail_idx = (uint16_t)dev->rx_vt.queue_size;
    __asm__ volatile("dmb ish" ::: "memory");
    dev->rx_vt.avail->idx = (uint16_t)dev->rx_vt.queue_size;
    __asm__ volatile("dmb ish" ::: "memory");

    // Allocate kernel-side received packet ring
    dev->rx_ring = (NetPktSlot*)kmalloc(sizeof(NetPktSlot) * VIRTIO_NET_RX_RING_CAP);
    if (!dev->rx_ring) {
        kfree(dev->rx_desc_bufs);
        kfree(dev);
        return NULL;
    }
    for (size_t i = 0; i < sizeof(NetPktSlot) * VIRTIO_NET_RX_RING_CAP; i++)
        ((uint8_t*)dev->rx_ring)[i] = 0;

    dev->rx_ring_head = 0;
    dev->rx_ring_tail = 0;
    dev->rx_ring_count = 0;

    // Register IRQ handler
    virtio_register_irq(&dev->rx_vt, VIRTIO_NET_SPI_BASE,
                         virtio_net_irq_handler, dev);

    // DRIVER_OK
    virtio_driver_ok(&dev->rx_vt);

    // Initialize object
    object_init_typed(&dev->interface.base,
                      (const INevaObjectVTable*)&virtio_net_vtable,
                      NEVA_OBJECT_NET);

    LOG_INFO0("virtio-net: initialized\n");
    return &dev->interface;
}
