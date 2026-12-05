#include "block_port/block_port.h"
#include "ram_blk.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t ring_buf[4096];
    uint8_t data_buf[NEVA_BLOCK_PORT_DATA_BYTES];
    uint32_t minted_handle;
    uint32_t closed_handles;
    uint32_t unmapped_handles;
    int caller_alive;
} FakeBlockEnv;

static uint32_t fake_handle_dup(void* ctx, uint32_t handle, uint32_t rights) {
    (void)ctx;
    (void)rights;
    return handle ? handle + 100U : 0;
}

static void fake_handle_close(void* ctx, uint32_t handle) {
    FakeBlockEnv* env = (FakeBlockEnv*)ctx;
    (void)handle;
    env->closed_handles++;
}

static void* fake_shm_map(void* ctx, uint32_t handle) {
    FakeBlockEnv* env = (FakeBlockEnv*)ctx;
    if (handle == 110U) return env->ring_buf;
    if (handle == 111U) return env->data_buf;
    return NULL;
}

static void fake_shm_unmap(void* ctx, uint32_t handle) {
    FakeBlockEnv* env = (FakeBlockEnv*)ctx;
    (void)handle;
    env->unmapped_handles++;
}

static uint32_t fake_mint_queue_remote(void* ctx, uint32_t activation_port,
                                       uint64_t object_id, uint32_t methods) {
    FakeBlockEnv* env = (FakeBlockEnv*)ctx;
    (void)activation_port;
    (void)object_id;
    (void)methods;
    env->minted_handle = 55U;
    return env->minted_handle;
}

static int fake_process_alive(void* ctx, uint32_t system_handle, uint32_t pid) {
    FakeBlockEnv* env = (FakeBlockEnv*)ctx;
    (void)system_handle;
    (void)pid;
    return env->caller_alive;
}

static void fake_barrier(void* ctx) {
    (void)ctx;
}

static NevaServiceInvocation make_call(uint64_t interface_id, uint32_t method,
                                       uint64_t object_id, void* arg0,
                                       uint32_t payload_length,
                                       uint32_t h1, uint32_t h2) {
    return (NevaServiceInvocation){
        .status = NEVA_STATUS_OK,
        .method = method,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = interface_id,
        .object_id = object_id,
        .arg0 = (uint64_t)(uintptr_t)arg0,
        .payload_length = payload_length,
        .handle = h1,
        .second_handle = h2,
        .caller_pid = 77U,
    };
}

