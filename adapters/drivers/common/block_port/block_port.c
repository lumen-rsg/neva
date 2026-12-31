#include "block_port.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
#include "libneva.h"
#endif

#define INITD_CONTROL_READY 1U

typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
} BlockPortProcessInfo;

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

static uint32_t default_mint_queue_remote(void* ctx, uint32_t activation_port,
                                          uint64_t object_id, uint32_t methods) {
    (void)ctx;
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = 0,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = NEVA_BLOCK_QUEUE_INTERFACE_ID,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        activation_port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static int default_process_alive(void* ctx, uint32_t system_handle,
                                 uint32_t pid) {
    (void)ctx;
    if (!system_handle) return 1;
    NevaProcInfoSingleV1 single = { 0 };
    int64_t status = (int64_t)sys_rpc5(
        system_handle, SYSTEM_RPC_PROC_INFO_SINGLE,
        (uint64_t)(uintptr_t)&single, sizeof(single), pid);
    if (status == NEVA_STATUS_OK) return 1;
    if (status == NEVA_STATUS_NOT_FOUND) return 0;
    if (status == NEVA_STATUS_ACCESS_DENIED) return 1;
    BlockPortProcessInfo processes[64];
    int64_t count = (int64_t)sys_rpc(
        system_handle, SYSTEM_RPC_PROC_LIST,
        (uint64_t)(uintptr_t)processes, sizeof(processes));
    if (count < 0 || count > 64) return 1;
    for (int64_t i = 0; i < count; i++) {
        if (processes[i].pid == pid) return 1;
    }
    return 0;
}

static void default_memory_barrier(void* ctx) {
    (void)ctx;
    neva_memory_barrier();
}

#define BLOCK_SHM_RPC_QUERY   1U
#define BLOCK_SHM_INFO_MAGIC  0x314D4853U
#define BLOCK_SHM_ABI_VERSION 1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t page_count;
    uint32_t flags;
    uint64_t byte_size;
    uint32_t rights;
    uint32_t reserved0;
} BlockPortShmInfoV1;

_Static_assert(sizeof(BlockPortShmInfoV1) == 32,
               "BlockPortShmInfoV1 layout mismatch");
_Static_assert(offsetof(BlockPortShmInfoV1, byte_size) == 16,
               "BlockPortShmInfoV1 byte_size offset mismatch");
_Static_assert(offsetof(BlockPortShmInfoV1, rights) == 24,
               "BlockPortShmInfoV1 rights offset mismatch");

// Validate a client-supplied SHM handle BEFORE mapping it using SHM_RPC_QUERY
// so undersized or read-only handles are rejected without touching any mapping,
// and return the actual validated byte size so pipelined queues use the full
// client-provided data window.
static int default_shm_validate(void* ctx, uint32_t handle,
                                size_t required_bytes,
                                size_t* actual_bytes_out) {
    (void)ctx;
    if (!handle || required_bytes == 0) return -1;
    BlockPortShmInfoV1 info = { 0 };
    int64_t rc = (int64_t)sys_rpc5(
        handle, BLOCK_SHM_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info), handle);
    NevaStatus status = (NevaStatus)rc;
    if (status != NEVA_STATUS_OK) return -1;
    uint32_t rw = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE;
    if (info.magic != BLOCK_SHM_INFO_MAGIC
        || info.version != BLOCK_SHM_ABI_VERSION
        || info.size != sizeof(info)
        || info.byte_size < required_bytes
        || (info.byte_size & 4095ULL) != 0ULL
        || (info.rights & rw) != rw) {
        return -1;
    }
    if (actual_bytes_out) {
        *actual_bytes_out = info.byte_size > SIZE_MAX
            ? SIZE_MAX : (size_t)info.byte_size;
    }
    return 0;
}
#endif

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

void neva_block_port_init(NevaBlockPort* port, const NevaBlockHwOps* hw_ops,
                          void* hw_ctx, uint64_t logical_id,
                          const char* logical_name, uint32_t activation_port,
                          uint32_t system_handle,
                          const NevaBlockPortRuntime* runtime) {
    if (!port) return;
    memset(port, 0, sizeof(*port));
    port->hw_ops = hw_ops;
    port->hw_ctx = hw_ctx;
    port->logical_id = logical_id;
    copy_logical_name(port->logical_name, logical_name);
    port->activation_port = activation_port;
    port->system_handle = system_handle;
    port->next_queue_id = 16ULL;
    if (runtime) {
        port->runtime = *runtime;
    } else {
#ifndef NEVA_HOST_TEST
        port->runtime = (NevaBlockPortRuntime){
            .handle_dup = default_handle_dup,
            .handle_close = default_handle_close,
            .shm_map = default_shm_map,
            .shm_unmap = default_shm_unmap,
            .mint_queue_remote = default_mint_queue_remote,
            .process_alive = default_process_alive,
            .memory_barrier = default_memory_barrier,
            .shm_validate = default_shm_validate,
            .ctx = NULL,
        };
#endif
    }
}

