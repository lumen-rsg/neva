#include "net_port/net_port.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t ring_buf[NEVA_PACKET_RING_BYTES];
    uint8_t tx_frames[4][NEVA_PACKET_BYTES_MAX];
    uint32_t tx_lengths[4];
    uint32_t tx_count;
    uint8_t rx_frame[NEVA_PACKET_BYTES_MAX];
    uint32_t rx_len;
    int rx_pending;
    uint64_t event_signals;
    uint32_t closed_handles;
    uint32_t unmapped_handles;
} FakeNetEnv;

static uint32_t fake_handle_dup(void* ctx, uint32_t handle, uint32_t rights) {
    (void)ctx;
    (void)rights;
    return handle ? handle + 100U : 0;
}

static void fake_handle_close(void* ctx, uint32_t handle) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    (void)handle;
    env->closed_handles++;
}

static void* fake_shm_map(void* ctx, uint32_t handle) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    return handle == 110U ? env->ring_buf : NULL;
}

static void fake_shm_unmap(void* ctx, uint32_t handle) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    (void)handle;
    env->unmapped_handles++;
}

static void fake_event_signal(void* ctx, uint32_t handle, uint64_t count) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    (void)handle;
    env->event_signals += count;
}

static void fake_barrier(void* ctx) {
    (void)ctx;
}

static int fake_query_info(void* ctx, NevaNetHwInfo* out) {
    (void)ctx;
    *out = (NevaNetHwInfo){
        .mac = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56},
        .link_up = 1,
        .reset_generation = 7,
        .capabilities = NEVA_NET_CAPS_MASK,
    };
    return 0;
}

static int fake_tx_frame(void* ctx, const uint8_t* frame, uint32_t length) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    if (env->tx_count >= 4U || length > NEVA_PACKET_BYTES_MAX) return -1;
    memcpy(env->tx_frames[env->tx_count], frame, length);
    env->tx_lengths[env->tx_count] = length;
    env->tx_count++;
    return 0;
}

static int fake_rx_poll(void* ctx, uint8_t* frame_buf, uint32_t max_len,
                        uint32_t* out_len) {
    FakeNetEnv* env = (FakeNetEnv*)ctx;
    if (!env->rx_pending || env->rx_len > max_len) return 0;
    memcpy(frame_buf, env->rx_frame, env->rx_len);
    *out_len = env->rx_len;
    env->rx_pending = 0;
    return 1;
}

static const NevaNetHwOps g_fake_hw_ops = {
    .query_info = fake_query_info,
    .tx_frame = fake_tx_frame,
    .rx_poll = fake_rx_poll,
    .service_irq = NULL,
};

static NevaServiceInvocation make_call(uint64_t interface_id, uint32_t method,
                                       void* arg0, uint32_t payload_length,
                                       uint32_t h1, uint32_t h2) {
    return (NevaServiceInvocation){
        .status = NEVA_STATUS_OK,
        .method = method,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = interface_id,
        .object_id = 1ULL,
        .arg0 = (uint64_t)(uintptr_t)arg0,
        .payload_length = payload_length,
        .handle = h1,
        .second_handle = h2,
        .caller_pid = 42U,
    };
}