int main(void) {
    uint8_t disk[16U * 512U];
    memset(disk, 0, sizeof(disk));
    NevaRamBlk ram;
    assert(neva_ram_blk_init(&ram, disk, 0, 1ULL) < 0);
    assert(neva_ram_blk_init(&ram, disk, 513U, 1ULL) < 0);
    assert(neva_ram_blk_init(&ram, disk, sizeof(disk), 1ULL) == 0);

    FakeBlockEnv env = {.caller_alive = 1};
    NevaBlockPortRuntime runtime = {
        .handle_dup = fake_handle_dup,
        .handle_close = fake_handle_close,
        .shm_map = fake_shm_map,
        .shm_unmap = fake_shm_unmap,
        .mint_queue_remote = fake_mint_queue_remote,
        .process_alive = fake_process_alive,
        .memory_barrier = fake_barrier,
        .ctx = &env,
    };
    NevaBlockPort port;
    neva_block_port_init(&port, &g_neva_ram_blk_ops, &ram, 0x201ULL, "blk0",
                         90U, 91U, &runtime);

    uint32_t reply_handle = NEVA_INVALID_HANDLE;

    // 1. Query logical device info & block volume info.
    NevaLogicalDeviceInfoV1 ldev = {0};
    NevaServiceInvocation q_ldev = make_call(
        NEVA_LOGICAL_DEVICE_INTERFACE_ID, LDEV_RPC_QUERY, 1ULL, &ldev,
        sizeof(ldev), 0, 0);
    assert(neva_block_port_serve_call(&port, &q_ldev, &reply_handle)
           == NEVA_STATUS_OK);
    assert(ldev.device_class == NEVA_DEVICE_BLOCK);
    assert(ldev.interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID);
    assert((ldev.capabilities & NEVA_BLOCK_CAP_READ) != 0);
    assert(strcmp(ldev.name, "blk0") == 0);

    NevaBlockVolumeInfoV1 vinfo = {0};
    NevaServiceInvocation q_vol = make_call(
        NEVA_BLOCK_VOLUME_INTERFACE_ID, BLOCK_VOLUME_RPC_QUERY, 1ULL, &vinfo,
        sizeof(vinfo), 0, 0);
    assert(neva_block_port_serve_call(&port, &q_vol, &reply_handle)
           == NEVA_STATUS_OK);
    assert(vinfo.sector_count == 16ULL);
    assert(vinfo.logical_block_size == 512U);

    // 2. Open queue.
    NevaBlockQueueOpenV1 open_req = {
        .magic = NEVA_BLOCK_QUEUE_OPEN_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(open_req),
        .request_ring_handle = 10U,
        .data_region_handle = 11U,
        .queue_depth = 8U,
        .maximum_request_sectors = 4U,
    };
    NevaServiceInvocation open_call = make_call(
        NEVA_BLOCK_VOLUME_INTERFACE_ID, BLOCK_VOLUME_RPC_OPEN_QUEUE, 1ULL,
        &open_req, sizeof(open_req), 10U, 11U);
    assert(neva_block_port_serve_call(&port, &open_call, &reply_handle)
           == NEVA_STATUS_OK);
    assert(reply_handle == 55U);
    NevaBlockRingHeaderV1* ring = (NevaBlockRingHeaderV1*)env.ring_buf;
    assert(ring->magic == NEVA_BLOCK_RING_MAGIC);
    uint64_t queue_obj_id = port.queues[0].object_id;

    // 3. Query queue info.
    NevaBlockQueueInfoV1 qinfo = {0};
    NevaServiceInvocation q_queue = make_call(
        NEVA_BLOCK_QUEUE_INTERFACE_ID, BLOCK_QUEUE_RPC_QUERY, queue_obj_id,
        &qinfo, sizeof(qinfo), 0, 0);
    assert(neva_block_port_serve_call(&port, &q_queue, &reply_handle)
           == NEVA_STATUS_OK);
    assert(qinfo.queue_depth == 8U);

    // 4. Write 2 sectors with FUA, then read back.
    NevaBlockDescriptorV1* descs =
        (NevaBlockDescriptorV1*)(env.ring_buf + sizeof(*ring));
    for (uint32_t i = 0; i < 1024U; i++) {
        env.data_buf[i] = (uint8_t)(i ^ 0x5AU);
    }
    descs[0] = (NevaBlockDescriptorV1){
        .request_id = 1ULL,
        .opcode = NEVA_BLOCK_OP_WRITE,
        .flags = NEVA_BLOCK_REQUEST_FLAG_FUA,
        .start_sector = 2ULL,
        .sector_count = 2U,
        .data_offset = 0U,
        .data_length = 1024U,
    };
    descs[1] = (NevaBlockDescriptorV1){
        .request_id = 2ULL,
        .opcode = NEVA_BLOCK_OP_READ,
        .start_sector = 2ULL,
        .sector_count = 2U,
        .data_offset = 1024U,
        .data_length = 1024U,
    };
    ring->request_producer = 2U;
    NevaServiceInvocation kick = make_call(
        NEVA_BLOCK_QUEUE_INTERFACE_ID, BLOCK_QUEUE_RPC_KICK, queue_obj_id,
        NULL, 0, 0, 0);
    assert(neva_block_port_serve_call(&port, &kick, &reply_handle)
           == NEVA_STATUS_OK);
    assert(descs[0].status == NEVA_BLOCK_STATUS_OK);
    assert(descs[0].transferred_bytes == 1024U);
    assert(descs[1].status == NEVA_BLOCK_STATUS_OK);
    assert(memcmp(env.data_buf + 1024U, env.data_buf, 1024U) == 0);
    assert(memcmp(disk + 2U * 512U, env.data_buf, 1024U) == 0);

    // 5. Reject out-of-range, duplicate request_id, and overlapping data_offset.
    descs[2] = (NevaBlockDescriptorV1){
        .request_id = 3ULL,
        .opcode = NEVA_BLOCK_OP_READ,
        .start_sector = 16ULL,
        .sector_count = 1U,
        .data_offset = 0U,
        .data_length = 512U,
    };
    descs[3] = (NevaBlockDescriptorV1){
        .request_id = 4ULL,
        .opcode = NEVA_BLOCK_OP_READ,
        .start_sector = 0ULL,
        .sector_count = 1U,
        .data_offset = 2048U,
        .data_length = 512U,
    };
    descs[4] = (NevaBlockDescriptorV1){
        .request_id = 4ULL,
        .opcode = NEVA_BLOCK_OP_READ,
        .start_sector = 1ULL,
        .sector_count = 1U,
        .data_offset = 2048U,
        .data_length = 512U,
    };
    ring->request_producer = 5U;
    assert(neva_block_port_serve_call(&port, &kick, &reply_handle)
           == NEVA_STATUS_OK);
    assert(descs[2].status == NEVA_BLOCK_STATUS_INVALID);
    assert(descs[3].status == NEVA_BLOCK_STATUS_INVALID);
    assert(descs[4].status == NEVA_BLOCK_STATUS_INVALID);

    // 6. Flush & queue stats + dead caller reclamation.
    NevaBlockFlushV1 flush_req = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush_req),
        .expected_volume_generation = 1U,
    };
    NevaServiceInvocation flush_call = make_call(
        NEVA_BLOCK_VOLUME_INTERFACE_ID, BLOCK_VOLUME_RPC_FLUSH, 1ULL,
        &flush_req, sizeof(flush_req), 0, 0);
    assert(neva_block_port_serve_call(&port, &flush_call, &reply_handle)
           == NEVA_STATUS_OK);

    env.caller_alive = 0;
    NevaBlockQueueStatsV1 stats = {0};
    NevaServiceInvocation stats_call = make_call(
        NEVA_BLOCK_VOLUME_INTERFACE_ID, BLOCK_VOLUME_RPC_QUEUE_STATS, 1ULL,
        &stats, sizeof(stats), 0, 0);
    assert(neva_block_port_serve_call(&port, &stats_call, &reply_handle)
           == NEVA_STATUS_OK);
    assert(stats.reclaimed_queues == 1U);
    assert(stats.active_queues == 0U);
    assert(env.unmapped_handles == 2U);
    assert(env.closed_handles == 2U);

    printf("block-port host test PASS\n");
    return 0;
}