static void close_client_queue(NevaBlockPort* port,
                               NevaBlockClientQueue* queue) {
    if (!port || !queue || !queue->active) return;
    if (queue->ring && port->runtime.shm_unmap) {
        port->runtime.shm_unmap(port->runtime.ctx, queue->ring_handle);
    }
    if (queue->ring_handle && port->runtime.handle_close) {
        port->runtime.handle_close(port->runtime.ctx, queue->ring_handle);
    }
    if (queue->data && port->runtime.shm_unmap) {
        port->runtime.shm_unmap(port->runtime.ctx, queue->data_handle);
    }
    if (queue->data_handle && port->runtime.handle_close) {
        port->runtime.handle_close(port->runtime.ctx, queue->data_handle);
    }
    *queue = (NevaBlockClientQueue){ 0 };
}

void neva_block_port_close_all(NevaBlockPort* port) {
    if (!port) return;
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        close_client_queue(port, &port->queues[i]);
    }
}

static void reclaim_dead_callers(NevaBlockPort* port) {
    if (!port->runtime.process_alive) return;
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        NevaBlockClientQueue* queue = &port->queues[i];
        if (!queue->active) continue;
        if (port->runtime.process_alive(port->runtime.ctx,
                                        port->system_handle,
                                        queue->owner_pid)) {
            continue;
        }
        close_client_queue(port, queue);
        port->reclaimed_queues++;
    }
}

static NevaBlockClientQueue* find_client_queue(NevaBlockPort* port,
                                               uint64_t object_id) {
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        if (port->queues[i].active && port->queues[i].object_id == object_id) {
            return &port->queues[i];
        }
    }
    return NULL;
}

static int volume_matches(const NevaBlockHwInfo* hw_info, uint64_t object_id) {
    if (!hw_info || hw_info->sector_count == 0) return 0;
    return object_id == hw_info->volume_id
        || (hw_info->volume_id == 1ULL && object_id == 1ULL);
}

static int descriptor_valid(const NevaBlockClientQueue* queue,
                            const NevaBlockDescriptorV1* descriptor) {
    if (!queue || !descriptor || descriptor->reserved0 != 0
        || descriptor->reserved1 != 0 || descriptor->reserved2 != 0
        || descriptor->request_id == 0
        || (descriptor->flags & ~NEVA_BLOCK_REQUEST_FLAGS_MASK) != 0) {
        return 0;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        return descriptor->flags == 0 && descriptor->sector_count == 0
            && descriptor->data_offset == 0 && descriptor->data_length == 0;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_DISCARD) {
        return descriptor->flags == 0
            && (queue->flags & NEVA_BLOCK_QUEUE_FLAG_READ_ONLY) == 0
            && descriptor->sector_count != 0
            && descriptor->sector_count <= queue->maximum_request_sectors
            && descriptor->start_sector < queue->sector_count
            && descriptor->sector_count
                   <= queue->sector_count - descriptor->start_sector
            && descriptor->data_offset == 0
            && descriptor->data_length == 0;
    }
    if (descriptor->opcode != NEVA_BLOCK_OP_READ
        && descriptor->opcode != NEVA_BLOCK_OP_WRITE) {
        return 0;
    }
    uint64_t byte_length = (uint64_t)descriptor->sector_count * 512U;
    return (descriptor->opcode == NEVA_BLOCK_OP_WRITE
            || descriptor->flags == 0)
        && (descriptor->opcode != NEVA_BLOCK_OP_WRITE
            || (queue->flags & NEVA_BLOCK_QUEUE_FLAG_READ_ONLY) == 0)
        && descriptor->sector_count != 0
        && descriptor->sector_count <= queue->maximum_request_sectors
        && descriptor->start_sector < queue->sector_count
        && descriptor->sector_count
               <= queue->sector_count - descriptor->start_sector
        && descriptor->data_length == byte_length
        && descriptor->data_offset <= queue->data_bytes
        && byte_length <= queue->data_bytes - descriptor->data_offset;
}

