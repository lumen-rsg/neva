#include "libneva.h"

#include "block_service.h"

static inline void barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static uint32_t startup_volume(void) {
    NevaStartupHandleV1 record;
    if (neva_startup_find("volume", &record) != NEVA_STATUS_OK
        || record.object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int submit(uint32_t queue, NevaBlockRingHeaderV1* ring, uint8_t* data,
                  uint8_t opcode, uint64_t sector, uint8_t* bytes) {
    NevaBlockDescriptorV1* descriptors =
        (NevaBlockDescriptorV1*)((uint8_t*)ring + sizeof(*ring));
    uint32_t index = ring->request_producer % ring->queue_depth;
    if (opcode == NEVA_BLOCK_OP_WRITE) memcpy(data, bytes, 512);
    descriptors[index] = (NevaBlockDescriptorV1){
        .request_id = ring->request_producer + 1U,
        .opcode = opcode,
        .flags = opcode == NEVA_BLOCK_OP_WRITE
            ? NEVA_BLOCK_REQUEST_FLAG_FUA : 0,
        .status = NEVA_BLOCK_STATUS_CANCELLED,
        .start_sector = sector,
        .sector_count = 1,
        .data_length = 512,
    };
    barrier();
    ring->request_producer++;
    NevaServiceResult result = sys_service_call(
        queue, BLOCK_QUEUE_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    barrier();
    if (result.status != NEVA_STATUS_OK
        || ring->completion_producer == ring->completion_consumer
        || descriptors[index].status != NEVA_BLOCK_STATUS_OK
        || descriptors[index].transferred_bytes != 512) {
        return -1;
    }
    if (opcode == NEVA_BLOCK_OP_READ) memcpy(bytes, data, 512);
    ring->completion_consumer++;
    return 0;
}

static int submit_invalid(uint32_t queue, NevaBlockRingHeaderV1* ring,
                          uint64_t request_id, uint64_t sector) {
    NevaBlockDescriptorV1* descriptors =
        (NevaBlockDescriptorV1*)((uint8_t*)ring + sizeof(*ring));
    uint32_t index = ring->request_producer % ring->queue_depth;
    descriptors[index] = (NevaBlockDescriptorV1){
        .request_id = request_id,
        .opcode = NEVA_BLOCK_OP_READ,
        .status = NEVA_BLOCK_STATUS_CANCELLED,
        .start_sector = sector,
        .sector_count = 1,
        .data_length = 512,
    };
    barrier();
    ring->request_producer++;
    NevaServiceResult result = sys_service_call(
        queue, BLOCK_QUEUE_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    barrier();
    if (result.status != NEVA_STATUS_OK
        || descriptors[index].status != NEVA_BLOCK_STATUS_INVALID
        || descriptors[index].transferred_bytes != 0) {
        return -1;
    }
    ring->completion_consumer++;
    return 0;
}

void main(void) {
    uint32_t volume = startup_volume();
    NevaRemoteObjectInfoV2 remote_info;
    NevaBlockVolumeInfoV1 volume_info;
    if (!volume
        || (NevaStatus)(int64_t)sys_rpc(
               volume, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&remote_info, sizeof(remote_info))
               != NEVA_STATUS_OK
        || remote_info.object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || remote_info.interface_id != NEVA_BLOCK_VOLUME_INTERFACE_ID
        || remote_info.object_id != 1
        || sys_service_call(
               volume, BLOCK_VOLUME_RPC_QUERY,
               (uint64_t)(uintptr_t)&volume_info, 0, 0,
               sizeof(volume_info), NEVA_DEADLINE_INFINITE).status
               != NEVA_STATUS_OK
        || volume_info.magic != NEVA_BLOCK_VOLUME_MAGIC
        || volume_info.volume_id != remote_info.object_id
        || volume_info.sector_count == 0) {
        neva_println("B4_BLOCK_SERVICE: FAIL volume");
        sys_exit(1);
    }

    uint32_t ring_handle = sys_shm_create(4096);
    uint32_t data_handle = sys_shm_create(4096);
    NevaBlockRingHeaderV1* ring =
        (NevaBlockRingHeaderV1*)sys_shm_map(ring_handle);
    uint8_t* data = (uint8_t*)sys_shm_map(data_handle);
    uint32_t ring_transfer = sys_handle_dup(
        ring_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                         | HANDLE_RIGHT_TRANSFER);
    uint32_t data_transfer = sys_handle_dup(
        data_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                         | HANDLE_RIGHT_TRANSFER);
    NevaBlockQueueOpenV1 open = {
        .magic = NEVA_BLOCK_QUEUE_OPEN_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(open),
        .request_ring_handle = ring_transfer,
        .data_region_handle = data_transfer,
        .queue_depth = 8,
        .maximum_request_sectors = 8,
    };
    NevaServiceResult opened = sys_service_call_pair(
        volume, BLOCK_VOLUME_RPC_OPEN_QUEUE,
        (uint64_t)(uintptr_t)&open, 0, ring_transfer, data_transfer,
        sizeof(open), NEVA_DEADLINE_INFINITE);
    uint32_t queue = opened.handle;
    NevaRemoteObjectInfoV2 queue_remote;
    NevaBlockQueueInfoV1 queue_info;
    if (!ring_handle || !data_handle || !ring || ring == (void*)-1
        || !data || data == (void*)-1 || !ring_transfer || !data_transfer
        || opened.status != NEVA_STATUS_OK || !queue
        || (NevaStatus)(int64_t)sys_rpc(
               queue, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&queue_remote, sizeof(queue_remote))
               != NEVA_STATUS_OK
        || queue_remote.interface_id != NEVA_BLOCK_QUEUE_INTERFACE_ID
        || queue_remote.object_id < 2
        || sys_service_call(
               queue, BLOCK_QUEUE_RPC_QUERY,
               (uint64_t)(uintptr_t)&queue_info, 0, 0,
               sizeof(queue_info), NEVA_DEADLINE_INFINITE).status
               != NEVA_STATUS_OK
        || queue_info.magic != NEVA_BLOCK_QUEUE_INFO_MAGIC
        || queue_info.volume_id != volume_info.volume_id) {
        neva_println("B4_BLOCK_SERVICE: FAIL queue");
        sys_exit(1);
    }

    uint8_t original[512];
    uint8_t pattern[512];
    uint8_t observed[512];
    for (uint32_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t)(i ^ 0x5AU);
        observed[i] = 0;
    }
    uint64_t sector = volume_info.sector_count - 1U;
    NevaBlockFlushV1 flush = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush),
        .expected_volume_generation = volume_info.generation,
    };
    if (submit_invalid(queue, ring, 0, 0) < 0
        || submit_invalid(queue, ring, 0xB4U, volume_info.sector_count) < 0) {
        neva_println("B4_BLOCK_SERVICE: FAIL validation");
        sys_exit(1);
    }
    neva_println("B4_BLOCK_VALIDATION: fail-closed PASS");
    if (submit(queue, ring, data, NEVA_BLOCK_OP_READ, sector, original) < 0
        || submit(queue, ring, data, NEVA_BLOCK_OP_WRITE, sector, pattern) < 0
        || sys_service_call(
               volume, BLOCK_VOLUME_RPC_FLUSH,
               (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || submit(queue, ring, data, NEVA_BLOCK_OP_READ, sector, observed) < 0
        || memcmp(pattern, observed, sizeof(pattern)) != 0
        || submit(queue, ring, data, NEVA_BLOCK_OP_WRITE, sector, original) < 0
        || sys_service_call(
               volume, BLOCK_VOLUME_RPC_FLUSH,
               (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        neva_println("B4_BLOCK_SERVICE: FAIL I/O");
        sys_exit(1);
    }
    neva_println("B4_DURABLE_ORDER: write/flush/restore/flush PASS");
    if (sys_service_call(queue, BLOCK_QUEUE_RPC_CLOSE, 0, 0, 0, 0,
                            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        neva_println("B4_BLOCK_SERVICE: FAIL flush/close");
        sys_exit(1);
    }
    (void)sys_handle_close(queue);

    // Publish one final queue and exit without CLOSE. Blockd must discover the
    // dead authenticated caller and reclaim both mapped regions and charges.
    ring_transfer = sys_handle_dup(
        ring_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                         | HANDLE_RIGHT_TRANSFER);
    data_transfer = sys_handle_dup(
        data_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                         | HANDLE_RIGHT_TRANSFER);
    open.request_ring_handle = ring_transfer;
    open.data_region_handle = data_transfer;
    opened = sys_service_call_pair(
        volume, BLOCK_VOLUME_RPC_OPEN_QUEUE,
        (uint64_t)(uintptr_t)&open, 0, ring_transfer, data_transfer,
        sizeof(open), NEVA_DEADLINE_INFINITE);
    if (!ring_transfer || !data_transfer || opened.status != NEVA_STATUS_OK
        || !opened.handle) {
        neva_println("B4_BLOCK_SERVICE: FAIL orphan queue");
        sys_exit(1);
    }
    neva_println("B4_CALLER_QUEUE_ORPHANED: PASS");
    (void)sys_shm_unmap(ring_handle);
    (void)sys_shm_unmap(data_handle);
    neva_println("B4_BLOCK_SERVICE: volume/queue PASS");
    sys_exit(0);
}
