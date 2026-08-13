#include "libneva.h"

#include "block_service.h"
#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U
#define FSD_QUEUE_DEPTH 8U
#define FSD_DATA_BYTES 4096U
#define FSD_DIRECTORY_OBJECT_OFFSET 0x100ULL
#define FSD_FILE_OBJECT_OFFSET 0x200ULL

typedef enum {
    FSD_FAT32 = 1,
    FSD_EXT4 = 2,
    FSD_NEVFS = 3,
} FsdKind;

typedef struct {
    FsdKind kind;
    uint32_t volume;
    uint32_t queue;
    uint32_t ring_handle;
    uint32_t data_handle;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
    uint64_t volume_id;
    uint64_t sector_count;
    uint64_t provider_id;
    uint64_t file_start_sector;
    uint64_t file_size;
    uint32_t volume_generation;
    uint32_t health_generation;
} FsdState;

static inline void barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static uint16_t read_le16(const uint8_t* bytes) {
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static int bytes_equal(const uint8_t* bytes, const char* text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (bytes[i] != (uint8_t)text[i]) return 0;
    }
    return 1;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}

static int open_block_queue(FsdState* state);

static int block_submit(FsdState* state, uint64_t sector,
                        uint32_t sector_count, uint8_t* output) {
    if (!state || !output || sector_count == 0 || sector_count > 8) return -1;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        NevaBlockDescriptorV1* descriptors = (NevaBlockDescriptorV1*)(
            (uint8_t*)state->ring + sizeof(*state->ring));
        uint32_t index = state->ring->request_producer
            % state->ring->queue_depth;
        descriptors[index] = (NevaBlockDescriptorV1){
            .request_id = state->ring->request_producer + 1U,
            .opcode = NEVA_BLOCK_OP_READ,
            .status = NEVA_BLOCK_STATUS_CANCELLED,
            .start_sector = sector,
            .sector_count = sector_count,
            .data_length = sector_count * 512U,
        };
        barrier();
        state->ring->request_producer++;
        NevaServiceResult result = sys_service_call(
            state->queue, BLOCK_QUEUE_RPC_KICK, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        barrier();
        uint32_t length = sector_count * 512U;
        if (result.status == NEVA_STATUS_OK
            && state->ring->completion_producer
                   != state->ring->completion_consumer
            && descriptors[index].status == NEVA_BLOCK_STATUS_OK
            && descriptors[index].transferred_bytes == length) {
            memcpy(output, state->data, length);
            state->ring->completion_consumer++;
            return 0;
        }
        if (attempt != 0
            || (result.status != NEVA_STATUS_STALE
                && result.status != NEVA_STATUS_PEER_RESTARTED
                && result.status != NEVA_STATUS_PEER_CLOSED)) {
            return -1;
        }
        if (open_block_queue(state) < 0) return -1;
    }
    return -1;
}