static void process_descriptor(NevaBlockPort* port,
                               NevaBlockClientQueue* queue,
                               const NevaBlockHwInfo* hw_info,
                               NevaBlockDescriptorV1* descriptor) {
    descriptor->transferred_bytes = 0;
    if (!descriptor_valid(queue, descriptor)) {
        descriptor->status = NEVA_BLOCK_STATUS_INVALID;
        return;
    }
    int flush_supported =
        (hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_FLUSH) != 0
        && port->hw_ops->flush != NULL;
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        descriptor->status = flush_supported
            && port->hw_ops->flush(port->hw_ctx) == 0
            ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        return;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_DISCARD) {
        if ((hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_DISCARD) == 0
            || !port->hw_ops->discard) {
            descriptor->status = NEVA_BLOCK_STATUS_IO;
            return;
        }
        descriptor->status = port->hw_ops->discard(
                port->hw_ctx, descriptor->start_sector,
                descriptor->sector_count) == 0
            ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        return;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_WRITE) {
        if ((!port->hw_ops->write_sectors && !port->hw_ops->write_sector)
            || (hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_WRITE) == 0) {
            descriptor->status = NEVA_BLOCK_STATUS_READ_ONLY;
            return;
        }
        const uint8_t* write_src = queue->data + descriptor->data_offset;
        if (port->hw_ops->write_sectors) {
            if (port->hw_ops->write_sectors(
                    port->hw_ctx, descriptor->start_sector,
                    descriptor->sector_count, write_src) < 0) {
                descriptor->status = NEVA_BLOCK_STATUS_IO;
                return;
            }
            descriptor->transferred_bytes = descriptor->data_length;
        } else {
            for (uint32_t sector = 0; sector < descriptor->sector_count;
                 sector++) {
                const uint8_t* src = write_src + sector * 512U;
                if (port->hw_ops->write_sector(
                        port->hw_ctx, descriptor->start_sector + sector, src)
                    < 0) {
                    descriptor->status = NEVA_BLOCK_STATUS_IO;
                    return;
                }
                descriptor->transferred_bytes += 512U;
            }
        }
        if ((descriptor->flags & NEVA_BLOCK_REQUEST_FLAG_FUA) != 0
            && (!flush_supported || port->hw_ops->flush(port->hw_ctx) < 0)) {
            descriptor->status = NEVA_BLOCK_STATUS_IO;
            return;
        }
        descriptor->status = NEVA_BLOCK_STATUS_OK;
        return;
    }
    if (!port->hw_ops->read_sectors && !port->hw_ops->read_sector) {
        descriptor->status = NEVA_BLOCK_STATUS_IO;
        return;
    }
    if (port->hw_ops->read_sectors) {
        if (port->hw_ops->read_sectors(
                port->hw_ctx, descriptor->start_sector,
                descriptor->sector_count,
                queue->data + descriptor->data_offset) < 0) {
            descriptor->status = NEVA_BLOCK_STATUS_IO;
            return;
        }
        descriptor->transferred_bytes = descriptor->data_length;
    } else {
        for (uint32_t sector = 0; sector < descriptor->sector_count; sector++) {
            uint8_t* dst = queue->data + descriptor->data_offset + sector * 512U;
            if (port->hw_ops->read_sector(
                    port->hw_ctx, descriptor->start_sector + sector, dst) < 0) {
                descriptor->status = NEVA_BLOCK_STATUS_IO;
                return;
            }
            descriptor->transferred_bytes += 512U;
        }
    }
    descriptor->status = NEVA_BLOCK_STATUS_OK;
}

static inline uint64_t read_u64_relaxed(const uint64_t* ptr) {
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
    return *(const volatile uint64_t*)ptr;
#else
    return __atomic_load_n(ptr, __ATOMIC_RELAXED);
#endif
}

static int descriptors_conflict(const NevaBlockDescriptorV1* first,
                                const NevaBlockDescriptorV1* second) {
    if (first->request_id != 0 && first->request_id == second->request_id) {
        return 1;
    }
    if (first->opcode == NEVA_BLOCK_OP_FLUSH
        || second->opcode == NEVA_BLOCK_OP_FLUSH
        || first->opcode == NEVA_BLOCK_OP_DISCARD
        || second->opcode == NEVA_BLOCK_OP_DISCARD) {
        return 0;
    }
    uint64_t first_end = (uint64_t)first->data_offset + first->data_length;
    uint64_t second_end = (uint64_t)second->data_offset + second->data_length;
    return first->data_offset < second_end && second->data_offset < first_end;
}

