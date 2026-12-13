#include "filesystem_service_format.h"

#include <stdbool.h>

static uint16_t read_le16(const uint8_t* bytes) {
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t read_le64(const uint8_t* bytes) {
    return (uint64_t)read_le32(bytes)
        | ((uint64_t)read_le32(bytes + 4) << 32);
}

static bool range_exact(size_t size, uint32_t offset, uint32_t length,
                        size_t expected_offset) {
    return offset == expected_offset && length <= size - expected_offset
        && expected_offset + length == size;
}

static bool reserved_zero(const uint8_t* bytes, size_t offset, size_t length) {
    for (size_t index = 0; index < length; index++) {
        if (bytes[offset + index] != 0) return false;
    }
    return true;
}

static bool path_valid(const uint8_t* path, size_t length,
                       bool single_component) {
    if (length == 0 || length > NEVA_FS_PATH_MAX) return false;
    size_t component_start = 0;
    size_t component_length = 0;
    bool saw_component = false;

    for (size_t index = 0; index <= length; index++) {
        uint8_t byte = index == length ? (uint8_t)'/' : path[index];
        if (byte == 0 || byte == '\\' || byte < 0x20 || byte > 0x7e) {
            return false;
        }
        if (byte != '/') {
            if (component_length == 0) component_start = index;
            component_length++;
            if (component_length > NEVA_FS_COMPONENT_MAX) return false;
            continue;
        }
        if (component_length == 0) {
            if (single_component && index != length) return false;
            continue;
        }
        if ((component_length == 1 && path[component_start] == '.')
            || (component_length == 2 && path[component_start] == '.'
                && path[component_start + 1] == '.')) {
            if (component_length == 2 || single_component) return false;
        } else {
            saw_component = true;
        }
        if (single_component && index != length) return false;
        component_length = 0;
    }
    return saw_component;
}

NevaStatus filesystem_service_decode_resolve(
    const uint8_t* bytes, size_t size, NevaFsResolveV1* output) {
    if (!bytes || !output || size < sizeof(*output)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint16_t path_length = read_le16(bytes + 16);
    uint32_t path_offset = read_le32(bytes + 12);
    if (read_le32(bytes) != NEVA_RESOLVE_MAGIC
        || read_le16(bytes + 4) != NEVA_FILESYSTEM_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(*output)
        || !range_exact(size, path_offset, path_length, sizeof(*output))
        || read_le16(bytes + 18) != 0
        || (read_le32(bytes + 20) & ~NEVA_RESOLVE_FLAGS_MASK) != 0
        || (read_le32(bytes + 24) & ~NEVA_OPEN_FLAGS_MASK) != 0
        || (read_le32(bytes + 28) & ~HANDLE_RIGHT_KNOWN_MASK) != 0
        || !reserved_zero(bytes, 40, 16)
        || !path_valid(bytes + path_offset, path_length, false)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*output),
        .start_handle = read_le32(bytes + 8),
        .path_offset = path_offset,
        .path_length = path_length,
        .resolve_flags = read_le32(bytes + 20),
        .open_flags = read_le32(bytes + 24),
        .requested_rights = read_le32(bytes + 28),
        .expected_namespace_generation = read_le32(bytes + 32),
    };
    return NEVA_STATUS_OK;
}

NevaStatus filesystem_service_decode_mutation(
    const uint8_t* bytes, size_t size, NevaFsMutationV1* output) {
    if (!bytes || !output || size < sizeof(*output)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t name_offset = read_le32(bytes + 12);
    uint16_t name_length = read_le16(bytes + 16);
    uint16_t kind = read_le16(bytes + 18);
    uint32_t flags = read_le32(bytes + 20);
    uint16_t owner_uid = read_le16(bytes + 36);
    uint16_t owner_gid = read_le16(bytes + 38);
    if (read_le32(bytes) != NEVA_MUTATION_MAGIC
        || read_le16(bytes + 4) != NEVA_FILESYSTEM_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(*output)
        || !range_exact(size, name_offset, name_length, sizeof(*output))
        || kind < NEVA_FS_KIND_FILE || kind > NEVA_FS_KIND_DEVICE
        || (flags & ~NEVA_MUTATION_FLAGS_MASK) != 0
        || (read_le32(bytes + 24) & ~HANDLE_RIGHT_KNOWN_MASK) != 0
        || ((flags & NEVA_MUTATION_FLAG_SET_OWNER) == 0
            && (owner_uid != 0 || owner_gid != 0))
        || !reserved_zero(bytes, 40, 16)
        || !path_valid(bytes + name_offset, name_length, true)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*output),
        .directory_handle = read_le32(bytes + 8),
        .name_offset = name_offset,
        .name_length = name_length,
        .kind = kind,
        .flags = flags,
        .requested_rights = read_le32(bytes + 24),
        .mode = read_le32(bytes + 28),
        .expected_directory_generation = read_le32(bytes + 32),
        .owner_uid = owner_uid,
        .owner_gid = owner_gid,
    };
    return NEVA_STATUS_OK;
}

NevaStatus filesystem_service_decode_rename(
    const uint8_t* bytes, size_t size, NevaFsRenameV1* output) {
    if (!bytes || !output || size < sizeof(*output)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t source_offset = read_le32(bytes + 12);
    uint16_t source_length = read_le16(bytes + 16);
    uint32_t target_offset = read_le32(bytes + 24);
    uint16_t target_length = read_le16(bytes + 28);
    if (read_le32(bytes) != NEVA_RENAME_MAGIC
        || read_le16(bytes + 4) != NEVA_FILESYSTEM_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(*output)
        || source_offset != sizeof(*output)
        || source_length == 0 || source_length > size - source_offset
        || target_offset != source_offset + source_length
        || target_length == 0 || target_length > size - target_offset
        || target_offset + target_length != size
        || read_le16(bytes + 18) != 0 || read_le16(bytes + 30) != 0
        || read_le32(bytes + 40) != 0 || read_le32(bytes + 44) != 0
        || read_le64(bytes + 48) != 0
        || !path_valid(bytes + source_offset, source_length, true)
        || !path_valid(bytes + target_offset, target_length, true)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = (NevaFsRenameV1){
        .magic = NEVA_RENAME_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*output),
        .source_directory_handle = read_le32(bytes + 8),
        .source_name_offset = source_offset,
        .source_name_length = source_length,
        .target_directory_handle = read_le32(bytes + 20),
        .target_name_offset = target_offset,
        .target_name_length = target_length,
        .source_generation = read_le32(bytes + 32),
        .target_generation = read_le32(bytes + 36),
    };
    return NEVA_STATUS_OK;
}

NevaStatus filesystem_service_decode_file_io(
    const uint8_t* bytes, size_t size, NevaFileIoV1* output) {
    if (!bytes || !output || size != sizeof(*output)
        || read_le32(bytes) != NEVA_FILE_IO_MAGIC
        || read_le16(bytes + 4) != NEVA_FILESYSTEM_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(*output)
        || read_le32(bytes + 28) != 0
        || read_le32(bytes + 24) > NEVA_FS_IO_REGION_MAX
        || (read_le32(bytes + 24) != 0 && read_le32(bytes + 16) == 0)
        || read_le32(bytes + 20) > UINT32_MAX - read_le32(bytes + 24)
        || read_le64(bytes + 48) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = (NevaFileIoV1){
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*output),
        .offset = read_le64(bytes + 8),
        .data_region_handle = read_le32(bytes + 16),
        .data_offset = read_le32(bytes + 20),
        .data_length = read_le32(bytes + 24),
        .expected_change_generation = read_le64(bytes + 32),
        .absolute_deadline_ns = read_le64(bytes + 40),
    };
    return NEVA_STATUS_OK;
}

NevaStatus filesystem_service_decode_enumerate(
    const uint8_t* bytes, size_t size, NevaDirectoryEnumerateV1* output) {
    if (!bytes || !output || size != sizeof(*output)
        || read_le32(bytes) != NEVA_DIRECTORY_ENUM_MAGIC
        || read_le16(bytes + 4) != NEVA_FILESYSTEM_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(*output)
        || read_le16(bytes + 28) > NEVA_FS_ENUM_MAX
        || read_le16(bytes + 30) != 0
        || read_le32(bytes + 40) > NEVA_FS_IO_REGION_MAX
        || (read_le32(bytes + 40) != 0 && read_le32(bytes + 32) == 0)
        || read_le32(bytes + 36) > UINT32_MAX - read_le32(bytes + 40)
        || (read_le32(bytes + 44) & ~NEVA_ENUM_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = (NevaDirectoryEnumerateV1){
        .magic = NEVA_DIRECTORY_ENUM_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*output),
        .provider_id = read_le64(bytes + 8),
        .directory_id = read_le64(bytes + 16),
        .directory_generation = read_le32(bytes + 24),
        .entry_capacity = read_le16(bytes + 28),
        .data_region_handle = read_le32(bytes + 32),
        .data_offset = read_le32(bytes + 36),
        .data_length = read_le32(bytes + 40),
        .flags = read_le32(bytes + 44),
        .cookie = read_le64(bytes + 48),
    };
    return NEVA_STATUS_OK;
}
