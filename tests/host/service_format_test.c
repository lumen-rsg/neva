#include "service_format.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "service_format_test:%d: %s\n", __LINE__, #expression); \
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
    enum { ARGUMENT_BYTES = 10, BINDINGS = 2, NAME_BYTES = 16 };
    uint8_t bytes[sizeof(NevaSpawnSpecV1) + ARGUMENT_BYTES
                  + BINDINGS * sizeof(NevaSpawnHandleV1) + NAME_BYTES] = {0};
    uint32_t bindings_offset = sizeof(NevaSpawnSpecV1) + ARGUMENT_BYTES;
    uint32_t names_offset = bindings_offset
        + BINDINGS * sizeof(NevaSpawnHandleV1);
    put_le32(bytes, NEVA_SPAWN_SPEC_MAGIC);
    put_le16(bytes + 4, NEVA_SERVICE_ABI_VERSION);
    put_le16(bytes + 6, sizeof(NevaSpawnSpecV1));
    put_le32(bytes + 8, sizeof(bytes));
    put_le32(bytes + 16, 7);
    put_le32(bytes + 20, 8);
    put_le32(bytes + 24, sizeof(NevaSpawnSpecV1));
    put_le32(bytes + 28, ARGUMENT_BYTES);
    put_le32(bytes + 32, bindings_offset);
    put_le32(bytes + 36, names_offset);
    put_le32(bytes + 40, NAME_BYTES);
    put_le16(bytes + 44, BINDINGS);
    put_le16(bytes + 46, 2);
    put_le32(bytes + 48, 42);
    put_le32(bytes + 52, 3);
    memcpy(bytes + sizeof(NevaSpawnSpecV1), "one\0three\0", ARGUMENT_BYTES);

    uint8_t* first = bytes + bindings_offset;
    put_le32(first, 11);
    put_le32(first + 4, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
    first[12] = NEVA_SPAWN_TRANSFER_COPY;
    put_le16(first + 14, 9);
    put_le32(first + 16, names_offset);
    uint8_t* second = first + sizeof(NevaSpawnHandleV1);
    put_le32(second, 12);
    put_le32(second + 4, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
    second[12] = NEVA_SPAWN_TRANSFER_MOVE;
    put_le16(second + 14, 7);
    put_le32(second + 16, names_offset + 9);
    memcpy(bytes + names_offset, "stdio.outcontrol", NAME_BYTES);

    NevaSpawnSpecView view;
    CHECK(service_spawn_spec_validate(bytes, sizeof(bytes), &view)
          == NEVA_STATUS_OK);
    CHECK(view.header.argument_count == 2 && view.header.binding_count == 2);
    NevaSpawnHandleV1 binding;
    CHECK(service_spawn_binding_at(&view, 1, &binding) == NEVA_STATUS_OK);
    CHECK(binding.source_handle == 12 && binding.transfer == NEVA_SPAWN_TRANSFER_MOVE);

    second[12] = 0;
    CHECK(service_spawn_spec_validate(bytes, sizeof(bytes), &view)
          == NEVA_STATUS_INVALID_ARGUMENT);
    second[12] = NEVA_SPAWN_TRANSFER_MOVE;
    put_le32(second + 16, names_offset);
    CHECK(service_spawn_spec_validate(bytes, sizeof(bytes), &view)
          != NEVA_STATUS_OK);

    puts("service_format_test: PASS");
    return 0;
}
