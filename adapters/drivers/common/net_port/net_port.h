#pragma once

#include "device_service.h"
#include "logical_device.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#ifdef NEVA_HOST_TEST
typedef struct {
    NevaStatus status;
    uint64_t invocation;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t payload_length;
    uint32_t handle;
    uint32_t second_handle;
    uint32_t caller_pid;
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
} NevaServiceInvocation;
#else
#include "libneva.h"
#endif

// Hardware-agnostic NEVANET1 / NEVALDEV port server helper.
// Each network driver adapter implements NevaNetHwOps and delegates
// ring validation, capability checks, and RPC dispatch to this layer.

typedef struct {
    uint8_t mac[6];
    uint8_t link_up;
    uint8_t reserved0;
    uint32_t reset_generation;
    uint64_t capabilities;
} NevaNetHwInfo;

typedef struct {
    int (*query_info)(void* ctx, NevaNetHwInfo* out);
    int (*tx_frame)(void* ctx, const uint8_t* frame, uint32_t length);
    int (*rx_poll)(void* ctx, uint8_t* frame_buf, uint32_t max_len,
                   uint32_t* out_len);
    void (*service_irq)(void* ctx);
    int (*has_pending_irq)(void* ctx);
    void (*rx_notify)(void* ctx);
    void (*tx_notify)(void* ctx);
    void (*set_client_event)(void* ctx, uint32_t event_handle);
    void (*set_wake_event)(void* ctx, uint32_t event_handle);
} NevaNetHwOps;

typedef struct {
    uint32_t (*handle_dup)(void* ctx, uint32_t handle, uint32_t rights);
    void (*handle_close)(void* ctx, uint32_t handle);
    void* (*shm_map)(void* ctx, uint32_t handle);
    void (*shm_unmap)(void* ctx, uint32_t handle);
    void (*event_signal)(void* ctx, uint32_t handle, uint64_t count);
    void (*memory_barrier)(void* ctx);
    int (*shm_validate)(void* ctx, uint32_t handle, size_t required_bytes);
    void* ctx;
} NevaNetPortRuntime;

typedef struct {
    uint8_t active;
    uint32_t owner_pid;
    uint32_t ring_handle;
    uint32_t event_handle;
    uint32_t generation;
    uint32_t tx_consumer;
    uint32_t rx_producer;
    NevaPacketRingHeaderV1* ring;
} NevaNetClient;

typedef struct {
    const NevaNetHwOps* hw_ops;
    void* hw_ctx;
    NevaNetPortRuntime runtime;
    uint64_t logical_id;
    char logical_name[NEVA_LOGICAL_DEVICE_NAME_MAX];
    NevaNetClient client;
    uint32_t ring_generation;
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint64_t rejected_packets;
} NevaNetPort;

void neva_net_port_init(NevaNetPort* port, const NevaNetHwOps* hw_ops,
                        void* hw_ctx, uint64_t logical_id,
                        const char* logical_name,
                        const NevaNetPortRuntime* runtime);

NevaStatus neva_net_port_serve_call(NevaNetPort* port,
                                    const NevaServiceInvocation* call);
NevaStatus neva_net_port_process_tx(NevaNetPort* port);
void neva_net_port_process_rx(NevaNetPort* port);
void neva_net_port_close_client(NevaNetPort* port);

#ifndef NEVA_HOST_TEST
int neva_net_port_run_service(const NevaNetHwOps* hw_ops, void* hw_ctx,
                              const char* logical_name);
#endif