static NevaStatus kick_client_queue(NevaBlockPort* port,
                                    NevaBlockClientQueue* queue,
                                    const NevaBlockHwInfo* hw_info) {
    NevaBlockRingHeaderV1* ring = queue->ring;
    const uint32_t depth = queue->queue_depth;
    if (!ring || depth == 0 || depth > NEVA_BLOCK_QUEUE_DEPTH_MAX
        || __atomic_load_n(&ring->magic, __ATOMIC_RELAXED) != NEVA_BLOCK_RING_MAGIC
        || __atomic_load_n(&ring->version, __ATOMIC_RELAXED) != NEVA_BLOCK_ABI_VERSION
        || __atomic_load_n(&ring->header_size, __ATOMIC_RELAXED) != sizeof(*ring)
        || __atomic_load_n(&ring->descriptor_size, __ATOMIC_RELAXED)
               != sizeof(NevaBlockDescriptorV1)
        || __atomic_load_n(&ring->queue_depth, __ATOMIC_RELAXED) != depth
        || __atomic_load_n(&ring->flags, __ATOMIC_RELAXED) != 0
        || __atomic_load_n(&ring->reserved0, __ATOMIC_RELAXED) != 0
        || read_u64_relaxed(&ring->reserved[0]) != 0
        || read_u64_relaxed(&ring->reserved[1]) != 0
        || __atomic_load_n(&ring->queue_generation, __ATOMIC_RELAXED)
               != queue->generation
        || read_u64_relaxed(&ring->volume_id)
               != queue->volume_id) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t producer = __atomic_load_n(&ring->request_producer, __ATOMIC_ACQUIRE);
    uint32_t comp_consumer = __atomic_load_n(&ring->completion_consumer,
                                             __ATOMIC_ACQUIRE);
    uint32_t base = queue->request_consumer;
    uint32_t pending = producer - base;
    if (pending > depth
        || queue->completion_producer - comp_consumer > depth) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (pending == 0U) {
        return NEVA_STATUS_OK;
    }
    NevaBlockDescriptorV1* descriptors =
        (NevaBlockDescriptorV1*)((uint8_t*)ring + sizeof(*ring));
    NevaBlockDescriptorV1 snapshots[NEVA_BLOCK_QUEUE_DEPTH_MAX];
    for (uint32_t i = 0; i < pending; i++) {
        snapshots[i] = descriptors[(base + i) % depth];
    }
    uint8_t conflict_mask[NEVA_BLOCK_QUEUE_DEPTH_MAX] = { 0 };
    if (pending > 1U) {
        for (uint32_t i = 0; i < pending; i++) {
            for (uint32_t j = i + 1U; j < pending; j++) {
                if (descriptors_conflict(&snapshots[i], &snapshots[j])) {
                    conflict_mask[i] = 1U;
                    conflict_mask[j] = 1U;
                }
            }
        }
    }

    if (port->hw_ops->submit_batch && pending > 1U) {
        NevaBlockBatchItem batch[NEVA_BLOCK_QUEUE_DEPTH_MAX];
        uint32_t batch_map[NEVA_BLOCK_QUEUE_DEPTH_MAX];
        uint32_t batch_count = 0;
        for (uint32_t i = 0; i < pending; i++) {
            snapshots[i].transferred_bytes = 0;
            if (conflict_mask[i] || !descriptor_valid(queue, &snapshots[i])) {
                snapshots[i].status = NEVA_BLOCK_STATUS_INVALID;
                continue;
            }
            if (snapshots[i].opcode == NEVA_BLOCK_OP_WRITE
                && (hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_WRITE) == 0) {
                snapshots[i].status = NEVA_BLOCK_STATUS_READ_ONLY;
                continue;
            }
            if (snapshots[i].opcode == NEVA_BLOCK_OP_FLUSH
                && (hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_FLUSH) == 0) {
                snapshots[i].status = NEVA_BLOCK_STATUS_IO;
                continue;
            }
            if (snapshots[i].opcode == NEVA_BLOCK_OP_DISCARD
                && (hw_info->volume_flags & NEVA_BLOCK_VOLUME_FLAG_DISCARD) == 0) {
                snapshots[i].status = NEVA_BLOCK_STATUS_IO;
                continue;
            }
            batch[batch_count] = (NevaBlockBatchItem){
                .opcode = snapshots[i].opcode,
                .flags = snapshots[i].flags,
                .start_sector = snapshots[i].start_sector,
                .sector_count = snapshots[i].sector_count,
                .data = (snapshots[i].opcode == NEVA_BLOCK_OP_READ
                         || snapshots[i].opcode == NEVA_BLOCK_OP_WRITE)
                    ? (queue->data + snapshots[i].data_offset) : NULL,
                .data_length = snapshots[i].data_length,
                .status = NEVA_BLOCK_STATUS_IO,
                .transferred_bytes = 0,
            };
            batch_map[batch_count++] = i;
        }
        if (batch_count > 0) {
            (void)port->hw_ops->submit_batch(port->hw_ctx, batch, batch_count);
            for (uint32_t b = 0; b < batch_count; b++) {
                uint32_t idx = batch_map[b];
                snapshots[idx].status = batch[b].status;
                snapshots[idx].transferred_bytes = batch[b].transferred_bytes;
            }
        }
        for (uint32_t i = 0; i < pending; i++) {
            uint32_t index = (base + i) % depth;
            descriptors[index].status = snapshots[i].status;
            descriptors[index].transferred_bytes = snapshots[i].transferred_bytes;
            descriptors[index].completion_generation++;
            queue->request_consumer++;
            queue->completion_producer++;
        }
        __atomic_store_n(&ring->request_consumer, queue->request_consumer,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&ring->completion_producer, queue->completion_producer,
                         __ATOMIC_RELEASE);
        return NEVA_STATUS_OK;
    }

    for (uint32_t i = 0; i < pending; i++) {
        if (conflict_mask[i]) {
            snapshots[i].status = NEVA_BLOCK_STATUS_INVALID;
            snapshots[i].transferred_bytes = 0;
        } else {
            process_descriptor(port, queue, hw_info, &snapshots[i]);
        }
        uint32_t index = (base + i) % depth;
        descriptors[index].status = snapshots[i].status;
        descriptors[index].transferred_bytes = snapshots[i].transferred_bytes;
        descriptors[index].completion_generation++;
        queue->request_consumer++;
        queue->completion_producer++;
    }
    __atomic_store_n(&ring->request_consumer, queue->request_consumer,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&ring->completion_producer, queue->completion_producer,
                     __ATOMIC_RELEASE);
    return NEVA_STATUS_OK;
}

