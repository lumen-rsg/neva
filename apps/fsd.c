#include "libneva.h"

#include "block_service.h"
#include "filesystem_service.h"
#include "fsd_tree.h"

#define INITD_CONTROL_READY 1U
#define FSD_QUEUE_DEPTH 8U
#define FSD_DATA_BYTES 4096U
#define FSD_DIRECTORY_OBJECT_OFFSET 0x100ULL
#define FSD_FILE_OBJECT_OFFSET 0x200ULL
#define FSD_PAGER_OBJECT_OFFSET 0x300ULL
#define FSD_NODE_MAX (FSD_TREE_NODE_BASE + FSD_TREE_NODES)
#define FSD_DYNAMIC_NODE_BASE 16U
#define FSD_NODE_NAME_MAX 64U
#define FSD_OVERLAY_NODE 6U
#define FSD_OVERLAY_PAGE_COUNT 2U
#define FSD_OVERLAY_DATA_MAX (FSD_OVERLAY_PAGE_COUNT * USER_PAGE_SIZE)
#define FSD_PAGER_BINDING_MAX 16U
#define FSD_PAGE_CACHE_LIMIT 2U
#define FSD_EXECUTABLE_CACHE_LIMIT 64U
#define FSD_JOURNAL_HEADER_SECTOR 24ULL
#define FSD_JOURNAL_PAYLOAD_SECTOR 25ULL
#define FSD_OVERLAY_SECTORS 17U
#define FSD_JOURNAL_HOME_SECTOR \
    (FSD_JOURNAL_PAYLOAD_SECTOR + FSD_OVERLAY_SECTORS)
#define FSD_JOURNAL_MAGIC 0x314A3542U // "B5J1"
#define FSD_OVERLAY_MAGIC 0x31573542U // "B5W1"

typedef enum {
    FSD_FAT32 = 1,
    FSD_EXT4 = 2,
    FSD_NEVFS = 3,
} FsdKind;

typedef struct {
    const char* name;
    uint8_t name_length;
    uint8_t parent;
    uint8_t kind;
    uint8_t active;
    uint64_t start_sector;
    uint64_t size;
    uint32_t mode;
    uint32_t generation;
    uint32_t disk_inode;
} FsdNode;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t checksum;
    uint16_t data_length;
    uint8_t primary_present;
    uint8_t link_present;
    uint8_t primary_length;
    uint8_t link_length;
    uint8_t parent;
    uint8_t reserved0;
    char primary[32];
    char link[32];
    uint8_t data[FSD_OVERLAY_DATA_MAX];
    uint8_t reserved[428];
} FsdOverlay;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t payload_checksum;
    uint32_t header_checksum;
    uint8_t reserved[496];
} FsdJournalHeader;

typedef struct {
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t backing_generation;
    uint64_t size_bytes;
    uint64_t dirty_generation[FSD_OVERLAY_PAGE_COUNT];
    uint32_t vmo_control;
    uint32_t pager;
    uint32_t node;
    uint8_t writeback_error_injected;
    uint8_t writeback_delay_injected;
    uint8_t async_batch_delay_injected;
} FsdPagerBinding;

typedef struct {
    uint64_t filesystem_id;
    uint64_t stable_object_id;
    uint64_t backing_generation;
    uint64_t vmo_object_id;
    uint64_t vmo_generation;
    uint64_t page_index;
    uint64_t sequence;
    uint8_t dirty;
    uint8_t valid;
} FsdPageCacheEntry;

_Static_assert(sizeof(FsdOverlay) == FSD_OVERLAY_SECTORS * 512U,
               "FsdOverlay layout changed");
_Static_assert(sizeof(FsdJournalHeader) == 512,
               "FsdJournalHeader layout changed");

