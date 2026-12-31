#include "net_port.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
#include "libneva.h"
#endif

#define INITD_CONTROL_READY 1U

#ifndef NEVA_HOST_TEST
static uint32_t default_handle_dup(void* ctx, uint32_t handle, uint32_t rights) {
    (void)ctx;
    return sys_handle_dup(handle, rights);
}

static void default_handle_close(void* ctx, uint32_t handle) {
    (void)ctx;
    (void)sys_handle_close(handle);
}

static void* default_shm_map(void* ctx, uint32_t handle) {
    (void)ctx;
    return sys_shm_map(handle);
}

static void default_shm_unmap(void* ctx, uint32_t handle) {
    (void)ctx;
    (void)sys_shm_unmap(handle);
}

static void default_event_signal(void* ctx, uint32_t handle, uint64_t count) {
    (void)ctx;
    (void)sys_event_signal(handle, count);
}

static void default_memory_barrier(void* ctx) {
    (void)ctx;
    neva_memory_barrier();
}

#define NET_SHM_RPC_QUERY   1U
#define NET_SHM_INFO_MAGIC  0x314D4853U
#define NET_SHM_ABI_VERSION 1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t page_count;
    uint32_t flags;
    uint64_t byte_size;
    uint32_t rights;
    uint32_t reserved0;
} NetPortShmInfoV1;

_Static_assert(sizeof(NetPortShmInfoV1) == 32,
               "NetPortShmInfoV1 layout mismatch");
_Static_assert(offsetof(NetPortShmInfoV1, byte_size) == 16,
               "NetPortShmInfoV1 byte_size offset mismatch");
_Static_assert(offsetof(NetPortShmInfoV1, rights) == 24,
               "NetPortShmInfoV1 rights offset mismatch");

// Validate a client-supplied SHM handle BEFORE mapping it using SHM_RPC_QUERY
// so undersized or read-only handles are rejected without touching any mapping.
static int default_shm_validate(void* ctx, uint32_t handle,
                                size_t required_bytes) {
    (void)ctx;
    if (!handle || required_bytes == 0) return -1;
    NetPortShmInfoV1 info = { 0 };
    int64_t rc = (int64_t)sys_rpc5(
        handle, NET_SHM_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info), handle);
    NevaStatus status = (NevaStatus)rc;
    if (status != NEVA_STATUS_OK) return -1;
    uint32_t rw = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE;
    if (info.magic != NET_SHM_INFO_MAGIC
        || info.version != NET_SHM_ABI_VERSION
        || info.size != sizeof(info)
        || info.byte_size < required_bytes
        || (info.rights & rw) != rw) {
        return -1;
    }
    return 0;
}
#endif

static void net_barrier(const NevaNetPort* port) {
    if (port && port->runtime.memory_barrier) {
        port->runtime.memory_barrier(port->runtime.ctx);
    }
}