static int ranges_overlap(uintptr_t a_start, size_t a_len,
                          uintptr_t b_start, size_t b_len) {
    if (a_len == 0 || b_len == 0) return 0;
    if (a_start > UINTPTR_MAX - a_len || b_start > UINTPTR_MAX - b_len) {
        return 1;
    }
    return a_start < b_start + b_len && b_start < a_start + a_len;
}

static int mapping_overlaps_active_queues(const NevaBlockPort* port,
                                          const void* mapping, size_t len) {
    uintptr_t start = (uintptr_t)mapping;
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        const NevaBlockClientQueue* q = &port->queues[i];
        if (!q->active) continue;
        size_t q_ring_bytes = q->mapped_ring_bytes ? q->mapped_ring_bytes : 4096U;
        size_t q_data_bytes = q->mapped_data_bytes ? q->mapped_data_bytes
                                                   : (size_t)q->data_bytes;
        if (ranges_overlap(start, len, (uintptr_t)q->ring, q_ring_bytes)
            || ranges_overlap(start, len, (uintptr_t)q->data, q_data_bytes)) {
            return 1;
        }
    }
    return 0;
}

static NevaStatus serve_volume_open_queue(NevaBlockPort* port,
                                          const NevaBlockHwInfo* hw_info,
                                          const NevaServiceInvocation* call,
                                          uint32_t* reply_handle) {
    if (!call || !reply_handle
        || call->payload_length != sizeof(NevaBlockQueueOpenV1)
        || call->handle == NEVA_INVALID_HANDLE
        || call->second_handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!port->runtime.handle_dup || !port->runtime.shm_map
        || !port->runtime.mint_queue_remote) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    const NevaBlockQueueOpenV1* open =
        (const NevaBlockQueueOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_BLOCK_QUEUE_OPEN_MAGIC
        || open->version != NEVA_BLOCK_ABI_VERSION
        || open->size != sizeof(*open)
        || open->request_ring_handle == 0 || open->data_region_handle == 0
        || open->request_ring_handle == open->data_region_handle
        || open->queue_depth == 0
        || open->queue_depth > NEVA_BLOCK_QUEUE_DEPTH_MAX
        || open->maximum_request_sectors == 0
        || open->maximum_request_sectors > NEVA_BLOCK_PORT_SECTORS_MAX
        || (open->flags & ~NEVA_BLOCK_QUEUE_FLAGS_MASK) != 0
        || open->reserved0 != 0 || open->reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t req_bytes = open->maximum_request_sectors * 512U;
    uint32_t min_data_bytes = (req_bytes + 4095U) & ~4095U;
    if (min_data_bytes < NEVA_BLOCK_PORT_DATA_BYTES) {
        min_data_bytes = NEVA_BLOCK_PORT_DATA_BYTES;
    }
    if (min_data_bytes > NEVA_BLOCK_PORT_DATA_BYTES_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    // Check slot availability without tearing down existing active queues until
    // the replacement handles, mappings, sizes, and remote are fully validated.
    int has_slot = 0;
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        if (!port->queues[i].active
            || port->queues[i].volume_id == hw_info->volume_id) {
            has_slot = 1;
            break;
        }
    }
    if (!has_slot) return NEVA_STATUS_LIMIT_REACHED;

    uint32_t data_bytes = min_data_bytes;
    size_t mapped_ring_bytes = 4096U;
    size_t mapped_data_bytes = min_data_bytes;
    if (port->runtime.shm_validate) {
        size_t actual_ring_bytes = 0;
        size_t actual_data_bytes = 0;
        if (port->runtime.shm_validate(port->runtime.ctx, call->handle,
                                       4096U, &actual_ring_bytes) < 0
            || port->runtime.shm_validate(port->runtime.ctx,
                                          call->second_handle,
                                          min_data_bytes,
                                          &actual_data_bytes) < 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (actual_ring_bytes >= 4096U) {
            mapped_ring_bytes = actual_ring_bytes;
        }
        if (actual_data_bytes >= min_data_bytes) {
            mapped_data_bytes = actual_data_bytes;
            if (actual_data_bytes > NEVA_BLOCK_PORT_DATA_BYTES_MAX) {
                data_bytes = NEVA_BLOCK_PORT_DATA_BYTES_MAX;
            } else {
                data_bytes = (uint32_t)actual_data_bytes;
            }
        }
    }

    uint32_t ring_handle = port->runtime.handle_dup(
        port->runtime.ctx, call->handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t data_handle = port->runtime.handle_dup(
        port->runtime.ctx, call->second_handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    if (!ring_handle || !data_handle) {
        if (ring_handle && port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
        }
        if (data_handle && port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, data_handle);
        }
        return NEVA_STATUS_NO_MEMORY;
    }
    void* ring_mapping = port->runtime.shm_map(port->runtime.ctx, ring_handle);
    void* data_mapping = port->runtime.shm_map(port->runtime.ctx, data_handle);
    if (!ring_mapping || ring_mapping == (void*)(intptr_t)-1
        || !data_mapping || data_mapping == (void*)(intptr_t)-1) {
        if (ring_mapping && ring_mapping != (void*)(intptr_t)-1
            && port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, ring_handle);
        }
        if (data_mapping && data_mapping != (void*)(intptr_t)-1
            && port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, data_handle);
        }
        if (port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
            port->runtime.handle_close(port->runtime.ctx, data_handle);
        }
        return NEVA_STATUS_BAD_HANDLE;
    }
    int shm_bad = ranges_overlap((uintptr_t)ring_mapping, mapped_ring_bytes,
                                 (uintptr_t)data_mapping, mapped_data_bytes)
        || mapping_overlaps_active_queues(port, ring_mapping, mapped_ring_bytes)
        || mapping_overlaps_active_queues(port, data_mapping, mapped_data_bytes);
    if (shm_bad) {
        if (port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, ring_handle);
            port->runtime.shm_unmap(port->runtime.ctx, data_handle);
        }
        if (port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
            port->runtime.handle_close(port->runtime.ctx, data_handle);
        }
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t object_id = port->next_queue_id++;
    uint32_t methods = (1U << (BLOCK_QUEUE_RPC_QUERY - 1U))
        | (1U << (BLOCK_QUEUE_RPC_KICK - 1U))
        | (1U << (BLOCK_QUEUE_RPC_CLOSE - 1U));
    uint32_t remote = port->runtime.mint_queue_remote(
        port->runtime.ctx, port->activation_port, object_id, methods);
    if (!remote) {
        if (port->runtime.shm_unmap) {
            port->runtime.shm_unmap(port->runtime.ctx, ring_handle);
            port->runtime.shm_unmap(port->runtime.ctx, data_handle);
        }
        if (port->runtime.handle_close) {
            port->runtime.handle_close(port->runtime.ctx, ring_handle);
            port->runtime.handle_close(port->runtime.ctx, data_handle);
        }
        return NEVA_STATUS_NO_MEMORY;
    }
    // New queue validated and minted: now safely retire prior queues for this
    // volume and commit the new queue slot.
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        if (port->queues[i].active
            && port->queues[i].volume_id == hw_info->volume_id) {
            close_client_queue(port, &port->queues[i]);
        }
    }
    NevaBlockClientQueue* queue = NULL;
    for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
        if (!port->queues[i].active) {
            queue = &port->queues[i];
            break;
        }
    }
    *queue = (NevaBlockClientQueue){
        .active = 1,
        .ring_handle = ring_handle,
        .data_handle = data_handle,
        .generation = (uint32_t)object_id,
        .volume_generation = hw_info->reset_generation,
        .flags = open->flags,
        .queue_depth = open->queue_depth,
        .request_consumer = 0,
        .completion_producer = 0,
        .maximum_request_sectors = open->maximum_request_sectors,
        .data_bytes = data_bytes,
        .mapped_ring_bytes = mapped_ring_bytes,
        .mapped_data_bytes = mapped_data_bytes,
        .object_id = object_id,
        .volume_id = hw_info->volume_id,
        .owner_pid = call->caller_pid,
        .sector_count = hw_info->sector_count,
        .ring = (NevaBlockRingHeaderV1*)ring_mapping,
        .data = (uint8_t*)data_mapping,
    };
    memset(ring_mapping, 0, 4096U);
    *queue->ring = (NevaBlockRingHeaderV1){
        .magic = NEVA_BLOCK_RING_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .header_size = sizeof(NevaBlockRingHeaderV1),
        .descriptor_size = sizeof(NevaBlockDescriptorV1),
        .queue_depth = open->queue_depth,
        .queue_generation = queue->generation,
        .volume_id = hw_info->volume_id,
    };
    *reply_handle = remote;
    return NEVA_STATUS_OK;
}