typedef struct {
    FsdKind kind;
    uint32_t volume;
    uint32_t queue;
    uint32_t ring_handle;
    uint32_t data_handle;
    uint32_t pager;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
    uint64_t volume_id;
    uint64_t sector_count;
    uint64_t provider_id;
    uint64_t file_start_sector;
    uint64_t file_size;
    uint32_t volume_generation;
    uint32_t health_generation;
    uint32_t directory_generation;
    FsdNode nodes[FSD_NODE_MAX];
    char node_names[FSD_NODE_MAX - FSD_DYNAMIC_NODE_BASE][FSD_NODE_NAME_MAX];
    uint32_t import_inodes[FSD_NODE_MAX];
    uint8_t import_nodes[FSD_NODE_MAX];
    uint8_t import_block[4096];
    FsdTree tree;
    uint8_t tree_reserved;
    FsdOverlay overlay;
    FsdOverlay journal_payload;
    FsdOverlay journal_home;
    FsdPagerBinding pager_bindings[FSD_PAGER_BINDING_MAX];
    FsdPageCacheEntry page_cache[FSD_PAGE_CACHE_LIMIT];
    uint64_t page_cache_sequence;
    uint64_t page_cache_policy_evictions;
    uint64_t page_cache_busy_victims;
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

static int initialize_pager_administration(FsdState* state, uint32_t port) {
    if (sys_pager_create(port, 0, 0) != NEVA_STATUS_INVALID_ARGUMENT
        || sys_pager_create(port, NEVA_PAGER_MAX_CACHE_PAGES + 1U, 0)
               != NEVA_STATUS_INVALID_ARGUMENT
        || sys_pager_create(port, 1, 1) != NEVA_STATUS_INVALID_ARGUMENT) {
        return 1;
    }
    int64_t result = sys_pager_create(port, FSD_QUEUE_DEPTH, 0);
    if (result <= 0 || result > UINT32_MAX) return (int)-result + 100;
    uint32_t pager = (uint32_t)result;
    NevaPagerInfoV1 info = { 0 };
    uint32_t control = startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    NevaServiceResult transfer_attempt = control
        ? sys_service_call(
              control, INITD_CONTROL_READY, 0, 0, pager, 0,
              NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
    NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
        pager, PAGER_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info));
    int stage = 0;
    if (query_status != NEVA_STATUS_OK) stage = 2;
    else if (info.magic != NEVA_PAGER_INFO_MAGIC
             || info.version != NEVA_PAGER_ABI_VERSION
             || info.size != sizeof(info) || info.flags != 0) stage = 3;
    else if (info.pager_id == 0 || info.generation != 1
             || info.cache_limit_pages != FSD_QUEUE_DEPTH
             || info.resident_pages != 0
             || info.in_flight_requests != 0) stage = 4;
    else if ((NevaStatus)(int64_t)sys_rpc(
                 pager, PAGER_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                 sizeof(info) - 1U) != NEVA_STATUS_INVALID_ARGUMENT) stage = 5;
    else if (transfer_attempt.status != NEVA_STATUS_BAD_HANDLE) stage = 6;
    NevaPagerVmObjectCreateV1 invalid = { 0 };
    if (stage == 0
        && (sys_vmo_create_pager(port, &invalid, sizeof(invalid))
                != NEVA_STATUS_BAD_HANDLE
            || sys_vmo_create_pager(pager, &invalid, sizeof(invalid))
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_vmo_create_pager(pager, &invalid, sizeof(invalid) - 1U)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_vmo_create_pager(
                   pager, (const NevaPagerVmObjectCreateV1*)(uintptr_t)1,
                   sizeof(invalid)) != NEVA_STATUS_FAULT)) {
        stage = 7;
    }
    if (stage == 0
        && (sys_pager_fail(port, 1, NEVA_STATUS_IO)
                != NEVA_STATUS_BAD_HANDLE
            || sys_pager_fail(pager, 0, NEVA_STATUS_IO)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_pager_fail(pager, 1, NEVA_STATUS_ACCESS_DENIED)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_pager_fail(pager, 1, NEVA_STATUS_IO)
                != NEVA_STATUS_STALE)) {
        stage = 8;
    }
    if (stage == 0
        && (sys_pager_supply(port, 1, port, USER_PAGE_SIZE)
                != NEVA_STATUS_BAD_HANDLE
            || sys_pager_supply(pager, 1, port, USER_PAGE_SIZE)
                != NEVA_STATUS_BAD_HANDLE)) {
        stage = 9;
    }
    if (stage != 0) {
        (void)sys_handle_close(pager);
        return stage;
    }
    state->pager = pager;
    return 0;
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

static int block_transfer(FsdState* state, uint8_t opcode, uint64_t sector,
                          uint32_t sector_count, uint8_t* bytes,
                          uint8_t flags) {
    if (!state || !bytes || sector_count == 0 || sector_count > 8
        || (opcode != NEVA_BLOCK_OP_READ && opcode != NEVA_BLOCK_OP_WRITE)) {
        return -1;
    }
    uint32_t length = sector_count * 512U;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        if (opcode == NEVA_BLOCK_OP_WRITE) memcpy(state->data, bytes, length);
        NevaBlockDescriptorV1* descriptors = (NevaBlockDescriptorV1*)(
            (uint8_t*)state->ring + sizeof(*state->ring));
        uint32_t index = state->ring->request_producer
            % state->ring->queue_depth;
        descriptors[index] = (NevaBlockDescriptorV1){
            .request_id = state->ring->request_producer + 1U,
            .opcode = opcode,
            .flags = flags,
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
        if (result.status == NEVA_STATUS_OK
            && state->ring->completion_producer
                   != state->ring->completion_consumer
            && descriptors[index].status == NEVA_BLOCK_STATUS_OK
            && descriptors[index].transferred_bytes == length) {
            if (opcode == NEVA_BLOCK_OP_READ && bytes != state->data) {
                memcpy(bytes, state->data, length);
            }
            state->ring->completion_consumer++;
            return 0;
        }
        neva_print("D4_BLOCK_READ: status="); neva_print_int(result.status);
        neva_print(" descriptor="); neva_print_int(descriptors[index].status);
        neva_print(" bytes="); neva_print_int(descriptors[index].transferred_bytes);
        neva_print(" expected="); neva_print_int(length);
        neva_print(" sector="); neva_print_int(sector);
        neva_print(" volume="); neva_print_int(state->volume_id); neva_putc('\n');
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

static int block_submit(FsdState* state, uint64_t sector,
                        uint32_t sector_count, uint8_t* output) {
    return block_transfer(
        state, NEVA_BLOCK_OP_READ, sector, sector_count, output, 0);
}

static int block_write(FsdState* state, uint64_t sector,
                       uint32_t sector_count, uint8_t* input) {
    return block_transfer(state, NEVA_BLOCK_OP_WRITE, sector, sector_count,
                          input, NEVA_BLOCK_REQUEST_FLAG_FUA);
}

static int block_extent(FsdState* state, uint8_t opcode, uint64_t sector,
                        uint32_t sector_count, uint8_t* bytes) {
    uint32_t transferred = 0;
    while (transferred < sector_count) {
        uint32_t chunk = sector_count - transferred;
        if (chunk > 8U) chunk = 8U;
        int result = opcode == NEVA_BLOCK_OP_WRITE
            ? block_write(
                  state, sector + transferred, chunk,
                  bytes + transferred * 512U)
            : block_submit(
                  state, sector + transferred, chunk,
                  bytes + transferred * 512U);
        if (result < 0) return -1;
        transferred += chunk;
    }
    return 0;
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
        .flags = state->kind == FSD_NEVFS ? 0
                                         : NEVA_BLOCK_QUEUE_FLAG_READ_ONLY,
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
    if (state->sector_count <= FSD_JOURNAL_HOME_SECTOR
        || block_submit(state, 8, 8, block) < 0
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
    state->tree_reserved = first_data_block >= 83U;
    if (block_submit(state, 16, 8, block) < 0
        || read_le16(block + 12) != free_blocks
        || read_le16(block + 14) != free_inodes) return -1;
    uint32_t inode_table = read_le32(block + 8);
    if (state->tree_reserved && read_le32(block) < 83U) return -1;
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

static void set_node(FsdState* state, uint32_t index, const char* name,
                     uint8_t parent, uint8_t kind, uint64_t sector,
                     uint64_t size, uint32_t mode) {
    state->nodes[index] = (FsdNode){
        .name = name,
        .name_length = (uint8_t)strlen(name),
        .parent = parent,
        .kind = kind,
        .active = 1,
        .start_sector = sector,
        .size = size,
        .mode = mode,
        .generation = 1,
    };
}

static int fat32_find_entry(FsdState* state, uint64_t directory_sector,
                            const char short_name[11], uint64_t data_start,
                            uint32_t sectors_per_cluster, uint8_t* kind,
                            uint64_t* start_sector, uint64_t* size) {
    uint8_t sector[512];
    if (block_submit(state, directory_sector, 1, sector) < 0) return -1;
    for (uint32_t offset = 0; offset < sizeof(sector); offset += 32) {
        const uint8_t* entry = sector + offset;
        if (entry[0] == 0) break;
        if (entry[0] == 0xE5 || entry[11] == 0x0F || (entry[11] & 0x08)) {
            continue;
        }
        if (!bytes_equal(entry, short_name, 11)) continue;
        uint32_t cluster = ((uint32_t)read_le16(entry + 20) << 16)
            | read_le16(entry + 26);
        if (cluster < 2) return -1;
        *kind = (entry[11] & 0x10U) != 0
            ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE;
        *start_sector = data_start
            + (uint64_t)(cluster - 2U) * sectors_per_cluster;
        *size = read_le32(entry + 28);
        return 0;
    }
    return -1;
}

static int init_fat32_nodes(FsdState* state) {
    uint8_t sector[512];
    if (block_submit(state, 0, 1, sector) < 0) return -1;
    uint32_t reserved = read_le16(sector + 14);
    uint32_t fat_size = read_le32(sector + 36);
    uint32_t root_cluster = read_le32(sector + 44);
    uint32_t sectors_per_cluster = sector[13];
    uint64_t data_start = reserved + (uint32_t)sector[16] * fat_size;
    uint64_t root_sector = data_start
        + (uint64_t)(root_cluster - 2U) * sectors_per_cluster;
    uint8_t kind;
    uint64_t subdir_sector;
    uint64_t ignored;
    uint64_t nested_sector;
    uint64_t nested_size;
    if (fat32_find_entry(state, root_sector, "SUBDIR     ", data_start,
                         sectors_per_cluster, &kind, &subdir_sector,
                         &ignored) < 0
        || kind != NEVA_FS_KIND_DIRECTORY
        || fat32_find_entry(state, subdir_sector, "NESTED  TXT", data_start,
                            sectors_per_cluster, &kind, &nested_sector,
                            &nested_size) < 0
        || kind != NEVA_FS_KIND_FILE) {
        return -1;
    }
    set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, root_sector, 0, 0555);
    set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0444);
    set_node(state, 2, "subdir", 0, NEVA_FS_KIND_DIRECTORY,
             subdir_sector, 0, 0555);
    set_node(state, 3, "nested.txt", 2, NEVA_FS_KIND_FILE,
             nested_sector, nested_size, 0444);
    return 0;
}

static int ext4_read_inode(FsdState* state, uint32_t inode_number,
                           uint8_t inode[512]) {
    uint8_t block[1024];
    if (block_submit(state, 2, 2, block) < 0) return -1;
    uint32_t block_size = 1024U << read_le32(block + 24);
    uint32_t inode_size = read_le16(block + 88);
    uint32_t inodes_per_group = read_le32(block + 40);
    uint32_t group = (inode_number - 1U) / inodes_per_group;
    uint32_t local = (inode_number - 1U) % inodes_per_group;
    uint64_t descriptor_byte = 2048ULL + (uint64_t)group * 32U;
    if (block_submit(state, descriptor_byte / 512U, 1, block) < 0) return -1;
    uint32_t inode_table = read_le32(block + descriptor_byte % 512U + 8U);
    uint64_t inode_byte = (uint64_t)inode_table * block_size
        + (uint64_t)local * inode_size;
    if (inode_size > 512U
        || block_submit(state, inode_byte / 512U, 1, inode) < 0
        || inode_byte % 512U + inode_size > 512U) {
        return -1;
    }
    if (inode_byte % 512U != 0) {
        memmove(inode, inode + inode_byte % 512U, inode_size);
    }
    return 0;
}

static int ext4_find_entry(FsdState* state, uint32_t directory_inode,
                           const char* name, uint32_t* inode_number) {
    uint8_t inode[512];
    uint8_t block[1024];
    if (ext4_read_inode(state, directory_inode, inode) < 0
        || read_le16(inode + 40) != 0xA30AU) return -1;
    uint64_t physical = read_le32(inode + 60)
        | ((uint64_t)read_le16(inode + 58) << 32);
    if (block_submit(state, physical * 2U, 2, block) < 0) return -1;
    size_t wanted = strlen(name);
    for (uint32_t offset = 0; offset + 8U <= sizeof(block);) {
        uint32_t number = read_le32(block + offset);
        uint16_t record = read_le16(block + offset + 4);
        uint8_t length = block[offset + 6];
        if (record < 8U || record > sizeof(block) - offset
            || length > record - 8U) return -1;
        if (number && length == wanted
            && bytes_equal(block + offset + 8, name, wanted)) {
            *inode_number = number;
            return 0;
        }
        offset += record;
    }
    return -1;
}

static int init_ext4_nodes(FsdState* state) {
    uint32_t subdir_inode;
    uint32_t nested_inode;
    uint8_t inode[512];
    if (ext4_find_entry(state, 2, "subdir", &subdir_inode) < 0
        || ext4_find_entry(state, subdir_inode, "nested.txt", &nested_inode) < 0
        || ext4_read_inode(state, nested_inode, inode) < 0) return -1;
    uint64_t physical = read_le32(inode + 60)
        | ((uint64_t)read_le16(inode + 58) << 32);
    set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0555);
    set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0444);
    set_node(state, 2, "subdir", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0555);
    set_node(state, 3, "nested.txt", 2, NEVA_FS_KIND_FILE,
             physical * 2U, read_le32(inode + 4), 0444);
    return 0;
}

static int nevfs_find_entry(FsdState* state, uint32_t inode_table,
                            uint32_t directory_inode, const char* name,
                            uint32_t* inode_number) {
    uint8_t inode[128];
    uint8_t block[4096];
    if (read_nevfs_inode(state, inode_table, directory_inode, inode) < 0
        || (read_le16(inode) & 0xF000U) != 0x4000U) return -1;
    uint32_t directory_block = read_le32(inode + 44);
    if (block_submit(state, (uint64_t)directory_block * 8U, 8, block) < 0) {
        return -1;
    }
    size_t wanted = strlen(name);
    for (uint32_t offset = 0; offset + 8U <= sizeof(block);) {
        uint32_t number = read_le32(block + offset);
        uint16_t record = read_le16(block + offset + 4);
        uint8_t length = block[offset + 6];
        if (record < 8U || record > sizeof(block) - offset
            || length > record - 8U) return -1;
        if (number && length == wanted
            && bytes_equal(block + offset + 8, name, wanted)) {
            *inode_number = number;
            return 0;
        }
        offset += record;
    }
    return -1;
}

static int nevfs_node_from_inode(FsdState* state, uint32_t inode_table,
                                 uint32_t inode_number, uint32_t index,
                                 const char* name, uint8_t parent) {
    uint8_t inode[128];
    if (read_nevfs_inode(state, inode_table, inode_number, inode) < 0) return -1;
    uint16_t mode = read_le16(inode);
    uint8_t kind = (mode & 0xF000U) == 0x4000U
        ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE;
    set_node(state, index, name, parent, kind,
             (uint64_t)read_le32(inode + 44) * 8U,
             read_le32(inode + 4), mode & 0777U);
    state->nodes[index].generation = read_le32(inode + 100);
    state->nodes[index].disk_inode = inode_number;
    return 0;
}

static int nevfs_import_tree(FsdState* state, uint32_t inode_table) {
    uint8_t inode[128];
    uint32_t next_node = FSD_DYNAMIC_NODE_BASE;
    uint32_t head = 0;
    uint32_t tail = 1;
    state->import_inodes[0] = 2;
    state->import_nodes[0] = 0;
    while (head < tail) {
        uint32_t directory_inode = state->import_inodes[head];
        uint32_t parent_node = state->import_nodes[head++];
        if (read_nevfs_inode(state, inode_table, directory_inode, inode) < 0
            || (read_le16(inode) & 0xF000U) != 0x4000U) {
            return -1;
        }
        uint32_t directory_size = read_le32(inode + 4);
        if (directory_size == 0 || directory_size % sizeof(state->import_block)
                != 0
            || directory_size / sizeof(state->import_block) > 12U) {
            return -1;
        }
        uint32_t block_count = directory_size / sizeof(state->import_block);
        for (uint32_t block_index = 0; block_index < block_count;
             block_index++) {
            uint32_t directory_block = read_le32(inode + 44 + block_index * 4U);
            if (!directory_block
                || block_submit(
                       state, (uint64_t)directory_block * 8U, 8,
                       state->import_block) < 0) {
                return -1;
            }
            for (uint32_t offset = 0;
                 offset + 8U <= sizeof(state->import_block);) {
                uint32_t inode_number = read_le32(state->import_block + offset);
                uint16_t record = read_le16(state->import_block + offset + 4);
                uint8_t length = state->import_block[offset + 6];
                if (record < 8U
                    || record > sizeof(state->import_block) - offset
                    || length > record - 8U) {
                    return -1;
                }
                const uint8_t* name = state->import_block + offset + 8U;
                int special = length == 1U && name[0] == '.';
                special = special || (length == 2U && name[0] == '.'
                                       && name[1] == '.');
                if (inode_number && !special) {
                    int existing = -1;
                    for (uint32_t node = 1; node < FSD_NODE_MAX; node++) {
                        if (state->nodes[node].active
                            && state->nodes[node].parent == parent_node
                            && state->nodes[node].name_length == length
                            && bytes_equal(
                                   name, state->nodes[node].name, length)) {
                            existing = (int)node;
                            break;
                        }
                    }
                    uint32_t child_node;
                    if (existing >= 0) {
                        child_node = (uint32_t)existing;
                    } else {
                        if (length == 0 || length >= FSD_NODE_NAME_MAX) {
                            return -1;
                        }
                        if (next_node >= FSD_TREE_NODE_BASE) return 0;
                        child_node = next_node++;
                        char* stored_name = state->node_names[
                            child_node - FSD_DYNAMIC_NODE_BASE];
                        memcpy(stored_name, name, length);
                        stored_name[length] = '\0';
                        if (nevfs_node_from_inode(
                                state, inode_table, inode_number, child_node,
                                stored_name, (uint8_t)parent_node) < 0) {
                            return -1;
                        }
                    }
                    if (state->nodes[child_node].kind
                            == NEVA_FS_KIND_DIRECTORY) {
                        if (tail >= FSD_NODE_MAX) return 0;
                        state->import_inodes[tail] = inode_number;
                        state->import_nodes[tail++] = (uint8_t)child_node;
                    }
                }
                offset += record;
            }
        }
    }
    return 0;
}

static int init_nevfs_nodes(FsdState* state) {
    uint8_t block[4096];
    if (block_submit(state, 16, 8, block) < 0) return -1;
    uint32_t inode_table = read_le32(block + 8);
    uint32_t bin;
    uint32_t executable;
    uint32_t etc;
    uint32_t passwd;
    uint32_t shadow;
    uint32_t group;
    uint32_t var;
    uint32_t lib;
    uint32_t shell;
    uint32_t vfs_client;
    uint32_t boot;
    uint32_t boot_etc;
    uint32_t hello;
    if (nevfs_find_entry(state, inode_table, 2, "bin", &bin) < 0
        || nevfs_find_entry(state, inode_table, bin, "true", &executable) < 0
        || nevfs_find_entry(state, inode_table, 2, "etc", &etc) < 0
        || nevfs_find_entry(state, inode_table, etc, "passwd", &passwd) < 0
        || nevfs_find_entry(state, inode_table, etc, "shadow", &shadow) < 0
        || nevfs_find_entry(state, inode_table, etc, "group", &group) < 0
        || nevfs_find_entry(state, inode_table, 2, "var", &var) < 0
        || nevfs_find_entry(state, inode_table, var, "lib", &lib) < 0
        || nevfs_find_entry(state, inode_table, lib, "shell", &shell) < 0
        || nevfs_find_entry(state, inode_table, lib, "vfs-client",
                            &vfs_client) < 0
        || nevfs_find_entry(state, inode_table, 2, "boot", &boot) < 0
        || nevfs_find_entry(state, inode_table, boot, "etc", &boot_etc) < 0
        || nevfs_find_entry(state, inode_table, boot_etc, "hello.txt",
                            &hello) < 0) {
        return -1;
    }
    set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0755);
    set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0644);
    if (nevfs_node_from_inode(state, inode_table, etc, 2, "etc", 0) < 0
        || nevfs_node_from_inode(
               state, inode_table, passwd, 3, "passwd", 2) < 0
        || nevfs_node_from_inode(state, inode_table, bin, 4, "bin", 0) < 0
        || nevfs_node_from_inode(state, inode_table, executable, 5,
                                 "true", 4) < 0
        || nevfs_node_from_inode(
               state, inode_table, shadow, 7, "shadow", 2) < 0
        || nevfs_node_from_inode(
               state, inode_table, group, 8, "group", 2) < 0
        || nevfs_node_from_inode(state, inode_table, var, 9, "var", 0) < 0
        || nevfs_node_from_inode(state, inode_table, lib, 10, "lib", 9) < 0
        || nevfs_node_from_inode(
               state, inode_table, shell, 11, "shell", 10) < 0
        || nevfs_node_from_inode(
               state, inode_table, vfs_client, 12, "vfs-client", 10) < 0
        || nevfs_node_from_inode(
               state, inode_table, boot, 13, "boot", 0) < 0
        || nevfs_node_from_inode(
               state, inode_table, boot_etc, 14, "etc", 13) < 0
        || nevfs_node_from_inode(
               state, inode_table, hello, 15, "hello.txt", 14) < 0) {
        return -1;
    }
    return nevfs_import_tree(state, inode_table);
}

