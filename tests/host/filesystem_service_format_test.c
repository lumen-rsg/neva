#include "filesystem_service_format.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "filesystem_service_format_test:%d: %s\n", \
                __LINE__, #expression); \
        return 1; \
    } \
} while (0)

static void put_le16(uint8_t* bytes, uint16_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t* bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

int main(void) {
    uint8_t resolve[sizeof(NevaFsResolveV1) + 11] = {0};
    put_le32(resolve, NEVA_RESOLVE_MAGIC);
    put_le16(resolve + 4, NEVA_FILESYSTEM_ABI_VERSION);
    put_le16(resolve + 6, sizeof(NevaFsResolveV1));
    put_le32(resolve + 12, sizeof(NevaFsResolveV1));
    put_le16(resolve + 16, 11);
    put_le32(resolve + 20, NEVA_RESOLVE_FLAG_BENEATH);
    put_le32(resolve + 28, HANDLE_RIGHT_READ_DATA);
    memcpy(resolve + sizeof(NevaFsResolveV1), "etc/account", 11);
    NevaFsResolveV1 decoded_resolve;
    CHECK(filesystem_service_decode_resolve(resolve, sizeof(resolve),
                                             &decoded_resolve) == NEVA_STATUS_OK);
    CHECK(decoded_resolve.path_length == 11);
    resolve[sizeof(NevaFsResolveV1) + 3] = 0;
    CHECK(filesystem_service_decode_resolve(resolve, sizeof(resolve),
                                             &decoded_resolve)
          == NEVA_STATUS_INVALID_ARGUMENT);
    memcpy(resolve + sizeof(NevaFsResolveV1), "../account/", 11);
    CHECK(filesystem_service_decode_resolve(resolve, sizeof(resolve),
                                             &decoded_resolve)
          == NEVA_STATUS_INVALID_ARGUMENT);

    uint8_t mutation[sizeof(NevaFsMutationV1) + 4] = {0};
    put_le32(mutation, NEVA_MUTATION_MAGIC);
    put_le16(mutation + 4, NEVA_FILESYSTEM_ABI_VERSION);
    put_le16(mutation + 6, sizeof(NevaFsMutationV1));
    put_le32(mutation + 12, sizeof(NevaFsMutationV1));
    put_le16(mutation + 16, 4);
    put_le16(mutation + 18, NEVA_FS_KIND_FILE);
    put_le32(mutation + 24, HANDLE_RIGHT_WRITE_DATA);
    memcpy(mutation + sizeof(NevaFsMutationV1), "name", 4);
    NevaFsMutationV1 decoded_mutation;
    CHECK(filesystem_service_decode_mutation(mutation, sizeof(mutation),
                                              &decoded_mutation) == NEVA_STATUS_OK);
    put_le32(mutation + 20, NEVA_MUTATION_FLAG_SET_OWNER);
    put_le16(mutation + 36, 1000U);
    put_le16(mutation + 38, 1001U);
    CHECK(filesystem_service_decode_mutation(mutation, sizeof(mutation),
                                             &decoded_mutation) == NEVA_STATUS_OK);
    CHECK(decoded_mutation.flags == NEVA_MUTATION_FLAG_SET_OWNER);
    CHECK(decoded_mutation.owner_uid == 1000U && decoded_mutation.owner_gid == 1001U);
    put_le32(mutation + 20, NEVA_MUTATION_FLAGS_MASK << 1U);
    CHECK(filesystem_service_decode_mutation(mutation, sizeof(mutation),
                                             &decoded_mutation)
          == NEVA_STATUS_INVALID_ARGUMENT);
    put_le32(mutation + 20, 0);
    put_le16(mutation + 36, 0);
    put_le16(mutation + 38, 0);
    mutation[sizeof(NevaFsMutationV1) + 2] = '/';
    CHECK(filesystem_service_decode_mutation(mutation, sizeof(mutation),
                                              &decoded_mutation)
          == NEVA_STATUS_INVALID_ARGUMENT);

    uint8_t rename[sizeof(NevaFsRenameV1) + 6] = {0};
    put_le32(rename, NEVA_RENAME_MAGIC);
    put_le16(rename + 4, NEVA_FILESYSTEM_ABI_VERSION);
    put_le16(rename + 6, sizeof(NevaFsRenameV1));
    put_le32(rename + 12, sizeof(NevaFsRenameV1));
    put_le16(rename + 16, 3);
    put_le32(rename + 24, sizeof(NevaFsRenameV1) + 3);
    put_le16(rename + 28, 3);
    memcpy(rename + sizeof(NevaFsRenameV1), "oldnew", 6);
    NevaFsRenameV1 decoded_rename;
    CHECK(filesystem_service_decode_rename(rename, sizeof(rename),
                                            &decoded_rename) == NEVA_STATUS_OK);
    put_le32(rename + 24, sizeof(NevaFsRenameV1) + 2);
    CHECK(filesystem_service_decode_rename(rename, sizeof(rename),
                                            &decoded_rename)
          == NEVA_STATUS_INVALID_ARGUMENT);

    uint8_t io[sizeof(NevaFileIoV1)] = {0};
    put_le32(io, NEVA_FILE_IO_MAGIC);
    put_le16(io + 4, NEVA_FILESYSTEM_ABI_VERSION);
    put_le16(io + 6, sizeof(NevaFileIoV1));
    put_le32(io + 16, 7);
    put_le32(io + 24, 4096);
    NevaFileIoV1 decoded_io;
    CHECK(filesystem_service_decode_file_io(io, sizeof(io), &decoded_io)
          == NEVA_STATUS_OK);
    put_le32(io + 24, NEVA_FS_IO_REGION_MAX + 1U);
    CHECK(filesystem_service_decode_file_io(io, sizeof(io), &decoded_io)
          == NEVA_STATUS_INVALID_ARGUMENT);

    uint8_t enumeration[sizeof(NevaDirectoryEnumerateV1)] = {0};
    put_le32(enumeration, NEVA_DIRECTORY_ENUM_MAGIC);
    put_le16(enumeration + 4, NEVA_FILESYSTEM_ABI_VERSION);
    put_le16(enumeration + 6, sizeof(NevaDirectoryEnumerateV1));
    put_le16(enumeration + 28, NEVA_FS_ENUM_MAX);
    put_le32(enumeration + 32, 9);
    put_le32(enumeration + 40, 4096);
    NevaDirectoryEnumerateV1 decoded_enumeration;
    CHECK(filesystem_service_decode_enumerate(
              enumeration, sizeof(enumeration), &decoded_enumeration)
          == NEVA_STATUS_OK);
    put_le16(enumeration + 28, NEVA_FS_ENUM_MAX + 1U);
    CHECK(filesystem_service_decode_enumerate(
              enumeration, sizeof(enumeration), &decoded_enumeration)
          == NEVA_STATUS_INVALID_ARGUMENT);

    puts("filesystem_service_format_test: PASS");
    return 0;
}