static int open_block_queue(FsdState* state) {
    NevaRemoteObjectInfoV2 remote;
    NevaBlockVolumeInfoV1 volume;
    if ((NevaStatus)(int64_t)sys_rpc(
            state->volume, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_BLOCK_VOLUME_INTERFACE_ID
        || sys_service_call(
               state->volume, BLOCK_VOLUME_RPC_QUERY,
               (uint64_t)(uintptr_t)&volume, 0, 0, sizeof(volume),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || volume.magic != NEVA_BLOCK_VOLUME_MAGIC
        || volume.volume_id != remote.object_id) {
        return -1;
    }
    state->volume_id = volume.volume_id;
    state->sector_count = volume.sector_count;
    state->volume_generation = volume.generation;
    if (state->queue) {
        (void)sys_handle_close(state->queue);
        state->queue = 0;
    }
    if (!state->ring_handle) {
        state->ring_handle = sys_shm_create(FSD_DATA_BYTES);
        state->data_handle = sys_shm_create(FSD_DATA_BYTES);
        state->ring = (NevaBlockRingHeaderV1*)sys_shm_map(
            state->ring_handle);
        state->data = (uint8_t*)sys_shm_map(state->data_handle);
    }
    if (!state->ring_handle || !state->data_handle
        || !state->ring || state->ring == (void*)-1
        || !state->data || state->data == (void*)-1) {
        return -1;
    }
    uint32_t ring_transfer = sys_handle_dup(
        state->ring_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                | HANDLE_RIGHT_TRANSFER);
    uint32_t data_transfer = sys_handle_dup(
        state->data_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                | HANDLE_RIGHT_TRANSFER);
    if (!ring_transfer || !data_transfer) {
        if (ring_transfer) (void)sys_handle_close(ring_transfer);
        if (data_transfer) (void)sys_handle_close(data_transfer);
        return -1;
    }
    NevaBlockQueueOpenV1 open = {
        .magic = NEVA_BLOCK_QUEUE_OPEN_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(open),
        .request_ring_handle = ring_transfer,
        .data_region_handle = data_transfer,
        .queue_depth = FSD_QUEUE_DEPTH,
        .maximum_request_sectors = 8,
        .flags = NEVA_BLOCK_QUEUE_FLAG_READ_ONLY,
    };
    NevaServiceResult opened = sys_service_call_pair(
        state->volume, BLOCK_VOLUME_RPC_OPEN_QUEUE,
        (uint64_t)(uintptr_t)&open, 0, ring_transfer, data_transfer,
        sizeof(open), NEVA_DEADLINE_INFINITE);
    // Successful admission moved both duplicates; failed admission leaves
    // them local. Closing is therefore either cleanup or a harmless stale close.
    (void)sys_handle_close(ring_transfer);
    (void)sys_handle_close(data_transfer);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;
    state->queue = opened.handle;
    return 0;
}

static int parse_fat32(FsdState* state) {
    uint8_t sector[512];
    if (block_submit(state, 0, 1, sector) < 0
        || read_le16(sector + 11) != 512 || sector[13] == 0
        || read_le16(sector + 14) == 0 || sector[16] == 0
        || read_le16(sector + 510) != 0xAA55U) {
        return -1;
    }
    uint32_t reserved = read_le16(sector + 14);
    uint32_t fat_size = read_le32(sector + 36);
    uint32_t root_cluster = read_le32(sector + 44);
    uint32_t sectors_per_cluster = sector[13];
    uint32_t total_sectors = read_le32(sector + 32);
    uint32_t data_start = reserved + (uint32_t)sector[16] * fat_size;
    if (fat_size == 0 || root_cluster < 2 || total_sectors == 0
        || total_sectors > state->sector_count || data_start >= total_sectors
        || !bytes_equal(sector + 82, "FAT32   ", 8)) {
        return -1;
    }
    uint64_t root_sector = data_start
        + (uint64_t)(root_cluster - 2U) * sectors_per_cluster;
    if (root_sector >= total_sectors
        || block_submit(state, root_sector, 1, sector) < 0) return -1;
    for (uint32_t offset = 0; offset < sizeof(sector); offset += 32) {
        const uint8_t* entry = sector + offset;
        if (entry[0] == 0) break;
        if (entry[0] == 0xE5 || entry[11] == 0x0F || (entry[11] & 0x08)) {
            continue;
        }
        if (!bytes_equal(entry, "TEST    TXT", 11)) continue;
        uint32_t cluster = ((uint32_t)read_le16(entry + 20) << 16)
            | read_le16(entry + 26);
        state->file_start_sector = data_start
            + (uint64_t)(cluster - 2U) * sectors_per_cluster;
        state->file_size = read_le32(entry + 28);
        uint64_t file_sectors = (state->file_size + 511U) / 512U;
        return cluster >= 2 && state->file_size != 0
                && state->file_start_sector < total_sectors
                && file_sectors <= total_sectors - state->file_start_sector
            ? 0 : -1;
    }
    return -1;
}

static int parse_ext4(FsdState* state) {
    uint8_t block[1024];
    if (block_submit(state, 2, 2, block) < 0
        || read_le16(block + 56) != 0xEF53U) {
        neva_println("B5_EXT4: superblock FAIL");
        return -1;
    }
    uint32_t block_size = 1024U << read_le32(block + 24);
    uint32_t inode_size = read_le16(block + 88);
    uint32_t block_count = read_le32(block + 4);
    uint32_t blocks_per_group = read_le32(block + 32);
    uint32_t inodes_per_group = read_le32(block + 40);
    uint32_t incompat = read_le32(block + 96);
    if (block_size != 1024U || inode_size < 128U || inode_size > 512U) {
        neva_println("B5_EXT4: geometry FAIL");
        return -1;
    }
    if (block_count == 0 || block_count > state->sector_count / 2U
        || blocks_per_group == 0 || inodes_per_group < 3
        || incompat != 0x40U) {
        neva_println("B5_EXT4: feature FAIL");
        return -1;
    }
    if (block_submit(state, 4, 2, block) < 0) {
        neva_println("B5_EXT4: group FAIL");
        return -1;
    }
    uint32_t inode_table = read_le32(block + 8);
    uint64_t inode_byte = (uint64_t)inode_table * block_size
        + 2ULL * inode_size;
    uint64_t inode_sector = inode_byte / 512U;
    if (inode_table >= block_count || inode_sector >= state->sector_count
        || block_submit(state, inode_sector, 1, block) < 0
        || (read_le16(block) & 0xF000U) != 0x8000U
        || read_le16(block + 40) != 0xA30AU
        || read_le16(block + 42) != 1U
        || read_le16(block + 46) != 0U) {
        neva_println("B5_EXT4: inode FAIL");
        return -1;
    }
    state->file_size = read_le32(block + 4);
    uint64_t physical_block = read_le32(block + 60)
        | ((uint64_t)read_le16(block + 58) << 32);
    state->file_start_sector = physical_block * (block_size / 512U);
    if (state->file_size == 0 || physical_block == 0
        || physical_block >= block_count
        || state->file_start_sector >= state->sector_count) {
        neva_println("B5_EXT4: extent FAIL");
        return -1;
    }
    return 0;
}

static int read_nevfs_inode(FsdState* state, uint32_t inode_table,
                            uint32_t inode, uint8_t* output) {
    uint64_t byte_offset = (uint64_t)inode_table * 4096U
        + (uint64_t)(inode - 1U) * 128U;
    uint8_t sector[512];
    if (block_submit(state, byte_offset / 512U, 1, sector) < 0) return -1;
    memcpy(output, sector + byte_offset % 512U, 128);
    return 0;
}

static int parse_nevfs(FsdState* state) {
    uint8_t block[4096];
    if (block_submit(state, 8, 8, block) < 0
        || read_le32(block) != 0x4E564653U
        || read_le32(block + 4) != 1U
        || read_le32(block + 8) != 4096U) {
        return -1;
    }
    uint32_t block_count = read_le32(block + 12);
    uint32_t inode_count = read_le32(block + 16);
    uint32_t free_blocks = read_le32(block + 20);
    uint32_t free_inodes = read_le32(block + 24);
    uint32_t first_data_block = read_le32(block + 28);
    if (block_count == 0 || block_count > state->sector_count / 8U
        || inode_count < 2 || first_data_block >= block_count
        || read_le32(block + 32) != 8192U
        || read_le32(block + 36) != 2048U
        || read_le32(block + 40) != 128U) {
        return -1;
    }
    if (block_submit(state, 16, 8, block) < 0
        || read_le16(block + 12) != free_blocks
        || read_le16(block + 14) != free_inodes) return -1;
    uint32_t inode_table = read_le32(block + 8);
    if (inode_table >= block_count) return -1;
    uint8_t inode[128];
    if (read_nevfs_inode(state, inode_table, 2, inode) < 0
        || (read_le16(inode) & 0xF000U) != 0x4000U) {
        return -1;
    }
    uint32_t directory_block = read_le32(inode + 44);
    if (directory_block >= block_count
        || block_submit(state, (uint64_t)directory_block * 8U, 8, block) < 0) {
        return -1;
    }
    uint32_t file_inode = 0;
    for (uint32_t offset = 0; offset + 8U <= 4096U;) {
        uint32_t inode_number = read_le32(block + offset);
        uint16_t record_length = read_le16(block + offset + 4);
        uint8_t name_length = block[offset + 6];
        if (record_length < 8U || record_length > 4096U - offset
            || name_length > record_length - 8U) {
            return -1;
        }
        if (inode_number != 0 && name_length == 8
            && bytes_equal(block + offset + 8, "test.txt", 8)) {
            file_inode = inode_number;
            break;
        }
        offset += record_length;
    }
    if (!file_inode
        || read_nevfs_inode(state, inode_table, file_inode, inode) < 0
        || (read_le16(inode) & 0xF000U) != 0x8000U) {
        return -1;
    }
    state->file_size = read_le32(inode + 4);
    uint32_t file_block = read_le32(inode + 44);
    state->file_start_sector = (uint64_t)file_block * 8U;
    return state->file_size != 0 && file_block < block_count ? 0 : -1;
}

static uint32_t method_mask(uint32_t first, uint32_t last) {
    uint32_t mask = 0;
    for (uint32_t method = first; method <= last; method++) {
        mask |= 1U << (method - 1U);
    }
    return mask;
}

static uint32_t mint_object(uint32_t port, uint32_t type,
                            uint64_t interface_id, uint64_t object_id,
                            uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t handle = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return handle > 0 && handle <= UINT32_MAX ? (uint32_t)handle : 0;
}

static NevaStatus serve_mount(FsdState* state, uint32_t port,
                              const NevaServiceInvocation* call,
                              uint32_t* reply_handle) {
    state->provider_id = call->object_id;
    if (call->method == MOUNT_PROVIDER_RPC_QUERY
        && call->payload_length == sizeof(NevaMountProviderInfoV1)) {
        NevaMountProviderInfoV1* info =
            (NevaMountProviderInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaMountProviderInfoV1){
            .magic = NEVA_MOUNT_PROVIDER_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .root_object_id = state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET,
            .volume_generation = state->volume_generation,
            .root_generation = 1,
            .flags = NEVA_MOUNT_FLAG_READ_ONLY,
            .health_generation = state->health_generation,
        };
        info->volume_identity[0] = (uint8_t)state->kind;
        return NEVA_STATUS_OK;
    }
    if (call->method == MOUNT_PROVIDER_RPC_OPEN_ROOT
        && call->payload_length == 0) {
        *reply_handle = mint_object(
            port, NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET,
            method_mask(DIRECTORY_RPC_QUERY, DIRECTORY_RPC_ENUMERATE));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == MOUNT_PROVIDER_RPC_HEALTH
        && call->payload_length == sizeof(NevaMountHealthV1)) {
        NevaMountHealthV1* health =
            (NevaMountHealthV1*)(uintptr_t)call->arg0;
        *health = (NevaMountHealthV1){
            .magic = NEVA_MOUNT_HEALTH_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*health),
            .state = NEVA_MOUNT_HEALTH_READY,
            .generation = state->health_generation,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == MOUNT_PROVIDER_RPC_FLUSH
        && call->payload_length == 0) {
        NevaBlockFlushV1 flush = {
            .magic = NEVA_BLOCK_FLUSH_MAGIC,
            .version = NEVA_BLOCK_ABI_VERSION,
            .size = sizeof(flush),
            .expected_volume_generation = state->volume_generation,
        };
        return sys_service_call(
            state->volume, BLOCK_VOLUME_RPC_FLUSH,
            (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
            NEVA_DEADLINE_INFINITE).status;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static NevaStatus serve_directory(FsdState* state, uint32_t port,
                                  const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    if (call->object_id != state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = 1,
            .rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP
        || call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length != 8
        || call->payload_length != sizeof(*request) + 8U
        || !bytes_equal((uint8_t*)request + request->path_offset,
                        "test.txt", 8)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    *reply_handle = mint_object(
        port, NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        state->provider_id + FSD_FILE_OBJECT_OFFSET,
        method_mask(REMOTE_FILE_RPC_QUERY, REMOTE_FILE_RPC_SYNC));
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

static NevaStatus serve_file(FsdState* state,
                             const NevaServiceInvocation* call) {
    if (call->object_id != state->provider_id + FSD_FILE_OBJECT_OFFSET) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = 1,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
            .byte_size = state->file_size,
            .change_generation = 1,
            .mode = 0444,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method != REMOTE_FILE_RPC_READ_AT
        || call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > state->file_size
        || io->data_length > state->file_size - io->offset
        || io->data_offset > FSD_DATA_BYTES
        || io->data_length > FSD_DATA_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t sector[512];
    uint64_t first_sector = state->file_start_sector + io->offset / 512U;
    uint32_t sector_offset = (uint32_t)(io->offset % 512U);
    if (sector_offset + io->data_length > sizeof(sector)
        || block_submit(state, first_sector, 1, sector) < 0) {
        return NEVA_STATUS_IO;
    }
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    memcpy((uint8_t*)mapping + io->data_offset,
           sector + sector_offset, io->data_length);
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return NEVA_STATUS_OK;
}

void main(int argc, char* argv[]) {
    static FsdState state = { .health_generation = 1 };
    if (argc < 1 || !argv[0]) {
        neva_println("B5_FSD: FAIL argv");
        sys_exit(1);
    }
    if (strcmp(argv[0], "fat32") == 0) state.kind = FSD_FAT32;
    else if (strcmp(argv[0], "ext4") == 0) state.kind = FSD_EXT4;
    else if (strcmp(argv[0], "nevfs") == 0) state.kind = FSD_NEVFS;
    else {
        neva_println("B5_FSD: FAIL kind");
        sys_exit(1);
    }
    state.volume = startup_handle("volume", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!state.volume) {
        neva_println("B5_FSD: FAIL volume");
        sys_exit(1);
    }
    if (open_block_queue(&state) < 0) {
        neva_println("B5_FSD: FAIL queue");
        sys_exit(1);
    }
    int parsed = state.kind == FSD_FAT32 ? parse_fat32(&state)
        : state.kind == FSD_EXT4 ? parse_ext4(&state) : parse_nevfs(&state);
    if (parsed < 0) {
        neva_print("B5_FSD: FAIL parse kind=");
        neva_print_int(state.kind);
        neva_putc('\n');
        sys_exit(1);
    }
    uint32_t port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t binding = neva_activation_bind();
    if (!port || !binding || !notify_ready()) {
        neva_println("B5_FSD: FAIL activation");
        sys_exit(1);
    }
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = 0;
        NevaStatus status;
        if (call.interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID) {
            status = serve_mount(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_DIRECTORY_INTERFACE_ID) {
            status = serve_directory(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_FILE_INTERFACE_ID) {
            status = serve_file(&state, &call);
        } else {
            status = NEVA_STATUS_BAD_HANDLE;
        }
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK && reply_handle) {
            (void)sys_handle_close(reply_handle);
        }
    }
}