static void copy_logical_name(char dst[NEVA_LOGICAL_DEVICE_NAME_MAX],
                              const char* src) {
    size_t i = 0;
    if (src) {
        while (i + 1U < NEVA_LOGICAL_DEVICE_NAME_MAX && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    while (i < NEVA_LOGICAL_DEVICE_NAME_MAX) {
        dst[i++] = '\0';
    }
}

void neva_net_port_init(NevaNetPort* port, const NevaNetHwOps* hw_ops,
                        void* hw_ctx, uint64_t logical_id,
                        const char* logical_name,
                        const NevaNetPortRuntime* runtime) {
    if (!port) return;
    memset(port, 0, sizeof(*port));
    port->hw_ops = hw_ops;
    port->hw_ctx = hw_ctx;
    port->logical_id = logical_id;
    copy_logical_name(port->logical_name, logical_name);
    if (runtime) {
        port->runtime = *runtime;
    } else {
#ifndef NEVA_HOST_TEST
        port->runtime = (NevaNetPortRuntime){
            .handle_dup = default_handle_dup,
            .handle_close = default_handle_close,
            .shm_map = default_shm_map,
            .shm_unmap = default_shm_unmap,
            .event_signal = default_event_signal,
            .memory_barrier = default_memory_barrier,
            .shm_validate = default_shm_validate,
            .ctx = NULL,
        };
#endif
    }
}

static NevaPacketDescriptorV1* tx_descriptors(const NevaNetPort* port) {
    return (NevaPacketDescriptorV1*)((uint8_t*)port->client.ring
                                     + sizeof(*port->client.ring));
}

static NevaPacketDescriptorV1* rx_descriptors(const NevaNetPort* port) {
    return tx_descriptors(port) + NEVA_PACKET_RING_DEPTH;
}

static int ring_valid(const NevaNetPort* port) {
    const NevaPacketRingHeaderV1* ring = port->client.ring;
    if (!ring) return 0;
    uint32_t tx_prod = __atomic_load_n(&ring->tx_producer, __ATOMIC_ACQUIRE);
    uint32_t rx_cons = __atomic_load_n(&ring->rx_consumer, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&ring->magic, __ATOMIC_RELAXED) == NEVA_PACKET_RING_MAGIC
        && __atomic_load_n(&ring->version, __ATOMIC_RELAXED)
               == NEVA_DEVICE_SERVICE_ABI_VERSION
        && __atomic_load_n(&ring->header_size, __ATOMIC_RELAXED) == sizeof(*ring)
        && __atomic_load_n(&ring->descriptor_size, __ATOMIC_RELAXED)
               == sizeof(NevaPacketDescriptorV1)
        && __atomic_load_n(&ring->queue_depth, __ATOMIC_RELAXED)
               == NEVA_PACKET_RING_DEPTH
        && __atomic_load_n(&ring->generation, __ATOMIC_RELAXED)
               == port->client.generation
        && __atomic_load_n(&ring->flags, __ATOMIC_RELAXED) == 0
        && __atomic_load_n(&ring->reserved0, __ATOMIC_RELAXED) == 0
        && __atomic_load_n(&ring->reserved[0], __ATOMIC_RELAXED) == 0
        && __atomic_load_n(&ring->reserved[1], __ATOMIC_RELAXED) == 0
        && (tx_prod - port->client.tx_consumer) <= NEVA_PACKET_RING_DEPTH
        && (port->client.rx_producer - rx_cons) <= NEVA_PACKET_RING_DEPTH;
}

void neva_net_port_close_client(NevaNetPort* port) {
    if (!port) return;
    if (port->hw_ops && port->hw_ops->set_client_event) {
        port->hw_ops->set_client_event(port->hw_ctx, 0);
    }
    if (port->client.ring && port->runtime.shm_unmap) {
        port->runtime.shm_unmap(port->runtime.ctx, port->client.ring_handle);
    }
    if (port->client.ring_handle && port->runtime.handle_close) {
        port->runtime.handle_close(port->runtime.ctx, port->client.ring_handle);
    }
    if (port->client.event_handle && port->runtime.handle_close) {
        port->runtime.handle_close(port->runtime.ctx,
                                   port->client.event_handle);
    }
    port->client = (NevaNetClient){ 0 };
}

NevaStatus neva_net_port_process_tx(NevaNetPort* port) {
    if (!port || !port->hw_ops || !port->hw_ops->tx_frame
        || !port->client.active || !ring_valid(port)) {
        if (port) port->rejected_packets++;
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaPacketRingHeaderV1* ring = port->client.ring;
    NevaPacketDescriptorV1* descriptors = tx_descriptors(port);
    uint32_t producer = __atomic_load_n(&ring->tx_producer, __ATOMIC_ACQUIRE);
    uint32_t pending = producer - port->client.tx_consumer;
    if (pending > NEVA_PACKET_RING_DEPTH) {
        port->rejected_packets++;
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus status = NEVA_STATUS_OK;
    uint32_t sent = 0;
    for (uint32_t count = 0; count < pending; count++) {
        uint32_t slot = port->client.tx_consumer % NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1 snapshot = descriptors[slot];
        uint32_t expected = neva_packet_tx_data_offset(slot);
        int valid = snapshot.packet_id != 0
            && snapshot.length != 0
            && snapshot.length <= NEVA_PACKET_BYTES_MAX
            && snapshot.flags == NEVA_PACKET_FLAG_TX
            && snapshot.data_offset == expected
            && snapshot.reserved0 == 0
            && snapshot.reserved1 == 0;
        int result = valid
            ? port->hw_ops->tx_frame(port->hw_ctx, (uint8_t*)ring + expected,
                                     snapshot.length)
            : -1;
        descriptors[slot].status = result == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
        descriptors[slot].completion_generation++;
        if (result == 0) {
            port->tx_packets++;
            sent++;
        } else {
            port->rejected_packets++;
            status = NEVA_STATUS_INVALID_ARGUMENT;
        }
        port->client.tx_consumer++;
    }
    if (sent > 0 && port->hw_ops->tx_notify) {
        port->hw_ops->tx_notify(port->hw_ctx);
    }
    if (pending > 0) {
        net_barrier(port);
        __atomic_store_n(&ring->tx_consumer, port->client.tx_consumer,
                         __ATOMIC_RELEASE);
    }
    return status;
}

static __attribute__((noinline)) void net_port_drain_discard(NevaNetPort* port,
                                                             int* polled) {
    uint8_t discard_buf[NEVA_PACKET_BYTES_MAX];
    uint32_t length = 0;
    for (uint32_t count = 0; count < NEVA_PACKET_RING_DEPTH; count++) {
        if (port->hw_ops->rx_poll(port->hw_ctx, discard_buf,
                                  sizeof(discard_buf), &length) <= 0) {
            break;
        }
        *polled = 1;
        if (length != 0) port->rejected_packets++;
    }
}

void neva_net_port_process_rx(NevaNetPort* port) {
    if (!port || !port->hw_ops || !port->hw_ops->rx_poll) return;
    uint32_t length = 0;
    uint64_t delivered = 0;
    int polled = 0;
    int client_ready = port->client.active && ring_valid(port);
    if (client_ready) {
        NevaPacketRingHeaderV1* ring = port->client.ring;
        NevaPacketDescriptorV1* rx_desc = rx_descriptors(port);
        uint32_t rx_cons = __atomic_load_n(&ring->rx_consumer, __ATOMIC_ACQUIRE);
        for (uint32_t count = 0; count < NEVA_PACKET_RING_DEPTH; count++) {
            if (port->client.rx_producer - rx_cons >= NEVA_PACKET_RING_DEPTH) {
                rx_cons = __atomic_load_n(&ring->rx_consumer, __ATOMIC_ACQUIRE);
                if (port->client.rx_producer - rx_cons >= NEVA_PACKET_RING_DEPTH) {
                    break;
                }
            }
            uint32_t slot = port->client.rx_producer % NEVA_PACKET_RING_DEPTH;
            uint32_t offset = neva_packet_rx_data_offset(slot);
            uint8_t* dst = (uint8_t*)ring + offset;
            if (port->hw_ops->rx_poll(port->hw_ctx, dst, NEVA_PACKET_BYTES_MAX,
                                      &length) <= 0) {
                break;
            }
            polled = 1;
            if (length != 0 && length <= NEVA_PACKET_BYTES_MAX) {
                rx_desc[slot] = (NevaPacketDescriptorV1){
                    .packet_id = (uint32_t)(port->rx_packets + 1U),
                    .length = (uint16_t)length,
                    .flags = NEVA_PACKET_FLAG_RX,
                    .data_offset = offset,
                    .status = NEVA_STATUS_OK,
                    .completion_generation = rx_desc[slot].completion_generation
                        + 1U,
                };
                port->client.rx_producer++;
                port->rx_packets++;
                delivered++;
            } else if (length != 0) {
                port->rejected_packets++;
            }
        }
        if (delivered > 0) {
            net_barrier(port);
            __atomic_store_n(&ring->rx_producer, port->client.rx_producer,
                             __ATOMIC_RELEASE);
        }
    } else {
        net_port_drain_discard(port, &polled);
    }
    if (polled && port->hw_ops->rx_notify) {
        port->hw_ops->rx_notify(port->hw_ctx);
    }
    if (delivered > 0 && port->runtime.event_signal && port->client.active) {
        port->runtime.event_signal(port->runtime.ctx,
                                   port->client.event_handle, delivered);
    }
}

static int net_ranges_overlap(uintptr_t a_start, size_t a_len,
                              uintptr_t b_start, size_t b_len) {
    if (a_len == 0 || b_len == 0) return 0;
    if (a_start > UINTPTR_MAX - a_len || b_start > UINTPTR_MAX - b_len) {
        return 1;
    }
    return a_start < b_start + b_len && b_start < a_start + a_len;
}

static NevaStatus open_ring(NevaNetPort* port,
                            const NevaServiceInvocation* call,
                            const NevaNetHwInfo* hw_info) {
    if (!call || call->payload_length != sizeof(NevaPacketRingOpenV1)
        || !call->handle || !call->second_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!port->runtime.handle_dup || !port->runtime.shm_map) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    const NevaPacketRingOpenV1* open =
        (const NevaPacketRingOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_PACKET_RING_OPEN_MAGIC
        || open->version != NEVA_DEVICE_SERVICE_ABI_VERSION
        || open->size != sizeof(*open)
        || open->ring_handle == 0 || open->event_handle == 0
        || open->queue_depth != NEVA_PACKET_RING_DEPTH
        || open->maximum_packet_bytes != NEVA_PACKET_BYTES_MAX
        || open->expected_generation != hw_info->reset_generation
        || open->flags != 0 || open->reserved[0] != 0
        || open->reserved[1] != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    // Validate and map the replacement ring BEFORE tearing down any existing
    // active client session.
    if (port->runtime.shm_validate
        && port->runtime.shm_validate(port->runtime.ctx, call->handle,
                                      NEVA_PACKET_RING_BYTES) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t ring_handle = port->runtime.handle_dup(
        port->runtime.ctx, call->handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t event_handle = port->runtime.handle_dup(
        port->runtime.ctx, call->second_handle, HANDLE_RIGHT_WRITE);
    void* mapping = ring_handle
        ? port->runtime.shm_map(port->runtime.ctx, ring_handle) : NULL;
    if (!ring_handle || !event_handle || !mapping
        || mapping == (void*)(intptr_t)-1) {
        if (mapping && mapping != (void*)(intptr_t)-1
            && port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, ring_handle);
        }
        if (ring_handle && port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
        }
        if (event_handle && port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, event_handle);
        }
        return NEVA_STATUS_BAD_HANDLE;
    }
    int shm_bad = port->client.active && port->client.ring
        && net_ranges_overlap((uintptr_t)mapping, NEVA_PACKET_RING_BYTES,
                              (uintptr_t)port->client.ring,
                              NEVA_PACKET_RING_BYTES);
    if (shm_bad) {
        if (port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, ring_handle);
        }
        if (port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
            port->runtime.handle_close(port->runtime.ctx, event_handle);
        }
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    neva_net_port_close_client(port);
    port->ring_generation++;
    if (port->ring_generation == 0) port->ring_generation++;
    port->client = (NevaNetClient){
        .active = 1,
        .owner_pid = call->caller_pid,
        .ring_handle = ring_handle,
        .event_handle = event_handle,
        .generation = port->ring_generation,
        .tx_consumer = 0,
        .rx_producer = 0,
        .ring = (NevaPacketRingHeaderV1*)mapping,
    };
    memset(mapping, 0, NEVA_PACKET_RING_BYTES);
    *port->client.ring = (NevaPacketRingHeaderV1){
        .magic = NEVA_PACKET_RING_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .header_size = sizeof(NevaPacketRingHeaderV1),
        .descriptor_size = sizeof(NevaPacketDescriptorV1),
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .generation = port->client.generation,
        .driver_epoch = hw_info->reset_generation,
    };
    if (port->hw_ops && port->hw_ops->set_client_event) {
        port->hw_ops->set_client_event(port->hw_ctx,
                                       port->client.event_handle);
    }
    return NEVA_STATUS_OK;
}

NevaStatus neva_net_port_serve_call(NevaNetPort* port,
                                    const NevaServiceInvocation* call) {
    if (!port || !port->hw_ops || !port->hw_ops->query_info || !call) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->interface_id == NEVA_NET_DRIVER_INTERFACE_ID) {
        if (call->method == NET_DRIVER_RPC_KICK && call->payload_length == 0) {
            NevaStatus status = neva_net_port_process_tx(port);
            if (port->hw_ops->service_irq) {
                port->hw_ops->service_irq(port->hw_ctx);
            }
            neva_net_port_process_rx(port);
            return status;
        }
        if (call->method == NET_DRIVER_RPC_CLOSE && call->payload_length == 0) {
            neva_net_port_close_client(port);
            return NEVA_STATUS_OK;
        }
    }
    NevaNetHwInfo hw_info;
    if (port->hw_ops->query_info(port->hw_ctx, &hw_info) < 0) {
        return NEVA_STATUS_IO;
    }
    if (call->interface_id == NEVA_LOGICAL_DEVICE_INTERFACE_ID) {
        if (call->method == LDEV_RPC_QUERY
            && call->payload_length == sizeof(NevaLogicalDeviceInfoV1)) {
            NevaLogicalDeviceInfoV1* info =
                (NevaLogicalDeviceInfoV1*)(uintptr_t)call->arg0;
            *info = (NevaLogicalDeviceInfoV1){
                .magic = NEVA_LOGICAL_DEVICE_INFO_MAGIC,
                .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
                .size = sizeof(*info),
                .logical_id = port->logical_id,
                .interface_id = NEVA_NET_DRIVER_INTERFACE_ID,
                .capabilities = hw_info.capabilities,
                .device_class = NEVA_DEVICE_NETWORK,
                .state = NEVA_LDEV_STATE_ONLINE,
                .generation = hw_info.reset_generation,
            };
            memcpy(info->name, port->logical_name, sizeof(info->name));
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->interface_id != NEVA_NET_DRIVER_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->method == NET_DRIVER_RPC_QUERY
        && call->payload_length == sizeof(NevaNetDriverInfoV1)) {
        NevaNetDriverInfoV1* info =
            (NevaNetDriverInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaNetDriverInfoV1){
            .magic = NEVA_NET_DRIVER_INFO_MAGIC,
            .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
            .size = sizeof(*info),
            .generation = port->client.generation,
            .reset_generation = hw_info.reset_generation,
            .flags = NEVA_PACKET_FLAGS_MASK,
            .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
            .link_up = hw_info.link_up,
            .tx_packets = port->tx_packets,
            .rx_packets = port->rx_packets,
            .rejected_packets = port->rejected_packets,
        };
        memcpy(info->mac, hw_info.mac, sizeof(info->mac));
        return NEVA_STATUS_OK;
    }
    if (call->method == NET_DRIVER_RPC_OPEN_RING) {
        return open_ring(port, call, &hw_info);
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

#ifndef NEVA_HOST_TEST
static uint32_t net_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int net_notify_ready(void) {
    uint32_t control = net_startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!control) return 1;
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}

static uint32_t net_bind_port_with_event(uint32_t receive_event) {
    uint32_t port = net_startup_handle(
        "activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = net_startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    NevaServicePortInfoV1 info;
    if (!port || !domain
        || (NevaStatus)(int64_t)sys_rpc(
               port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = receive_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return (binding > 0 && binding <= UINT32_MAX) ? (uint32_t)binding
                                                  : NEVA_INVALID_HANDLE;
}

int neva_net_port_run_service(const NevaNetHwOps* hw_ops, void* hw_ctx,
                              const char* logical_name) {
    uint32_t wake_event = NEVA_INVALID_HANDLE;
    uint32_t binding = NEVA_INVALID_HANDLE;
    if (hw_ops && hw_ops->set_wake_event) {
        int64_t ev = sys_event_create(0, 1);
        if (ev > 0 && ev <= UINT32_MAX) {
            wake_event = (uint32_t)ev;
            binding = net_bind_port_with_event(wake_event);
            if (!binding) {
                (void)sys_handle_close(wake_event);
                wake_event = NEVA_INVALID_HANDLE;
            }
        }
    }
    if (!binding) binding = neva_activation_bind();
    if (!binding || !net_notify_ready()) return -1;
    if (wake_event && hw_ops && hw_ops->set_wake_event) {
        hw_ops->set_wake_event(hw_ctx, wake_event);
    }
    NevaNetPort port;
    neva_net_port_init(&port, hw_ops, hw_ctx, 1ULL, logical_name, NULL);
    uint32_t system_handle = wake_event ? NEVA_INVALID_HANDLE
                                        : net_startup_handle("system", 0);
    uint64_t counter_freq = system_handle
        ? sys_rpc(system_handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0) : 0;
    int need_rx_poll = 1;
    while (1) {
        int irq_pending = (hw_ops && hw_ops->has_pending_irq)
            ? hw_ops->has_pending_irq(hw_ctx)
            : (wake_event ? 1 : 0);
        if (need_rx_poll || !wake_event || irq_pending) {
            if (hw_ops->service_irq) hw_ops->service_irq(hw_ctx);
            neva_net_port_process_rx(&port);
            need_rx_poll = 0;
        }
        uint64_t deadline = NEVA_DEADLINE_INFINITE;
        if (!wake_event) {
            uint64_t now_ns = 0;
            if (system_handle) {
                if (counter_freq != 0) {
                    uint64_t ticks = sys_rpc(
                        system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
                    now_ns = (ticks / counter_freq) * 1000000000ULL
                        + ((ticks % counter_freq) * 1000000000ULL)
                              / counter_freq;
                } else {
                    now_ns = sys_rpc(system_handle, SYSTEM_RPC_UPTIME, 0, 0)
                        * 1000000ULL;
                }
            }
            deadline = now_ns + 10000000ULL;
        }
        NevaServiceInvocation call = sys_service_recv_or_wake(binding, deadline);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_CANCELLED) {
            need_rx_poll = 1;
            continue;
        }
        if (call.status != NEVA_STATUS_OK) return -1;
        NevaStatus status = neva_net_port_serve_call(&port, &call);
        if (call.interface_id == NEVA_NET_DRIVER_INTERFACE_ID
            && call.method == NET_DRIVER_RPC_OPEN_RING
            && status == NEVA_STATUS_OK) {
            need_rx_poll = 1;
        }
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, 0)
            != NEVA_STATUS_OK) {
            return -1;
        }
    }
}
#endif
