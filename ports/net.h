//
// INetDevice — Network device interface for Neva OS
//
// Defines the contract for network device drivers. User processes interact
// with network devices through RPC on a capability handle (via sys_rpc).
//

#pragma once

#include "object.h"
#include <stdint.h>

// ============================================================================
// Virtio-Net Packet Header (10 bytes, prepended to every frame)
// ============================================================================

#define VIRTIO_NET_HDR_SIZE 10

typedef struct {
    uint8_t  flags;       // VIRTIO_NET_HDR_F_* flags
    uint8_t  gso_type;    // GSO type or VIRTIO_NET_HDR_GSO_NONE (0)
    uint16_t hdr_len;     // Header length for GSO
    uint16_t gso_size;    // GSO payload size
    uint16_t csum_start;  // Checksum start offset
    uint16_t csum_offset; // Checksum offset from csum_start
} VirtioNetHdr;

_Static_assert(sizeof(VirtioNetHdr) == 10, "VirtioNetHdr must be 10 bytes");

// ============================================================================
// INetDevice Interface
// ============================================================================

// RPC method numbers
typedef enum {
    NET_RPC_SEND       = 1,  // arg0=buf_ptr, arg1=buf_len
    NET_RPC_RECV       = 2,  // arg0=buf_ptr, arg1=buf_size
    NET_RPC_GET_MAC    = 3,  // arg0=mac_out_ptr (6 bytes)
    NET_RPC_GET_STATUS = 4,  // returns link status byte
} NetRpc;

typedef struct INetDevice INetDevice;

typedef struct {
    INevaObjectVTable base_vtable;

    // Send a raw Ethernet frame (header + payload, no virtio_net_hdr prefix)
    // Returns 0 on success, -1 on error
    int (*send)(INetDevice* self, const uint8_t* buf, uint32_t len);

    // Receive a raw Ethernet frame into buf (up to buf_size bytes)
    // Returns packet length, 0 if none available, -1 on error
    int (*recv)(INetDevice* self, uint8_t* buf, uint32_t buf_size);

    // Copy 6-byte MAC address into mac_out
    // Returns 0 on success
    int (*get_mac)(INetDevice* self, uint8_t* mac_out);

    // Get device status byte (bit 0 = link up)
    uint8_t (*get_status)(INetDevice* self);
} INetDeviceVTable;

struct INetDevice {
    NevaObject base;
};
