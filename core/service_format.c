#include "service_format.h"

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

static bool name_byte(uint8_t byte) {
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z')
        || (byte >= '0' && byte <= '9') || byte == '.' || byte == '_'
        || byte == '-';
}

static bool argument_region_valid(const uint8_t* bytes, uint32_t length,
                                  uint16_t expected_count) {
    uint16_t count = 0;
    uint32_t start = 0;
    for (uint32_t index = 0; index < length; index++) {
        uint8_t byte = bytes[index];
        if (byte == 0) {
            if (index == start || count == UINT16_MAX) return false;
            count++;
            start = index + 1;
        } else if (byte < 0x20 || byte > 0x7e) {
            return false;
        }
    }
    return start == length && count == expected_count;
}

static bool names_equal(const uint8_t* bytes, uint32_t left_offset,
                        uint16_t left_length, uint32_t right_offset,
                        uint16_t right_length) {
    if (left_length != right_length) return false;
    for (uint16_t index = 0; index < left_length; index++) {
        if (bytes[left_offset + index] != bytes[right_offset + index]) {
            return false;
        }
    }
    return true;
}

NevaStatus service_spawn_binding_at(const NevaSpawnSpecView* view,
                                    uint16_t index,
                                    NevaSpawnHandleV1* output) {
    if (!view || !view->bytes || !output
        || index >= view->header.binding_count) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const uint8_t* record = view->bytes + view->header.bindings_offset
        + (size_t)index * sizeof(NevaSpawnHandleV1);
    *output = (NevaSpawnHandleV1){
        .source_handle = read_le32(record),
        .requested_rights = read_le32(record + 4),
        .handle_flags = read_le32(record + 8),
        .transfer = record[12],
        .name_length = read_le16(record + 14),
        .name_offset = read_le32(record + 16),
    };
    return NEVA_STATUS_OK;
}

NevaStatus service_spawn_spec_validate(const uint8_t* bytes, size_t size,
                                       NevaSpawnSpecView* output) {
    if (!bytes || !output || size < sizeof(NevaSpawnSpecV1)
        || size > NEVA_SPAWN_SPEC_MAX_BYTES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t total_size = read_le32(bytes + 8);
    uint32_t arguments_offset = read_le32(bytes + 24);
    uint32_t arguments_length = read_le32(bytes + 28);
    uint32_t bindings_offset = read_le32(bytes + 32);
    uint32_t names_offset = read_le32(bytes + 36);
    uint32_t names_length = read_le32(bytes + 40);
    uint16_t binding_count = read_le16(bytes + 44);
    uint16_t argument_count = read_le16(bytes + 46);

    if (read_le32(bytes) != NEVA_SPAWN_SPEC_MAGIC
        || read_le16(bytes + 4) != NEVA_SERVICE_ABI_VERSION
        || read_le16(bytes + 6) != sizeof(NevaSpawnSpecV1)
        || total_size != size
        || (read_le32(bytes + 12) & ~NEVA_SPAWN_FLAGS_MASK) != 0
        || read_le32(bytes + 16) == NEVA_INVALID_HANDLE
        || read_le32(bytes + 20) == NEVA_INVALID_HANDLE
        || arguments_length > NEVA_SPAWN_MAX_ARGUMENT_BYTES
        || argument_count > NEVA_SPAWN_MAX_ARGUMENTS
        || binding_count > NEVA_SPAWN_MAX_HANDLES
        || names_length > NEVA_STARTUP_MAX_STRING_BYTES
        || read_le32(bytes + 52) == 0 || read_le64(bytes + 56) != 0
        || arguments_offset != sizeof(NevaSpawnSpecV1)
        || bindings_offset != arguments_offset + arguments_length
        || binding_count > (UINT32_MAX - bindings_offset)
                           / sizeof(NevaSpawnHandleV1)
        || names_offset != bindings_offset
                           + binding_count * sizeof(NevaSpawnHandleV1)
        || names_length > UINT32_MAX - names_offset
        || total_size != names_offset + names_length
        || !argument_region_valid(bytes + arguments_offset, arguments_length,
                                  argument_count)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint32_t expected_name_offset = names_offset;
    for (uint16_t index = 0; index < binding_count; index++) {
        const uint8_t* record = bytes + bindings_offset
            + (size_t)index * sizeof(NevaSpawnHandleV1);
        uint32_t rights = read_le32(record + 4);
        uint16_t name_length = read_le16(record + 14);
        uint32_t name_offset = read_le32(record + 16);
        if (read_le32(record) == NEVA_INVALID_HANDLE || rights == 0
            || (rights & ~HANDLE_RIGHT_KNOWN_MASK) != 0
            || (read_le32(record + 8) & ~HANDLE_FLAGS_MASK) != 0
            || (record[12] != NEVA_SPAWN_TRANSFER_COPY
                && record[12] != NEVA_SPAWN_TRANSFER_MOVE)
            || record[13] != 0 || read_le32(record + 20) != 0
            || name_length == 0 || name_length > NEVA_BOOTSTRAP_NAME_MAX
            || name_offset != expected_name_offset
            || name_offset > total_size
            || name_length > total_size - name_offset) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        for (uint16_t byte_index = 0; byte_index < name_length; byte_index++) {
            if (!name_byte(bytes[name_offset + byte_index])) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
        uint32_t source_handle = read_le32(record);
        uint8_t transfer = record[12];
        for (uint16_t previous = 0; previous < index; previous++) {
            const uint8_t* old_record = bytes + bindings_offset
                + (size_t)previous * sizeof(NevaSpawnHandleV1);
            if (names_equal(bytes, read_le32(old_record + 16),
                            read_le16(old_record + 14), name_offset,
                            name_length)) {
                return NEVA_STATUS_ALREADY_EXISTS;
            }
            if (read_le32(old_record) == source_handle
                && (transfer == NEVA_SPAWN_TRANSFER_MOVE
                    || old_record[12] == NEVA_SPAWN_TRANSFER_MOVE)) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
        expected_name_offset += name_length;
    }
    if (expected_name_offset != total_size) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    output->header = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(NevaSpawnSpecV1),
        .total_size = total_size,
        .flags = read_le32(bytes + 12),
        .executable_handle = read_le32(bytes + 16),
        .domain_handle = read_le32(bytes + 20),
        .arguments_offset = arguments_offset,
        .arguments_length = arguments_length,
        .bindings_offset = bindings_offset,
        .names_offset = names_offset,
        .names_length = names_length,
        .binding_count = binding_count,
        .argument_count = argument_count,
        .unit_id = read_le32(bytes + 48),
        .instance_generation = read_le32(bytes + 52),
    };
    output->bytes = bytes;
    return NEVA_STATUS_OK;
}