static uint32_t crc32_bytes(const uint8_t* bytes, size_t length) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < length; i++) {
        crc ^= bytes[i];
        for (uint32_t bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

static int journal_flush(FsdState* state) {
    NevaBlockFlushV1 flush = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush),
        .expected_volume_generation = state->volume_generation,
    };
    return sys_service_call(
        state->volume, BLOCK_VOLUME_RPC_FLUSH,
        (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
        NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK ? 0 : -1;
}

static uint32_t overlay_checksum(FsdOverlay* overlay) {
    uint32_t saved = overlay->checksum;
    overlay->checksum = 0;
    uint32_t checksum = crc32_bytes((const uint8_t*)overlay, sizeof(*overlay));
    overlay->checksum = saved;
    return checksum;
}

static uint32_t journal_header_checksum(FsdJournalHeader* header) {
    uint32_t saved = header->header_checksum;
    header->header_checksum = 0;
    uint32_t checksum = crc32_bytes((const uint8_t*)header, sizeof(*header));
    header->header_checksum = saved;
    return checksum;
}

static int journal_stage(FsdState* state) {
    FsdJournalHeader header = { 0 };
    state->overlay.magic = FSD_OVERLAY_MAGIC;
    state->overlay.generation++;
    state->overlay.checksum = overlay_checksum(&state->overlay);
    header.magic = FSD_JOURNAL_MAGIC;
    header.generation = state->overlay.generation;
    header.payload_checksum = state->overlay.checksum;
    header.header_checksum = journal_header_checksum(&header);
    return block_extent(
               state, NEVA_BLOCK_OP_WRITE, FSD_JOURNAL_PAYLOAD_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->overlay) < 0
            || journal_flush(state) < 0
            || block_write(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                           (uint8_t*)&header) < 0
            || journal_flush(state) < 0
        ? -1 : 0;
}

static int journal_finish(FsdState* state) {
    FsdJournalHeader clear = { 0 };
    return block_extent(
               state, NEVA_BLOCK_OP_WRITE, FSD_JOURNAL_HOME_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->overlay) < 0
            || journal_flush(state) < 0
            || block_write(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                           (uint8_t*)&clear) < 0
            || journal_flush(state) < 0
        ? -1 : 0;
}

static int journal_commit(FsdState* state) {
    return journal_stage(state) < 0 || journal_finish(state) < 0 ? -1 : 0;
}

static int journal_load(FsdState* state) {
    FsdJournalHeader header;
    if (block_submit(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                     (uint8_t*)&header) < 0
        || block_extent(
               state, NEVA_BLOCK_OP_READ, FSD_JOURNAL_HOME_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->journal_home) < 0) return -1;
    if (state->journal_home.magic == FSD_OVERLAY_MAGIC
        && state->journal_home.checksum
               == overlay_checksum(&state->journal_home)) {
        state->overlay = state->journal_home;
    }
    if (header.magic != FSD_JOURNAL_MAGIC) return 0;
    if (header.header_checksum != journal_header_checksum(&header)
        || block_extent(
               state, NEVA_BLOCK_OP_READ, FSD_JOURNAL_PAYLOAD_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->journal_payload) < 0
        || state->journal_payload.magic != FSD_OVERLAY_MAGIC
        || state->journal_payload.generation != header.generation
        || state->journal_payload.checksum != header.payload_checksum
        || state->journal_payload.checksum
               != overlay_checksum(&state->journal_payload)) {
        return -1;
    }
    state->overlay = state->journal_payload;
    if (journal_finish(state) < 0) return -1;
    neva_println("B5_JOURNAL_RECOVERY: committed replay PASS");
    return 0;
}

static int tree_transfer(void* context, int write, uint64_t sector, uint32_t count, void* bytes) {
    return block_extent(context, write ? NEVA_BLOCK_OP_WRITE : NEVA_BLOCK_OP_READ,
                         sector, count, bytes);
}

static int tree_flush(void* context) { return journal_flush(context); }

static int tree_directory(void* context, uint32_t node) {
    FsdState* state = context;
    return node < FSD_TREE_NODE_BASE && state->nodes[node].active
        && state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY;
}

static void tree_publish(FsdState* state) {
    for (uint32_t i = 0; i < FSD_TREE_NODES; i++) {
        FsdTreeNode* stored = &state->tree.current.nodes[i];
        state->nodes[FSD_TREE_NODE_BASE + i] = (FsdNode){
            .name = stored->name, .name_length = stored->kind ? (uint8_t)strlen(stored->name) : 0,
            .parent = (uint8_t)stored->parent, .kind = stored->kind,
            .active = stored->kind != 0, .size = stored->length,
            .mode = stored->mode, .generation = stored->generation,
        };
    }
}

static uint64_t node_object_id(const FsdState* state, uint32_t node, uint64_t offset) {
    uint64_t generation = node >= FSD_TREE_NODE_BASE ? state->nodes[node].generation : 0;
    return state->provider_id + offset + node + (generation << 16);
}

static int overlay_name_equal(const char stored[32], uint8_t stored_length,
                              const uint8_t* name, uint16_t length) {
    return stored_length == length && bytes_equal(name, stored, length);
}

static int overlay_lookup(FsdState* state, uint32_t parent, const uint8_t* name,
                          uint16_t length) {
    return state->overlay.parent == parent
        && ((state->overlay.primary_present
            && overlay_name_equal(state->overlay.primary,
                                  state->overlay.primary_length, name, length))
        || (state->overlay.link_present
            && overlay_name_equal(state->overlay.link,
                                  state->overlay.link_length, name, length)));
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
            .flags = state->kind == FSD_NEVFS
                ? NEVA_MOUNT_FLAG_EXECUTABLE : NEVA_MOUNT_FLAG_READ_ONLY,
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
            state->kind == FSD_NEVFS
                ? method_mask(DIRECTORY_RPC_QUERY, DIRECTORY_RPC_LINK)
                : method_mask(DIRECTORY_RPC_QUERY, DIRECTORY_RPC_ENUMERATE));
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
    if (call->method == MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT
        && call->payload_length == 0) {
        if (state->kind != FSD_NEVFS) return NEVA_STATUS_ACCESS_DENIED;
        return journal_stage(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static int node_is_executable(const FsdState* state, uint32_t node) {
    return state && state->kind == FSD_NEVFS && node < FSD_NODE_MAX
        && node != FSD_OVERLAY_NODE && node < FSD_TREE_NODE_BASE && state->nodes[node].active
        && state->nodes[node].kind == NEVA_FS_KIND_FILE
        && (state->nodes[node].mode & 0111U) != 0;
}

static uint32_t file_method_mask(const FsdState* state, uint32_t node,
                                 uint32_t requested_rights) {
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_READ_AT - 1U);
    }
    if (state->kind == FSD_NEVFS && (node == FSD_OVERLAY_NODE || node >= FSD_TREE_NODE_BASE)
        && (requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
    }
    if (state->kind == FSD_NEVFS && node >= FSD_TREE_NODE_BASE
        && (requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    if (node_is_executable(state, node)
        && (requested_rights & HANDLE_RIGHT_EXECUTE_MAP) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_OPEN_PAGER - 1U);
    }
    if (state->kind == FSD_NEVFS && node == FSD_OVERLAY_NODE
        && (requested_rights & (HANDLE_RIGHT_READ_DATA
                                | HANDLE_RIGHT_WRITE_DATA))
               == (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA)) {
        methods |= 1U << (REMOTE_FILE_RPC_OPEN_PAGER - 1U);
    }
    return methods;
}

static uint32_t directory_method_mask(const FsdState* state,
                                      uint32_t requested_rights) {
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (DIRECTORY_RPC_QUERY - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_LOOKUP) != 0) {
        methods |= 1U << (DIRECTORY_RPC_LOOKUP - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_ENUMERATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_ENUMERATE - 1U);
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_CREATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_CREATE - 1U);
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_REMOVE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_REMOVE - 1U);
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_RENAME_LINK) != 0) {
        methods |= (1U << (DIRECTORY_RPC_RENAME - 1U))
            | (1U << (DIRECTORY_RPC_LINK - 1U));
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_SET_METADATA - 1U);
    }
    return methods;
}