NevaStatus neva_block_port_serve_call(NevaBlockPort* port,
                                      const NevaServiceInvocation* call,
                                      uint32_t* reply_handle) {
    if (!port || !port->hw_ops || !port->hw_ops->query_info || !call
        || !reply_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *reply_handle = NEVA_INVALID_HANDLE;
    if (call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    NevaBlockHwInfo hw_info;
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
                .interface_id = NEVA_BLOCK_VOLUME_INTERFACE_ID,
                .capabilities = hw_info.capabilities,
                .device_class = NEVA_DEVICE_BLOCK,
                .state = NEVA_LDEV_STATE_ONLINE,
                .generation = hw_info.reset_generation,
            };
            memcpy(info->name, port->logical_name, sizeof(info->name));
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID) {
        if (!volume_matches(&hw_info, call->object_id)) {
            return NEVA_STATUS_STALE;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUERY
            && call->payload_length == sizeof(NevaBlockVolumeInfoV1)) {
            NevaBlockVolumeInfoV1* info =
                (NevaBlockVolumeInfoV1*)(uintptr_t)call->arg0;
            *info = (NevaBlockVolumeInfoV1){
                .magic = NEVA_BLOCK_VOLUME_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*info),
                .volume_id = hw_info.volume_id,
                .generation = hw_info.reset_generation,
                .flags = hw_info.volume_flags,
                .logical_block_size = hw_info.logical_block_size,
                .physical_block_size = hw_info.physical_block_size,
                .sector_count = hw_info.sector_count,
                .maximum_request_sectors = NEVA_BLOCK_PORT_SECTORS_MAX,
                .maximum_queue_depth = NEVA_BLOCK_QUEUE_DEPTH_MAX,
            };
            return NEVA_STATUS_OK;
        }
        if (call->method == BLOCK_VOLUME_RPC_OPEN_QUEUE) {
            return serve_volume_open_queue(port, &hw_info, call, reply_handle);
        }
        if (call->method == BLOCK_VOLUME_RPC_FLUSH
            && call->payload_length == sizeof(NevaBlockFlushV1)) {
            const NevaBlockFlushV1* flush =
                (const NevaBlockFlushV1*)(uintptr_t)call->arg0;
            if (flush->magic != NEVA_BLOCK_FLUSH_MAGIC
                || flush->version != NEVA_BLOCK_ABI_VERSION
                || flush->size != sizeof(*flush)
                || flush->expected_volume_generation
                       != hw_info.reset_generation
                || flush->flags != 0 || flush->reserved != 0) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            if ((hw_info.volume_flags & NEVA_BLOCK_VOLUME_FLAG_FLUSH) == 0
                || !port->hw_ops->flush) {
                return NEVA_STATUS_IO;
            }
            return port->hw_ops->flush(port->hw_ctx) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        if (call->method == BLOCK_VOLUME_RPC_DISCARD
            && call->payload_length == sizeof(NevaBlockDiscardV1)) {
            const NevaBlockDiscardV1* discard =
                (const NevaBlockDiscardV1*)(uintptr_t)call->arg0;
            if (discard->magic != NEVA_BLOCK_DISCARD_MAGIC
                || discard->version != NEVA_BLOCK_ABI_VERSION
                || discard->size != sizeof(*discard)
                || discard->expected_volume_generation
                       != hw_info.reset_generation
                || discard->flags != 0 || discard->reserved != 0
                || discard->sector_count == 0
                || discard->start_sector >= hw_info.sector_count
                || discard->sector_count
                       > hw_info.sector_count - discard->start_sector) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            if ((hw_info.volume_flags & NEVA_BLOCK_VOLUME_FLAG_DISCARD) == 0
                || !port->hw_ops->discard) {
                return NEVA_STATUS_NOT_SUPPORTED;
            }
            return port->hw_ops->discard(port->hw_ctx, discard->start_sector,
                                         discard->sector_count) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUEUE_STATS
            && call->payload_length == sizeof(NevaBlockQueueStatsV1)) {
            reclaim_dead_callers(port);
            NevaBlockQueueStatsV1* stats =
                (NevaBlockQueueStatsV1*)(uintptr_t)call->arg0;
            *stats = (NevaBlockQueueStatsV1){
                .magic = NEVA_BLOCK_QUEUE_STATS_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*stats),
                .volume_id = hw_info.volume_id,
                .volume_generation = hw_info.reset_generation,
                .reclaimed_queues = port->reclaimed_queues,
            };
            for (uint32_t i = 0; i < NEVA_BLOCK_PORT_QUEUE_MAX; i++) {
                const NevaBlockClientQueue* queue = &port->queues[i];
                if (!queue->active || queue->volume_id != hw_info.volume_id) {
                    continue;
                }
                stats->active_queues++;
                stats->charged_bytes += 4096U + queue->data_bytes;
                stats->inflight_requests += (uint16_t)(
                    queue->ring->request_producer
                    - queue->ring->completion_consumer);
            }
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->interface_id != NEVA_BLOCK_QUEUE_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    NevaBlockClientQueue* queue = find_client_queue(port, call->object_id);
    if (!queue || queue->volume_generation != hw_info.reset_generation) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == BLOCK_QUEUE_RPC_QUERY
        && call->payload_length == sizeof(NevaBlockQueueInfoV1)) {
        NevaBlockQueueInfoV1* info =
            (NevaBlockQueueInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaBlockQueueInfoV1){
            .magic = NEVA_BLOCK_QUEUE_INFO_MAGIC,
            .version = NEVA_BLOCK_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = queue->volume_id,
            .volume_generation = queue->volume_generation,
            .queue_generation = queue->generation,
            .queue_depth = (uint16_t)queue->queue_depth,
            .inflight_requests = (uint16_t)(
                __atomic_load_n(&queue->ring->request_producer, __ATOMIC_ACQUIRE)
                - __atomic_load_n(&queue->ring->completion_consumer,
                                  __ATOMIC_ACQUIRE)),
            .maximum_request_sectors = queue->maximum_request_sectors,
            .flags = queue->flags,
            .charged_bytes = 4096U + queue->data_bytes,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == BLOCK_QUEUE_RPC_KICK && call->payload_length == 0) {
        return kick_client_queue(port, queue, &hw_info);
    }
    if (call->method == BLOCK_QUEUE_RPC_CLOSE && call->payload_length == 0) {
        close_client_queue(port, queue);
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

#ifndef NEVA_HOST_TEST
static uint32_t block_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int block_notify_ready(void) {
    uint32_t control = block_startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!control) return 1;
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}

int neva_block_port_run_service(const NevaBlockHwOps* hw_ops, void* hw_ctx,
                                const char* logical_name) {
    uint32_t activation = block_startup_handle(
        "activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t binding = neva_activation_bind();
    if (!activation || !binding || !block_notify_ready()) return -1;
    uint32_t system_handle = block_startup_handle("system", 0);
    NevaBlockPort port;
    neva_block_port_init(&port, hw_ops, hw_ctx, 1ULL, logical_name,
                         activation, system_handle, NULL);
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) {
            neva_block_port_close_all(&port);
            return -1;
        }
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = neva_block_port_serve_call(
            &port, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
        }
    }
}
#endif