int main(void) {
    FakeNetEnv env = {0};
    NevaNetPortRuntime runtime = {
        .handle_dup = fake_handle_dup,
        .handle_close = fake_handle_close,
        .shm_map = fake_shm_map,
        .shm_unmap = fake_shm_unmap,
        .event_signal = fake_event_signal,
        .memory_barrier = fake_barrier,
        .ctx = &env,
    };
    NevaNetPort port;
    neva_net_port_init(&port, &g_fake_hw_ops, &env, 0x101ULL, "net0",
                       &runtime);

    // 1. Query logical device info.
    NevaLogicalDeviceInfoV1 ldev = {0};
    NevaServiceInvocation q_ldev = make_call(
        NEVA_LOGICAL_DEVICE_INTERFACE_ID, LDEV_RPC_QUERY, &ldev, sizeof(ldev),
        0, 0);
    assert(neva_net_port_serve_call(&port, &q_ldev) == NEVA_STATUS_OK);
    assert(ldev.magic == NEVA_LOGICAL_DEVICE_INFO_MAGIC);
    assert(ldev.device_class == NEVA_DEVICE_NETWORK);
    assert(ldev.interface_id == NEVA_NET_DRIVER_INTERFACE_ID);
    assert(ldev.capabilities == NEVA_NET_CAPS_MASK);
    assert(ldev.logical_id == 0x101ULL);
    assert(strcmp(ldev.name, "net0") == 0);

    // 2. Query driver info.
    NevaNetDriverInfoV1 info = {0};
    NevaServiceInvocation q_drv = make_call(
        NEVA_NET_DRIVER_INTERFACE_ID, NET_DRIVER_RPC_QUERY, &info,
        sizeof(info), 0, 0);
    assert(neva_net_port_serve_call(&port, &q_drv) == NEVA_STATUS_OK);
    assert(info.magic == NEVA_NET_DRIVER_INFO_MAGIC);
    assert(info.reset_generation == 7U);
    assert(info.link_up == 1U);
    assert(info.mac[0] == 0x52U && info.mac[5] == 0x56U);

    // 3. Reject invalid ring open, then accept valid ring open.
    NevaPacketRingOpenV1 open_req = {
        .magic = NEVA_PACKET_RING_OPEN_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .size = sizeof(open_req),
        .ring_handle = 10U,
        .event_handle = 11U,
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
        .expected_generation = 999U, // stale
    };
    NevaServiceInvocation bad_open = make_call(
        NEVA_NET_DRIVER_INTERFACE_ID, NET_DRIVER_RPC_OPEN_RING, &open_req,
        sizeof(open_req), 10U, 11U);
    assert(neva_net_port_serve_call(&port, &bad_open)
           == NEVA_STATUS_INVALID_ARGUMENT);

    open_req.expected_generation = 7U;
    NevaServiceInvocation good_open = make_call(
        NEVA_NET_DRIVER_INTERFACE_ID, NET_DRIVER_RPC_OPEN_RING, &open_req,
        sizeof(open_req), 10U, 11U);
    assert(neva_net_port_serve_call(&port, &good_open) == NEVA_STATUS_OK);
    NevaPacketRingHeaderV1* ring = (NevaPacketRingHeaderV1*)env.ring_buf;
    assert(ring->magic == NEVA_PACKET_RING_MAGIC);
    assert(ring->generation == 1U);

    // 4. Valid TX + invalid TX descriptor.
    NevaPacketDescriptorV1* tx_descs =
        (NevaPacketDescriptorV1*)(env.ring_buf + sizeof(*ring));
    const uint8_t pkt[] = {0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE};
    uint32_t off0 = neva_packet_tx_data_offset(0);
    memcpy(env.ring_buf + off0, pkt, sizeof(pkt));
    tx_descs[0] = (NevaPacketDescriptorV1){
        .packet_id = 1U,
        .length = sizeof(pkt),
        .flags = NEVA_PACKET_FLAG_TX,
        .data_offset = off0,
    };
    tx_descs[1] = (NevaPacketDescriptorV1){
        .packet_id = 2U,
        .length = 0U, // invalid
        .flags = NEVA_PACKET_FLAG_TX,
        .data_offset = neva_packet_tx_data_offset(1),
    };
    ring->tx_producer = 2U;
    NevaServiceInvocation kick = make_call(
        NEVA_NET_DRIVER_INTERFACE_ID, NET_DRIVER_RPC_KICK, NULL, 0, 0, 0);
    assert(neva_net_port_serve_call(&port, &kick)
           == NEVA_STATUS_INVALID_ARGUMENT);
    assert(ring->tx_consumer == 2U);
    assert(tx_descs[0].status == NEVA_STATUS_OK);
    assert(tx_descs[1].status == NEVA_STATUS_INVALID_ARGUMENT);
    assert(env.tx_count == 1U);
    assert(env.tx_lengths[0] == sizeof(pkt));
    assert(memcmp(env.tx_frames[0], pkt, sizeof(pkt)) == 0);
    assert(port.tx_packets == 1U);
    assert(port.rejected_packets == 1U);

    // 5. RX delivery + event signal.
    const uint8_t rx_pkt[] = {0x01, 0x02, 0x03, 0x04};
    memcpy(env.rx_frame, rx_pkt, sizeof(rx_pkt));
    env.rx_len = sizeof(rx_pkt);
    env.rx_pending = 1;
    neva_net_port_process_rx(&port);
    assert(ring->rx_producer == 1U);
    assert(env.event_signals == 1U);
    NevaPacketDescriptorV1* rx_descs = tx_descs + NEVA_PACKET_RING_DEPTH;
    assert(rx_descs[0].length == sizeof(rx_pkt));
    assert(memcmp(env.ring_buf + rx_descs[0].data_offset, rx_pkt,
                  sizeof(rx_pkt)) == 0);

    // 6. Close client cleans up mapping and handles.
    NevaServiceInvocation close_call = make_call(
        NEVA_NET_DRIVER_INTERFACE_ID, NET_DRIVER_RPC_CLOSE, NULL, 0, 0, 0);
    assert(neva_net_port_serve_call(&port, &close_call) == NEVA_STATUS_OK);
    assert(env.unmapped_handles == 1U);
    assert(env.closed_handles == 2U);

    printf("net-port host test PASS\n");
    return 0;
}