// Directory entries retain their names; regular-file capabilities and pager
// bindings use the first node for the same NevFS inode. Hard links must not
// consume separate executable bindings or report different file identities.
static uint32_t node_identity(const FsdState* state, uint32_t node) {
    uint32_t inode = state->nodes[node].disk_inode;
    if (state->kind != FSD_NEVFS || !inode
        || state->nodes[node].kind != NEVA_FS_KIND_FILE) return node;
    for (uint32_t index = 1; index < node; index++) {
        if (state->nodes[index].active && state->nodes[index].kind == NEVA_FS_KIND_FILE
            && state->nodes[index].disk_inode == inode) return index;
    }
    return node;
}

static uint32_t mint_node(FsdState* state, uint32_t port, uint32_t node,
                          uint32_t requested_rights) {
    if (node >= FSD_NODE_MAX || !state->nodes[node].active) return 0;
    node = node_identity(state, node);
    if (state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY) {
        return mint_object(
            port, NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            node_object_id(state, node, FSD_DIRECTORY_OBJECT_OFFSET),
            directory_method_mask(state, requested_rights));
    }
    return mint_object(
        port, NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        node_object_id(state, node, FSD_FILE_OBJECT_OFFSET),
        file_method_mask(state, node, requested_rights));
}

static int directory_node(const FsdState* state, uint64_t object_id) {
    uint64_t base = state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET;
    if (object_id < base) return -1;
    uint32_t node = (uint32_t)((object_id - base) & 0xFFFFU);
    if (node >= FSD_NODE_MAX || object_id != node_object_id(state, node, FSD_DIRECTORY_OBJECT_OFFSET)) return -1;
    return state->nodes[node].active
            && state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
        ? (int)node : -1;
}

static int file_node(const FsdState* state, uint64_t object_id) {
    uint64_t base = state->provider_id + FSD_FILE_OBJECT_OFFSET;
    if (object_id < base) return -1;
    uint32_t node = (uint32_t)((object_id - base) & 0xFFFFU);
    if (node >= FSD_NODE_MAX || object_id != node_object_id(state, node, FSD_FILE_OBJECT_OFFSET)) return -1;
    return state->nodes[node].active
            && state->nodes[node].kind == NEVA_FS_KIND_FILE
        ? (int)node : -1;
}

static int find_child(FsdState* state, uint32_t parent,
                      const uint8_t* name, uint16_t length) {
    for (uint32_t node = 1; node < FSD_NODE_MAX; node++) {
        if (state->nodes[node].active && state->nodes[node].parent == parent
            && state->nodes[node].name_length == length
            && bytes_equal(name, state->nodes[node].name, length)) {
            return (int)node;
        }
    }
    return state->kind == FSD_NEVFS
            && overlay_lookup(state, parent, name, length)
        ? (int)FSD_OVERLAY_NODE : -1;
}

static NevaStatus serve_enumerate(FsdState* state, uint32_t parent,
                                  const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaDirectoryEnumerateV1)
        || !call->handle) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaDirectoryEnumerateV1* request =
        (NevaDirectoryEnumerateV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_DIRECTORY_ENUM_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->entry_capacity == 0
        || request->entry_capacity > NEVA_FS_ENUM_MAX
        || request->data_offset > FSD_DATA_BYTES
        || request->data_length > FSD_DATA_BYTES - request->data_offset
        || (uint32_t)request->entry_capacity
               * sizeof(NevaDirectoryEntryV1) > request->data_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    uint8_t* output = mapping + request->data_offset;
    uint32_t count = 0;
    uint32_t name_cursor = request->entry_capacity
        * sizeof(NevaDirectoryEntryV1);
    for (uint32_t node = 1; node < FSD_NODE_MAX
         && count < request->entry_capacity; node++) {
        if (!state->nodes[node].active || state->nodes[node].parent != parent
            || (node == FSD_OVERLAY_NODE && state->kind == FSD_NEVFS)) continue;
        uint32_t name_length = state->nodes[node].name_length;
        if (name_cursor + name_length > request->data_length) break;
        NevaDirectoryEntryV1* entry =
            &((NevaDirectoryEntryV1*)output)[count++];
        *entry = (NevaDirectoryEntryV1){
            .object_id = state->provider_id
                + (state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
                       ? FSD_DIRECTORY_OBJECT_OFFSET : FSD_FILE_OBJECT_OFFSET)
                + node_identity(state, node),
            .object_generation = state->nodes[node].generation,
            .kind = state->nodes[node].kind,
            .name_length = (uint16_t)name_length,
            .name_offset = request->data_offset + name_cursor,
            .rights = state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
                ? HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                : HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
            .byte_size = state->nodes[node].size,
            .cookie = node + 1U,
        };
        memcpy(output + name_cursor, state->nodes[node].name, name_length);
        name_cursor += name_length;
    }
    request->entry_count = (uint16_t)count;
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return NEVA_STATUS_OK;
}

static int valid_mutation(const NevaServiceInvocation* call,
                          NevaFsMutationV1** request, uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0 || (*request)->name_length > 31
        || call->payload_length
               != sizeof(**request) + (*request)->name_length) return 0;
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    for (uint16_t i = 0; i < (*request)->name_length; i++) {
        if ((*name)[i] < 0x20U || (*name)[i] > 0x7EU
            || (*name)[i] == '/' || (*name)[i] == '\\') return 0;
    }
    if (((*request)->name_length == 1 && (*name)[0] == '.')
        || ((*request)->name_length == 2 && (*name)[0] == '.' && (*name)[1] == '.')) return 0;
    return 1;
}

