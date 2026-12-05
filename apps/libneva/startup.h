#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Validate and resolve the immutable capability-native startup page. Callers
// that opt into this ABI fail closed on a missing or duplicate name; they never
// substitute a fixed slot.
static inline NevaStatus neva_startup_find(const char* name,
                                           NevaStartupHandleV1* output) {
    if (!name || !output) return NEVA_STATUS_INVALID_ARGUMENT;
    size_t wanted = 0;
    while (name[wanted] != '\0' && wanted <= NEVA_BOOTSTRAP_NAME_MAX) wanted++;
    if (wanted == 0 || wanted > NEVA_BOOTSTRAP_NAME_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaStartupInfoV1* info =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (info->magic != NEVA_STARTUP_INFO_MAGIC
        || info->version != NEVA_SERVICE_ABI_VERSION
        || info->header_size != sizeof(*info)
        || info->total_size < sizeof(*info)
        || info->total_size > USER_PAGE_SIZE
        || info->handle_count > NEVA_STARTUP_MAX_HANDLES
        || info->string_bytes > NEVA_STARTUP_MAX_STRING_BYTES
        || (info->flags & ~NEVA_STARTUP_FLAGS_MASK) != 0 || info->reserved != 0
        || info->handles_offset != sizeof(*info)
        || info->strings_offset
               != info->handles_offset
                    + info->handle_count * sizeof(NevaStartupHandleV1)
        || info->total_size != info->strings_offset + info->string_bytes) {
        return NEVA_STATUS_BAD_STATE;
    }
    const NevaStartupHandleV1* records =
        (const NevaStartupHandleV1*)((const uint8_t*)info
                                    + info->handles_offset);
    const uint8_t* strings = (const uint8_t*)info + info->strings_offset;
    int found = -1;
    for (uint16_t i = 0; i < info->handle_count; i++) {
        const NevaStartupHandleV1* record = &records[i];
        if (record->handle == NEVA_INVALID_HANDLE || record->rights == 0
            || (record->rights & ~HANDLE_RIGHT_KNOWN_MASK) != 0
            || (record->flags & ~HANDLE_FLAGS_MASK) != 0 || record->reserved != 0
            || record->name_length == 0
            || record->name_length > NEVA_BOOTSTRAP_NAME_MAX
            || record->name_offset > info->string_bytes
            || record->name_length > info->string_bytes - record->name_offset
            || record->object_type == 0
            || record->object_type > NEVA_OBJECT_TYPE_PTY_SLAVE) {
            return NEVA_STATUS_BAD_STATE;
        }
        int match = record->name_length == wanted;
        for (uint16_t j = 0; j < record->name_length; j++) {
            uint8_t byte = strings[record->name_offset + j];
            int valid = (byte >= 'A' && byte <= 'Z')
                || (byte >= 'a' && byte <= 'z')
                || (byte >= '0' && byte <= '9') || byte == '.'
                || byte == '_' || byte == '-';
            if (!valid) return NEVA_STATUS_BAD_STATE;
            if (match && byte != (uint8_t)name[j]) match = 0;
        }
        for (uint16_t old = 0; old < i; old++) {
            if (records[old].name_length != record->name_length) continue;
            int duplicate = 1;
            for (uint16_t j = 0; j < record->name_length; j++) {
                if (strings[records[old].name_offset + j]
                    != strings[record->name_offset + j]) {
                    duplicate = 0;
                }
            }
            if (duplicate) return NEVA_STATUS_ALREADY_EXISTS;
        }
        if (match) {
            if (found >= 0) return NEVA_STATUS_ALREADY_EXISTS;
            found = i;
        }
    }
    if (found < 0) return NEVA_STATUS_NOT_FOUND;
    *output = records[found];
    return NEVA_STATUS_OK;
}