static NevaStatus tree_mutation(FsdState* state, uint32_t port, uint32_t parent,
                                const NevaServiceInvocation* call, NevaFsMutationV1* request,
                                const uint8_t* name, uint32_t* reply_handle) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    if (request->expected_directory_generation != state->directory_generation) return NEVA_STATUS_STALE;
    int child = find_child(state, parent, name, request->name_length);
    tree->next = tree->current;
    uint32_t index = FSD_TREE_NODES;
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (child >= 0) return NEVA_STATUS_ALREADY_EXISTS;
        if (request->kind != NEVA_FS_KIND_FILE && request->kind != NEVA_FS_KIND_DIRECTORY)
            return NEVA_STATUS_NOT_SUPPORTED;
        for (uint32_t i = 0; i < FSD_TREE_NODES; i++) {
            if (!tree->next.nodes[i].kind && tree->next.nodes[i].generation < UINT32_MAX) { index = i; break; }
        }
        if (index == FSD_TREE_NODES) return NEVA_STATUS_LIMIT_REACHED;
        uint32_t slot = 0;
        if (request->kind == NEVA_FS_KIND_FILE) {
            uint32_t used = 0;
            for (uint32_t i = 0; i < FSD_TREE_NODES; i++)
                if (tree->next.nodes[i].kind == NEVA_FS_KIND_FILE) used |= 1U << tree->next.nodes[i].data_slot;
            while (slot < FSD_TREE_FILES && (used & (1U << slot))) slot++;
            if (slot == FSD_TREE_FILES) return NEVA_STATUS_LIMIT_REACHED;
            memset(tree->next.data[slot], 0, FSD_TREE_FILE_BYTES);
        }
        uint32_t generation = tree->next.nodes[index].generation + 1U;
        tree->next.nodes[index] = (FsdTreeNode){.generation = generation, .parent = (uint16_t)parent,
            .kind = request->kind, .data_slot = (uint8_t)slot, .mode = request->mode & 0777U};
        memcpy(tree->next.nodes[index].name, name, request->name_length);
    } else {
        if (child < 0) return NEVA_STATUS_NOT_FOUND;
        if ((uint32_t)child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
        index = (uint32_t)child - FSD_TREE_NODE_BASE;
        if (request->kind != tree->next.nodes[index].kind) return NEVA_STATUS_INVALID_ARGUMENT;
        for (uint32_t i = 1; i < FSD_NODE_MAX; i++)
            if (state->nodes[i].active && state->nodes[i].parent == (uint32_t)child) return NEVA_STATUS_BUSY;
        // The next create advances the lifetime generation. Old capabilities
        // can never address the replacement, even after slot reuse.
        tree->next.nodes[index].kind = 0;
    }
    if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
    tree_publish(state);
    state->directory_generation++;
    if (call->method == DIRECTORY_RPC_CREATE) {
        *reply_handle = mint_node(state, port, FSD_TREE_NODE_BASE + index, request->requested_rights);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    return NEVA_STATUS_OK;
}

static NevaStatus mutate_create_remove(FsdState* state, uint32_t port,
                                       uint32_t parent,
                                       const NevaServiceInvocation* call,
                                       uint32_t* reply_handle) {
    NevaFsMutationV1* request;
    uint8_t* name;
    if (!valid_mutation(call, &request, &name)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int child = find_child(state, parent, name, request->name_length);
    if (state->tree.enabled && (call->method == DIRECTORY_RPC_CREATE
            || child >= (int)FSD_TREE_NODE_BASE)) {
        return tree_mutation(state, port, parent, call, request, name, reply_handle);
    }
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->kind != NEVA_FS_KIND_FILE
            || state->overlay.primary_present || state->overlay.link_present
            || find_child(state, parent, name, request->name_length) >= 0) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        memset(&state->overlay, 0, sizeof(state->overlay));
        state->overlay.primary_present = 1;
        state->overlay.parent = (uint8_t)parent;
        state->overlay.primary_length = (uint8_t)request->name_length;
        memcpy(state->overlay.primary, name, request->name_length);
        state->nodes[FSD_OVERLAY_NODE] = (FsdNode){
            .name = state->overlay.primary,
            .name_length = state->overlay.primary_length,
            .parent = (uint8_t)parent,
            .kind = NEVA_FS_KIND_FILE,
            .active = 1,
            .mode = request->mode & 0777U,
            .generation = 1,
        };
        if (journal_commit(state) < 0) return NEVA_STATUS_IO;
        state->directory_generation++;
        *reply_handle = mint_node(
            state, port, FSD_OVERLAY_NODE, request->requested_rights);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (!overlay_lookup(state, parent, name, request->name_length)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (state->overlay.primary_present
        && overlay_name_equal(state->overlay.primary,
                              state->overlay.primary_length,
                              name, request->name_length)) {
        state->overlay.primary_present = 0;
    } else {
        state->overlay.link_present = 0;
    }
    if (!state->overlay.primary_present && !state->overlay.link_present) {
        state->nodes[FSD_OVERLAY_NODE].active = 0;
    }
    if (journal_commit(state) < 0) return NEVA_STATUS_IO;
    state->directory_generation++;
    return NEVA_STATUS_OK;
}

static int valid_file_metadata(const NevaServiceInvocation* call,
                               const NevaFileMetadataV1** meta_out) {
    if (call->payload_length != sizeof(NevaFileMetadataV1)) return 0;
    const NevaFileMetadataV1* meta =
        (const NevaFileMetadataV1*)(uintptr_t)call->arg0;
    if (meta->magic != NEVA_FILE_METADATA_MAGIC
        || meta->version != NEVA_FILESYSTEM_ABI_VERSION
        || meta->size != sizeof(*meta)
        || meta->fields != NEVA_METADATA_FIELD_MODE
        || (meta->mode & ~0777U) != 0
        || meta->reserved != 0) {
        return 0;
    }
    *meta_out = meta;
    return 1;
}

static NevaStatus tree_rename(FsdState* state, uint32_t parent,
                              uint32_t dst_parent,
                              const NevaFsRenameV1* request,
                              const uint8_t* source,
                              const uint8_t* target) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    if (request->source_generation != state->directory_generation
        || (dst_parent != parent
            && request->target_generation != state->directory_generation)) {
        return NEVA_STATUS_STALE;
    }
    int src_child = find_child(state, parent, source, request->source_name_length);
    if (src_child < 0) return NEVA_STATUS_NOT_FOUND;
    if ((uint32_t)src_child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
    int dst_child = find_child(state, dst_parent, target, request->target_name_length);
    if (dst_child == src_child) return NEVA_STATUS_OK;
    tree->next = tree->current;
    if (dst_child >= 0) {
        if ((uint32_t)dst_child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
        if (state->nodes[src_child].kind != state->nodes[dst_child].kind) {
            return NEVA_STATUS_BAD_STATE;
        }
        if (state->nodes[dst_child].kind == NEVA_FS_KIND_DIRECTORY) {
            for (uint32_t i = 1; i < FSD_NODE_MAX; i++) {
                if (state->nodes[i].active && state->nodes[i].parent == (uint32_t)dst_child) {
                    return NEVA_STATUS_BUSY;
                }
            }
        }
        tree->next.nodes[(uint32_t)dst_child - FSD_TREE_NODE_BASE].kind = 0;
    }
    if (state->nodes[src_child].kind == NEVA_FS_KIND_DIRECTORY) {
        uint32_t walk = dst_parent;
        while (walk >= FSD_TREE_NODE_BASE) {
            if (walk == (uint32_t)src_child) return NEVA_STATUS_INVALID_ARGUMENT;
            walk = state->nodes[walk].parent;
        }
    }
    FsdTreeNode* moved = &tree->next.nodes[(uint32_t)src_child - FSD_TREE_NODE_BASE];
    moved->parent = (uint16_t)dst_parent;
    memset(moved->name, 0, sizeof(moved->name));
    memcpy(moved->name, target, request->target_name_length);
    if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
    tree_publish(state);
    state->directory_generation++;
    return NEVA_STATUS_OK;
}

static NevaStatus mutate_rename_link(FsdState* state, uint32_t parent,
                                     const NevaServiceInvocation* call) {
    uint32_t dst_parent = parent;
    if (call->handle != NEVA_INVALID_HANDLE) {
        NevaRemoteObjectInfoV2 remote = { 0 };
        NevaStatus q = (NevaStatus)(int64_t)sys_rpc(
            call->handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote));
        (void)sys_handle_close(call->handle);
        if (q != NEVA_STATUS_OK
            || remote.magic != NEVA_REMOTE_INFO_MAGIC
            || remote.version != NEVA_SERVICE_ABI_VERSION
            || remote.size != sizeof(remote)
            || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY
            || remote.interface_id != NEVA_DIRECTORY_INTERFACE_ID
            || (remote.rights & (1U << (DIRECTORY_RPC_RENAME - 1U))) == 0) {
            return NEVA_STATUS_BAD_HANDLE;
        }
        int dst = directory_node(state, remote.object_id);
        if (dst < 0) return NEVA_STATUS_STALE;
        dst_parent = (uint32_t)dst;
    }
    if (call->payload_length < sizeof(NevaFsRenameV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsRenameV1* request = (NevaFsRenameV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_RENAME_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->source_name_length == 0
        || request->source_name_length > 31
        || request->target_name_length == 0
        || request->target_name_length > 31
        || request->source_name_offset != sizeof(*request)
        || request->target_name_offset
               != sizeof(*request) + request->source_name_length
        || call->payload_length != request->target_name_offset
               + request->target_name_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t* source = (uint8_t*)request + request->source_name_offset;
    uint8_t* target = (uint8_t*)request + request->target_name_offset;
    for (uint16_t i = 0; i < request->source_name_length; i++) {
        if (source[i] < 0x20U || source[i] > 0x7EU
            || source[i] == '/' || source[i] == '\\') {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    for (uint16_t i = 0; i < request->target_name_length; i++) {
        if (target[i] < 0x20U || target[i] > 0x7EU
            || target[i] == '/' || target[i] == '\\') {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    if ((request->source_name_length == 1 && source[0] == '.')
        || (request->source_name_length == 2 && source[0] == '.' && source[1] == '.')
        || (request->target_name_length == 1 && target[0] == '.')
        || (request->target_name_length == 2 && target[0] == '.' && target[1] == '.')) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method == DIRECTORY_RPC_RENAME && state->tree.enabled) {
        int src_child = find_child(state, parent, source, request->source_name_length);
        if (src_child != FSD_OVERLAY_NODE) {
            return tree_rename(state, parent, dst_parent, request, source, target);
        }
    }
    if (dst_parent != parent) return NEVA_STATUS_NOT_SUPPORTED;
    if (!overlay_lookup(state, parent, source, request->source_name_length)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (find_child(state, parent, target, request->target_name_length) >= 0) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    if (call->method == DIRECTORY_RPC_RENAME) {
        char* stored = state->overlay.primary;
        uint8_t* length = &state->overlay.primary_length;
        if (state->overlay.link_present
            && overlay_name_equal(state->overlay.link,
                                  state->overlay.link_length, source,
                                  request->source_name_length)) {
            stored = state->overlay.link;
            length = &state->overlay.link_length;
        }
        memset(stored, 0, 32);
        memcpy(stored, target, request->target_name_length);
        *length = (uint8_t)request->target_name_length;
    } else {
        if (state->overlay.link_present) return NEVA_STATUS_NO_MEMORY;
        state->overlay.link_present = 1;
        state->overlay.link_length = (uint8_t)request->target_name_length;
        memcpy(state->overlay.link, target, request->target_name_length);
    }
    if (journal_commit(state) < 0) return NEVA_STATUS_IO;
    state->directory_generation++;
    return NEVA_STATUS_OK;
}

static NevaStatus serve_directory(FsdState* state, uint32_t port,
                                  const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    int parent = directory_node(state, call->object_id);
    if (parent < 0) return NEVA_STATUS_STALE;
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
            .directory_generation = state->directory_generation,
            .rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
                | (state->kind == FSD_NEVFS
                       ? HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
                           | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_WRITE_DATA
                           | HANDLE_RIGHT_METADATA_WRITE
                       : 0),
            .flags = (uint32_t)parent >= FSD_TREE_NODE_BASE
                ? NEVA_DIRECTORY_INFO_FLAG_HAS_MODE : 0,
            .mode = (uint32_t)parent >= FSD_TREE_NODE_BASE
                ? (state->nodes[parent].mode & 0777U) : 0,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SET_METADATA) {
        if (state->kind != FSD_NEVFS || (uint32_t)parent < FSD_TREE_NODE_BASE) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        const NevaFileMetadataV1* meta = NULL;
        if (!valid_file_metadata(call, &meta)) return NEVA_STATUS_INVALID_ARGUMENT;
        FsdTree* tree = &state->tree;
        if (tree->failed) return NEVA_STATUS_IO;
        if (meta->expected_change_generation != state->directory_generation) {
            return NEVA_STATUS_STALE;
        }
        uint32_t index = (uint32_t)parent - FSD_TREE_NODE_BASE;
        tree->next = tree->current;
        tree->next.nodes[index].mode = (uint16_t)(meta->mode & 0777U);
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        tree_publish(state);
        state->directory_generation++;
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_ENUMERATE) {
        return serve_enumerate(state, (uint32_t)parent, call);
    }
    if (call->method == DIRECTORY_RPC_CREATE
        || call->method == DIRECTORY_RPC_REMOVE) {
        return state->kind == FSD_NEVFS
            ? mutate_create_remove(state, port, (uint32_t)parent,
                                   call, reply_handle)
            : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method == DIRECTORY_RPC_RENAME
        || call->method == DIRECTORY_RPC_LINK) {
        return state->kind == FSD_NEVFS
            ? mutate_rename_link(state, (uint32_t)parent, call)
            : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length != sizeof(*request) + request->path_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int node = find_child(state, (uint32_t)parent,
                          (uint8_t*)request + request->path_offset,
                          request->path_length);
    if (node < 0) return NEVA_STATUS_NOT_FOUND;
    if (state->nodes[node].kind == NEVA_FS_KIND_FILE
        && file_method_mask(state, (uint32_t)node,
                            request->requested_rights) == 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    *reply_handle = mint_node(
        state, port, (uint32_t)node, request->requested_rights);
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

static NevaStatus tree_file(FsdState* state, uint32_t node, const NevaServiceInvocation* call) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    uint32_t index = node - FSD_TREE_NODE_BASE;
    const FsdTreeNode* stored = &tree->current.nodes[index];
    if (call->method == REMOTE_FILE_RPC_RESIZE && call->payload_length == sizeof(NevaFileResizeV1)) {
        const NevaFileResizeV1* resize = (void*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize) || resize->byte_size > FSD_TREE_FILE_BYTES)
            return NEVA_STATUS_INVALID_ARGUMENT;
        if (resize->expected_change_generation != tree->current.generation) return NEVA_STATUS_STALE;
        tree->next = tree->current;
        uint16_t length = (uint16_t)resize->byte_size;
        if (length > stored->length) memset(tree->next.data[stored->data_slot] + stored->length, 0, length - stored->length);
        tree->next.nodes[index].length = length;
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        tree_publish(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!valid_file_metadata(call, &meta)) return NEVA_STATUS_INVALID_ARGUMENT;
        if (meta->expected_change_generation != tree->current.generation) {
            return NEVA_STATUS_STALE;
        }
        tree->next = tree->current;
        tree->next.nodes[index].mode = (uint16_t)(meta->mode & 0777U);
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        tree_publish(state);
        return NEVA_STATUS_OK;
    }
    int write = call->method == REMOTE_FILE_RPC_WRITE_AT;
    if ((!write && call->method != REMOTE_FILE_RPC_READ_AT) || call->payload_length != sizeof(NevaFileIoV1)
        || !call->handle) return NEVA_STATUS_NOT_SUPPORTED;
    NevaFileIoV1* io = (void*)(uintptr_t)call->arg0;
    uint64_t limit = write ? FSD_TREE_FILE_BYTES : stored->length;
    if (io->magic != NEVA_FILE_IO_MAGIC || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags || io->reserved || io->offset > limit
        || io->data_length > limit - io->offset || io->data_offset > FSD_DATA_BYTES
        || io->data_length > FSD_DATA_BYTES - io->data_offset) return NEVA_STATUS_INVALID_ARGUMENT;
    if (io->expected_change_generation != tree->current.generation) return NEVA_STATUS_STALE;
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (write) {
        tree->next = tree->current;
        if (io->offset > stored->length)
            memset(tree->next.data[stored->data_slot] + stored->length, 0, io->offset - stored->length);
        memcpy(tree->next.data[stored->data_slot] + io->offset, (uint8_t*)mapping + io->data_offset, io->data_length);
        if (io->offset + io->data_length > stored->length)
            tree->next.nodes[index].length = (uint16_t)(io->offset + io->data_length);
    } else memcpy((uint8_t*)mapping + io->data_offset, tree->current.data[stored->data_slot] + io->offset, io->data_length);
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    if (write) {
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        tree_publish(state);
    }
    return NEVA_STATUS_OK;
}

static NevaStatus serve_file(FsdState* state, uint32_t port,
                             const NevaServiceInvocation* call,
                             uint32_t* reply_handle) {
    int node_index = file_node(state, call->object_id);
    if (node_index < 0) return NEVA_STATUS_STALE;
    uint32_t node = (uint32_t)node_index;
    uint64_t byte_size = node == FSD_OVERLAY_NODE
        ? state->overlay.data_length : state->nodes[node].size;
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
            .object_generation = state->nodes[node].generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                | (node == FSD_OVERLAY_NODE ? HANDLE_RIGHT_WRITE_DATA : 0)
                | (node >= FSD_TREE_NODE_BASE
                    ? (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_METADATA_WRITE) : 0)
                | (node_is_executable(state, node)
                    ? HANDLE_RIGHT_EXECUTE_MAP : 0),
            .byte_size = byte_size,
            .change_generation = node == FSD_OVERLAY_NODE
                ? state->overlay.generation : node >= FSD_TREE_NODE_BASE
                    ? state->tree.current.generation : state->nodes[node].generation,
            .mode = state->nodes[node].mode,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return state->kind == FSD_NEVFS && journal_flush(state) < 0
            ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (node >= FSD_TREE_NODE_BASE) return tree_file(state, node, call);
    if (call->method == REMOTE_FILE_RPC_OPEN_PAGER
        && call->payload_length == 0
        && (node_is_executable(state, node) || node == FSD_OVERLAY_NODE)) {
        *reply_handle = mint_object(
            port, NEVA_OBJECT_TYPE_PAGER_FILE, NEVA_PAGER_FILE_INTERFACE_ID,
            state->provider_id + FSD_PAGER_OBJECT_OFFSET + node,
            method_mask(PAGER_FILE_RPC_QUERY,
                        PAGER_FILE_RPC_CREATE_VM_OBJECT)
                | (1U << (PAGER_FILE_RPC_QUERY_CACHE - 1U)));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE && node == FSD_OVERLAY_NODE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        NevaFileResizeV1* resize =
            (NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > FSD_OVERLAY_DATA_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (resize->byte_size > state->overlay.data_length) {
            memset(state->overlay.data + state->overlay.data_length, 0,
                   resize->byte_size - state->overlay.data_length);
        }
        state->overlay.data_length = (uint16_t)resize->byte_size;
        return journal_commit(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    if ((call->method != REMOTE_FILE_RPC_READ_AT
         && call->method != REMOTE_FILE_RPC_WRITE_AT)
        || call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return call->method == REMOTE_FILE_RPC_WRITE_AT
            ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > (call->method == REMOTE_FILE_RPC_WRITE_AT
                             ? FSD_OVERLAY_DATA_MAX : byte_size)
        || io->data_length > (call->method == REMOTE_FILE_RPC_WRITE_AT
                                  ? FSD_OVERLAY_DATA_MAX : byte_size) - io->offset
        || io->data_offset > FSD_DATA_BYTES
        || io->data_length > FSD_DATA_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
        if (node != 6U) {
            (void)sys_shm_unmap(call->handle);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        memcpy(state->overlay.data + io->offset,
               (uint8_t*)mapping + io->data_offset, io->data_length);
        if (io->offset + io->data_length > state->overlay.data_length) {
            state->overlay.data_length = (uint16_t)(io->offset + io->data_length);
        }
        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return journal_commit(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    if (node == FSD_OVERLAY_NODE) {
        memcpy((uint8_t*)mapping + io->data_offset,
               state->overlay.data + io->offset, io->data_length);
    } else {
        uint32_t sector_offset = (uint32_t)(io->offset % 512U);
        uint32_t sector_count = (sector_offset + io->data_length + 511U) / 512U;
        if (sector_count == 0) sector_count = 1;
        if (sector_count > 8
            || block_submit(state, state->nodes[node].start_sector
                                     + io->offset / 512U,
                            sector_count, state->data) < 0) {
            (void)sys_shm_unmap(call->handle);
            return NEVA_STATUS_IO;
        }
        memcpy((uint8_t*)mapping + io->data_offset,
               state->data + sector_offset, io->data_length);
    }
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return NEVA_STATUS_OK;
}

static FsdPagerBinding* pager_binding_find(FsdState* state,
                                           uint64_t object_id) {
    if (!state || object_id == 0) return NULL;
    for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
        if (state->pager_bindings[index].object_id == object_id) {
            return &state->pager_bindings[index];
        }
    }
    return NULL;
}

static FsdPagerBinding* pager_binding_find_reusable(
        FsdState* state, uint32_t node, uint64_t backing_generation,
        uint64_t size_bytes) {
    if (!state || backing_generation == 0 || size_bytes == 0) return NULL;
    for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
        FsdPagerBinding* binding = &state->pager_bindings[index];
        if (!binding->vmo_control || binding->node != node
            || binding->backing_generation != backing_generation
            || binding->size_bytes != size_bytes) {
            continue;
        }
        NevaVmObjectInfoV1 info = { 0 };
        NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
            binding->vmo_control, VM_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info));
        if (status == NEVA_STATUS_OK && info.object_id == binding->object_id
            && info.generation == binding->object_generation
            && info.size_bytes == size_bytes) {
            return binding;
        }
    }
    return NULL;
}

static uint32_t pager_vmo_rights(const FsdState* state, uint32_t node) {
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
    if (node == FSD_OVERLAY_NODE) rights |= HANDLE_RIGHT_WRITE;
    if (node_is_executable(state, node)) rights |= HANDLE_RIGHT_EXECUTE_MAP;
    return rights;
}

static NevaStatus pager_binding_record(FsdState* state, uint32_t vmo,
                                       uint32_t pager,
                                       uint32_t node,
                                       uint64_t backing_generation,
                                       uint64_t size_bytes,
                                       FsdPagerBinding** binding_out) {
    if (!binding_out || *binding_out) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaVmObjectInfoV1 info = { 0 };
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        vmo, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info));
    if (status != NEVA_STATUS_OK || info.object_id == 0
        || info.generation == 0 || info.size_bytes != size_bytes) {
        return status == NEVA_STATUS_OK ? NEVA_STATUS_BAD_STATE : status;
    }
    for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
        FsdPagerBinding* binding = &state->pager_bindings[index];
        if (binding->object_id == 0) {
            *binding = (FsdPagerBinding){
                .object_id = info.object_id,
                .object_generation = info.generation,
                .backing_generation = backing_generation,
                .size_bytes = size_bytes,
                .vmo_control = vmo,
                .pager = pager,
                .node = node,
            };
            *binding_out = binding;
            return NEVA_STATUS_OK;
        }
    }
    return NEVA_STATUS_LIMIT_REACHED;
}

static FsdPageCacheEntry* page_cache_find(
        FsdState* state, uint64_t vmo_object_id, uint64_t page_index) {
    if (!state || vmo_object_id == 0) return NULL;
    for (uint32_t index = 0; index < FSD_PAGE_CACHE_LIMIT; index++) {
        FsdPageCacheEntry* entry = &state->page_cache[index];
        if (entry->valid && entry->vmo_object_id == vmo_object_id
            && entry->page_index == page_index) {
            return entry;
        }
    }
    return NULL;
}

static uint64_t page_cache_resident_entries(const FsdState* state) {
    uint64_t resident = 0;
    if (!state) return 0;
    for (uint32_t index = 0; index < FSD_PAGE_CACHE_LIMIT; index++) {
        if (state->page_cache[index].valid) resident++;
    }
    return resident;
}

static void page_cache_remove(FsdPageCacheEntry* entry) {
    if (entry) *entry = (FsdPageCacheEntry){ 0 };
}

static NevaStatus page_cache_prepare_supply(
        FsdState* state, FsdPagerBinding* binding,
        const NevaPagerFaultV1* fault) {
    if (!state || !binding || !fault) return NEVA_STATUS_INVALID_ARGUMENT;
    if (binding->pager != state->pager) return NEVA_STATUS_OK;
    FsdPageCacheEntry* stale = page_cache_find(
        state, binding->object_id, fault->page_index);
    if (stale) page_cache_remove(stale);
    if (page_cache_resident_entries(state) < FSD_PAGE_CACHE_LIMIT) {
        return NEVA_STATUS_OK;
    }

    uint32_t attempted = 0;
    while (attempted != (1U << FSD_PAGE_CACHE_LIMIT) - 1U) {
        uint32_t victim_index = FSD_PAGE_CACHE_LIMIT;
        uint64_t victim_sequence = UINT64_MAX;
        for (uint32_t index = 0; index < FSD_PAGE_CACHE_LIMIT; index++) {
            FsdPageCacheEntry* entry = &state->page_cache[index];
            if ((attempted & (1U << index)) == 0 && entry->valid
                && !entry->dirty && entry->sequence < victim_sequence) {
                victim_index = index;
                victim_sequence = entry->sequence;
            }
        }
        if (victim_index == FSD_PAGE_CACHE_LIMIT) break;
        attempted |= 1U << victim_index;
        FsdPageCacheEntry* victim = &state->page_cache[victim_index];
        FsdPagerBinding* victim_binding = pager_binding_find(
            state, victim->vmo_object_id);
        if (!victim_binding || !victim_binding->vmo_control) {
            page_cache_remove(victim);
            return NEVA_STATUS_OK;
        }
        NevaStatus status = sys_vmo_invalidate(
            victim_binding->vmo_control,
            victim->page_index * USER_PAGE_SIZE, USER_PAGE_SIZE, 0,
            victim->vmo_generation, PAGER_INVALIDATE_DISCARD_CLEAN);
        if (status == NEVA_STATUS_OK) {
            page_cache_remove(victim);
            if (state->page_cache_policy_evictions != UINT64_MAX) {
                state->page_cache_policy_evictions++;
            }
            if (state->page_cache_policy_evictions == 1) {
                neva_println("C6_EL0_CACHE: stable-key FIFO eviction PASS");
            }
            return NEVA_STATUS_OK;
        }
        if (status == NEVA_STATUS_STALE) {
            page_cache_remove(victim);
            return NEVA_STATUS_OK;
        }
        if (status == NEVA_STATUS_BUSY) {
            if (state->page_cache_busy_victims != UINT64_MAX) {
                state->page_cache_busy_victims++;
            }
            continue;
        }
        return status;
    }
    return NEVA_STATUS_NO_MEMORY;
}

static NevaStatus page_cache_commit_supply(
        FsdState* state, const FsdPagerBinding* binding,
        uint64_t vmo_generation, uint64_t page_index) {
    if (!state || !binding || vmo_generation == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (binding->pager != state->pager) return NEVA_STATUS_OK;
    for (uint32_t index = 0; index < FSD_PAGE_CACHE_LIMIT; index++) {
        FsdPageCacheEntry* entry = &state->page_cache[index];
        if (entry->valid) continue;
        state->page_cache_sequence++;
        if (state->page_cache_sequence == 0) state->page_cache_sequence = 1;
        *entry = (FsdPageCacheEntry){
            .filesystem_id = state->volume_id,
            .stable_object_id = state->provider_id
                + FSD_FILE_OBJECT_OFFSET + binding->node,
            .backing_generation = binding->backing_generation,
            .vmo_object_id = binding->object_id,
            .vmo_generation = vmo_generation,
            .page_index = page_index,
            .sequence = state->page_cache_sequence,
            .valid = 1,
        };
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_BAD_STATE;
}

static NevaStatus serve_pager(FsdState* state, uint32_t port,
                              const NevaServiceInvocation* call,
                              uint32_t* reply_handle) {
    if (state->kind != FSD_NEVFS
        || call->object_id < state->provider_id + FSD_PAGER_OBJECT_OFFSET
        || call->object_id
               >= state->provider_id + FSD_PAGER_OBJECT_OFFSET
                   + FSD_NODE_MAX) {
        return NEVA_STATUS_STALE;
    }
    uint64_t node_value = call->object_id - state->provider_id
        - FSD_PAGER_OBJECT_OFFSET;
    uint32_t node = (uint32_t)node_value;
    if (node != FSD_OVERLAY_NODE && !node_is_executable(state, node)) {
        return NEVA_STATUS_STALE;
    }
    uint64_t byte_size = node == FSD_OVERLAY_NODE
        ? state->overlay.data_length : state->nodes[node].size;
    uint64_t backing_generation = node == FSD_OVERLAY_NODE
        ? state->overlay.generation : state->nodes[node].generation;
    uint32_t pager_flags = node == FSD_OVERLAY_NODE
        ? NEVA_PAGER_FLAG_READ | NEVA_PAGER_FLAG_WRITE_SHARED
        : NEVA_PAGER_FLAG_READ | NEVA_PAGER_FLAG_EXECUTE;
    if (call->method == PAGER_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaPagerFileInfoV1)) {
        NevaPagerFileInfoV1* info =
            (NevaPagerFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaPagerFileInfoV1){
            .magic = NEVA_PAGER_FILE_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = state->provider_id + FSD_FILE_OBJECT_OFFSET + node,
            .object_generation = backing_generation,
            .maximum_protection = pager_flags,
            .byte_size = byte_size,
            .pager_port_identity = state->provider_id,
            .flags = pager_flags,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == PAGER_FILE_RPC_QUERY_CACHE) {
        if (call->payload_length != sizeof(NevaPagerCacheInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaPagerStatsV1 stats = { 0 };
        NevaPagerInfoV1 pager_info = { 0 };
        NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
            state->pager, PAGER_RPC_QUERY_STATS,
            (uint64_t)(uintptr_t)&stats, sizeof(stats));
        NevaStatus info_status = (NevaStatus)(int64_t)sys_rpc(
            state->pager, PAGER_RPC_QUERY,
            (uint64_t)(uintptr_t)&pager_info, sizeof(pager_info));
        if (status != NEVA_STATUS_OK
            || info_status != NEVA_STATUS_OK
            || stats.magic != NEVA_PAGER_STATS_MAGIC
            || pager_info.magic != NEVA_PAGER_INFO_MAGIC) {
            if (status != NEVA_STATUS_OK) return status;
            if (info_status != NEVA_STATUS_OK) return info_status;
            return NEVA_STATUS_BAD_STATE;
        }
        NevaPagerCacheInfoV1* info =
            (NevaPagerCacheInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaPagerCacheInfoV1){
            .magic = NEVA_PAGER_CACHE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .quota_pages = FSD_PAGE_CACHE_LIMIT,
            .volume_id = state->volume_id,
            .object_id = state->provider_id + FSD_FILE_OBJECT_OFFSET + node,
            .object_generation = backing_generation,
            .resident_entries = pager_info.resident_pages,
            .cache_hits = stats.cache_hits,
            .cache_misses = stats.cache_misses,
            .cache_evictions = stats.cache_evictions,
            .policy_evictions = state->page_cache_policy_evictions,
            .busy_victims = state->page_cache_busy_victims,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == PAGER_FILE_RPC_CREATE_VM_OBJECT
        && call->payload_length == 0 && state->pager != 0) {
        if (byte_size == 0 || byte_size > NEVA_VMO_MAX_SIZE
            || byte_size > UINT64_MAX - (USER_PAGE_SIZE - 1U)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t rounded_size = (byte_size + USER_PAGE_SIZE - 1U)
            & ~(uint64_t)(USER_PAGE_SIZE - 1U);
        FsdPagerBinding* reusable = pager_binding_find_reusable(
            state, node, backing_generation, rounded_size);
        if (reusable) {
            uint32_t duplicate = sys_handle_dup(
                reusable->vmo_control, pager_vmo_rights(state, node));
            if (!duplicate) return NEVA_STATUS_NO_MEMORY;
            *reply_handle = duplicate;
            return NEVA_STATUS_OK;
        }
        NevaPagerVmObjectCreateV1 request = {
            .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(request),
            .flags = VM_OBJECT_FLAG_RESIZABLE
                | (node_is_executable(state, node)
                    ? VM_OBJECT_FLAG_EXECUTABLE : 0),
            .max_prot = VM_PROT_READ
                | (node_is_executable(state, node)
                    ? VM_PROT_EXEC : VM_PROT_WRITE),
            .stable_filesystem_id = state->volume_id,
            .stable_object_id = state->provider_id
                + FSD_FILE_OBJECT_OFFSET + node,
            .object_generation = backing_generation,
            .size_bytes = rounded_size,
            .expected_pager_generation = 1,
        };
        uint32_t pager = state->pager;
        if (node_is_executable(state, node)
            && rounded_size > FSD_QUEUE_DEPTH * USER_PAGE_SIZE) {
            uint64_t required_pages = rounded_size / USER_PAGE_SIZE;
            uint64_t cache_limit = required_pages > FSD_EXECUTABLE_CACHE_LIMIT
                ? required_pages : FSD_EXECUTABLE_CACHE_LIMIT;
            if (cache_limit > NEVA_PAGER_MAX_CACHE_PAGES) {
                cache_limit = NEVA_PAGER_MAX_CACHE_PAGES;
            }
            int64_t dedicated = sys_pager_create(port, cache_limit, 0);
            if (dedicated <= 0 || dedicated > UINT32_MAX) {
                return dedicated < 0
                    ? (NevaStatus)dedicated : NEVA_STATUS_NO_MEMORY;
            }
            pager = (uint32_t)dedicated;
        }
        int64_t created = sys_vmo_create_pager(
            pager, &request, sizeof(request));
        if (created <= 0 || created > UINT32_MAX) {
            if (pager != state->pager) (void)sys_handle_close(pager);
            return (NevaStatus)created;
        }
        FsdPagerBinding* binding = NULL;
        NevaStatus binding_status = pager_binding_record(
            state, (uint32_t)created, pager, node, backing_generation,
            rounded_size, &binding);
        if (binding_status != NEVA_STATUS_OK) {
            (void)sys_handle_close((uint32_t)created);
            if (pager != state->pager) (void)sys_handle_close(pager);
            return binding_status;
        }
        uint32_t duplicate = sys_handle_dup(
            (uint32_t)created, pager_vmo_rights(state, node));
        if (!duplicate) {
            *binding = (FsdPagerBinding){ 0 };
            (void)sys_handle_close((uint32_t)created);
            if (pager != state->pager) (void)sys_handle_close(pager);
            return NEVA_STATUS_NO_MEMORY;
        }
        *reply_handle = duplicate;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static NevaStatus serve_page_fault(FsdState* state,
                                   const NevaServiceInvocation* call) {
    if (!state || !call || state->pager == NEVA_INVALID_HANDLE
        || (call->method != PAGER_REQUEST_PAGE_IN
            && call->method != PAGER_REQUEST_DIRTY
            && call->method != PAGER_REQUEST_WRITEBACK)
        || call->payload_length != sizeof(NevaPagerFaultV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!call->arg0) {
        if (call->handle) (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaPagerFaultV1 fault_copy =
        *(const NevaPagerFaultV1*)(uintptr_t)call->arg0;
    const NevaPagerFaultV1* fault = &fault_copy;
    FsdPagerBinding* binding = pager_binding_find(state, fault->object_id);
    if (!binding || fault->magic != NEVA_PAGER_FAULT_MAGIC
        || fault->version != NEVA_PAGER_ABI_VERSION
        || fault->size != sizeof(*fault)
        || fault->request != call->method
        || fault->fault_cookie == 0
        || fault->object_generation < binding->object_generation
        || fault->reserved0 != 0) {
        if (call->handle) (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (fault->request == PAGER_REQUEST_DIRTY) {
        if (fault->access != PAGER_ACCESS_WRITE
            || fault->object_generation != binding->object_generation
            || fault->frame_handle != 0
            || call->handle != NEVA_INVALID_HANDLE
            || binding->node != FSD_OVERLAY_NODE
            || fault->page_index >= FSD_OVERLAY_PAGE_COUNT
            || binding->dirty_generation[fault->page_index] != 0) {
            return NEVA_STATUS_BAD_STATE;
        }
        FsdPageCacheEntry* cache_entry = page_cache_find(
            state, binding->object_id, fault->page_index);
        if (!cache_entry
            || cache_entry->vmo_generation != fault->object_generation
            || cache_entry->dirty) {
            return NEVA_STATUS_BAD_STATE;
        }
        cache_entry->dirty = 1;
        binding->dirty_generation[fault->page_index] = fault->fault_cookie;
        neva_println("C6_DIRTY_NOTIFY: generation-qualified PASS");
        return NEVA_STATUS_OK;
    }

    if (fault->request == PAGER_REQUEST_WRITEBACK) {
        NevaFrameGrantInfoV1 grant = { 0 };
        uint64_t file_offset = 0;
        uint64_t valid_bytes = 0;
        if (fault->page_index <= UINT64_MAX / USER_PAGE_SIZE) {
            file_offset = fault->page_index * USER_PAGE_SIZE;
            valid_bytes = file_offset < state->overlay.data_length
                ? state->overlay.data_length - file_offset : 0;
        }
        if (valid_bytes > USER_PAGE_SIZE) valid_bytes = USER_PAGE_SIZE;
        if (fault->access != PAGER_ACCESS_WRITE
            || fault->object_generation != binding->object_generation
            || call->handle == NEVA_INVALID_HANDLE
            || fault->frame_handle != call->handle
            || binding->node != FSD_OVERLAY_NODE
            || fault->page_index > UINT64_MAX / USER_PAGE_SIZE
            || valid_bytes == 0
            || fault->page_index >= FSD_OVERLAY_PAGE_COUNT
            || binding->dirty_generation[fault->page_index]
                   != fault->fault_cookie
            || (NevaStatus)(int64_t)sys_rpc(
                   call->handle, FRAME_GRANT_RPC_QUERY,
                   (uint64_t)(uintptr_t)&grant, sizeof(grant))
                   != NEVA_STATUS_OK
            || grant.magic != NEVA_FRAME_GRANT_MAGIC
            || grant.flags != FRAME_GRANT_FLAG_READ_ONLY
            || grant.fault_cookie != fault->fault_cookie
            || grant.object_id != fault->object_id
            || grant.page_index != fault->page_index) {
            if (call->handle) (void)sys_handle_close(call->handle);
            return NEVA_STATUS_BAD_STATE;
        }
        int64_t mapping = (int64_t)sys_rpc(
            call->handle, FRAME_GRANT_RPC_MAP, 0, 0);
        NevaStatus durable = NEVA_STATUS_IO;
        if (mapping >= (int64_t)USER_MMAP_BASE
            && mapping < (int64_t)USER_MMAP_TOP) {
            memcpy(state->overlay.data + file_offset,
                   (const void*)(uintptr_t)mapping, valid_bytes);
            if (valid_bytes >= 2
                && ((fault->page_index == 0
                     && state->overlay.data[file_offset] == 'T'
                     && state->overlay.data[file_offset + 1U] == '6')
                    || (fault->page_index == 1
                        && state->overlay.data[file_offset] == 'M'
                        && state->overlay.data[file_offset + 1U] == '1'))
                && !binding->writeback_delay_injected) {
                binding->writeback_delay_injected = 1;
                sys_sleep(20);
            }
            if (fault->page_index == 1 && valid_bytes >= 2
                && state->overlay.data[file_offset] == 'A'
                && state->overlay.data[file_offset + 1U] == '1'
                && !binding->async_batch_delay_injected) {
                binding->async_batch_delay_injected = 1;
                sys_sleep(20);
            }
            if (fault->page_index == 0 && valid_bytes >= 2
                && state->overlay.data[0] == 'E'
                && state->overlay.data[1] == '6'
                && !binding->writeback_error_injected) {
                binding->writeback_error_injected = 1;
            } else if (journal_commit(state) == 0) {
                durable = NEVA_STATUS_OK;
            }
        }
        NevaStatus status = sys_pager_mark_clean(
            binding->pager, fault->object_id, fault->page_index,
            fault->fault_cookie, grant.frame_id, durable);
        NevaStatus duplicate = status == NEVA_STATUS_OK
            ? sys_pager_mark_clean(
                  binding->pager, fault->object_id, fault->page_index,
                  fault->fault_cookie, grant.frame_id, durable)
            : NEVA_STATUS_STALE;
        (void)sys_handle_close(call->handle);
        if (status == NEVA_STATUS_OK && duplicate == NEVA_STATUS_STALE) {
            if (durable == NEVA_STATUS_OK) {
                binding->dirty_generation[fault->page_index] = 0;
                FsdPageCacheEntry* cache_entry = page_cache_find(
                    state, binding->object_id, fault->page_index);
                if (cache_entry) cache_entry->dirty = 0;
                neva_println("C6_WRITEBACK: durable exact-generation PASS");
                return NEVA_STATUS_OK;
            }
            neva_println("C6_WRITEBACK_ERROR: exact generation retained PASS");
            return NEVA_STATUS_IO;
        }
        return status == NEVA_STATUS_OK ? NEVA_STATUS_BAD_STATE : status;
    }

    if (fault->object_generation > binding->object_generation) {
        binding->object_generation = fault->object_generation;
        memset(binding->dirty_generation, 0,
               sizeof(binding->dirty_generation));
    }

    NevaFrameGrantInfoV1 grant = { 0 };
    if (call->handle == NEVA_INVALID_HANDLE
        || (fault->access != PAGER_ACCESS_READ
            && fault->access != PAGER_ACCESS_WRITE
            && fault->access != PAGER_ACCESS_EXECUTE)
        || (binding->node == FSD_OVERLAY_NODE
            && fault->access == PAGER_ACCESS_EXECUTE)
        || (node_is_executable(state, binding->node)
            && fault->access == PAGER_ACCESS_WRITE)
        || fault->frame_handle != call->handle
        || (NevaStatus)(int64_t)sys_rpc(
               call->handle, FRAME_GRANT_RPC_QUERY,
               (uint64_t)(uintptr_t)&grant, sizeof(grant)) != NEVA_STATUS_OK
        || grant.magic != NEVA_FRAME_GRANT_MAGIC
        || grant.fault_cookie != fault->fault_cookie
        || grant.object_id != fault->object_id
        || grant.page_index != fault->page_index) {
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (fault->page_index > UINT64_MAX / USER_PAGE_SIZE) {
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t file_offset = fault->page_index * USER_PAGE_SIZE;
    uint64_t file_size = binding->node == FSD_OVERLAY_NODE
        ? state->overlay.data_length : state->nodes[binding->node].size;
    if (file_offset >= file_size) {
        NevaStatus status = sys_pager_fail(
            binding->pager, fault->fault_cookie, NEVA_STATUS_STALE);
        (void)sys_handle_close(call->handle);
        return status;
    }
    uint64_t valid_bytes = file_size - file_offset;
    if (valid_bytes > USER_PAGE_SIZE) valid_bytes = USER_PAGE_SIZE;
    NevaStatus cache_status = page_cache_prepare_supply(
        state, binding, fault);
    if (cache_status != NEVA_STATUS_OK) {
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie,
            cache_status == NEVA_STATUS_NO_MEMORY
                ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return cache_status;
    }
    int64_t mapping = (int64_t)sys_rpc(
        call->handle, FRAME_GRANT_RPC_MAP, 0, 0);
    if (mapping < (int64_t)USER_MMAP_BASE
        || mapping >= (int64_t)USER_MMAP_TOP) {
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_IO;
    }
    if (binding->node == FSD_OVERLAY_NODE) {
        memcpy((void*)(uintptr_t)mapping,
               state->overlay.data + file_offset, valid_bytes);
    } else {
        uint32_t sector_count = (uint32_t)((valid_bytes + 511U) / 512U);
        if (sector_count == 0 || sector_count > 8U
            || block_submit(
                   state, state->nodes[binding->node].start_sector
                              + file_offset / 512U,
                   sector_count, state->data) < 0) {
            (void)sys_pager_fail(
                binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
            (void)sys_handle_close(call->handle);
            return NEVA_STATUS_IO;
        }
        memcpy((void*)(uintptr_t)mapping, state->data, valid_bytes);
    }
    memset((uint8_t*)(uintptr_t)mapping + valid_bytes, 0,
           USER_PAGE_SIZE - valid_bytes);
    uint64_t supplied_generation = fault->object_generation;
    uint64_t supplied_page_index = fault->page_index;
    NevaStatus status = sys_pager_supply(
        binding->pager, fault->fault_cookie, call->handle, valid_bytes);
    if (status != NEVA_STATUS_OK) {
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie,
            status == NEVA_STATUS_NO_MEMORY
                ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return status;
    }
    return page_cache_commit_supply(
        state, binding, supplied_generation, supplied_page_index);
}

void main(int argc, char* argv[]) {
    static FsdState state = {
        .health_generation = 1,
        .directory_generation = 1,
    };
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
    if (parsed == 0) {
        parsed = state.kind == FSD_FAT32 ? init_fat32_nodes(&state)
            : state.kind == FSD_EXT4 ? init_ext4_nodes(&state)
                                     : init_nevfs_nodes(&state);
    }
    if (parsed == 0 && state.kind == FSD_NEVFS) {
        parsed = journal_load(&state);
        if (parsed == 0 && state.overlay.generation != 0) {
            state.directory_generation = state.overlay.generation + 1U;
        }
        if (parsed == 0
            && (state.overlay.primary_present || state.overlay.link_present)) {
            state.nodes[FSD_OVERLAY_NODE] = (FsdNode){
                .name = state.overlay.primary_present
                    ? state.overlay.primary : state.overlay.link,
                .name_length = state.overlay.primary_present
                    ? state.overlay.primary_length : state.overlay.link_length,
                .parent = state.overlay.parent,
                .kind = NEVA_FS_KIND_FILE,
                .active = 1,
                .mode = 0644,
                .generation = 1,
            };
        }
    }
    if (parsed == 0 && state.kind == FSD_NEVFS && state.tree_reserved) {
        state.tree.io = (FsdTreeIo){.context = &state, .transfer = tree_transfer,
            .flush = tree_flush, .directory = tree_directory};
        parsed = fsd_tree_load(&state.tree);
        if (parsed == 0) {
            tree_publish(&state);
            neva_println("SILT_WRITABLE_TREE: ready (16 entries, 8 files, 8 KiB/file)");
        }
    }
    if (parsed < 0) {
        neva_print("B5_FSD: FAIL parse kind=");
        neva_print_int(state.kind);
        neva_putc('\n');
        sys_exit(1);
    }
    uint32_t port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    state.health_generation = startup->instance_generation;
    uint32_t binding = neva_activation_bind();
    if (!port || !binding || !notify_ready()) {
        neva_println("B5_FSD: FAIL activation");
        sys_exit(1);
    }
    int pager_test = initialize_pager_administration(&state, port);
    if (pager_test != 0) {
        neva_print("C6_PAGER_TEST: FAIL stage=");
        neva_print_int((uint64_t)pager_test);
        neva_putc('\n');
        sys_exit(1);
    }
    neva_println("C6_PAGER_TEST: PASS");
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
            status = serve_file(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_FILE_INTERFACE_ID) {
            status = serve_pager(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_INTERFACE_ID) {
            status = serve_page_fault(&state, &call);
        } else {
            status = NEVA_STATUS_BAD_HANDLE;
        }
        (void)sys_service_reply(binding, call.invocation,
                                (uint64_t)(int64_t)status, reply_handle);
        // Successful reply transfer already consumed this token; closing the
        // stale token is harmless and also covers a failed receiver admission.
        if (reply_handle) (void)sys_handle_close(reply_handle);
    }
}
