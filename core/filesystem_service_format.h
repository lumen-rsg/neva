#pragma once

#include "filesystem_service.h"

#include <stddef.h>
#include <stdint.h>

NevaStatus filesystem_service_decode_resolve(
    const uint8_t* bytes, size_t size, NevaFsResolveV1* output);
NevaStatus filesystem_service_decode_mutation(
    const uint8_t* bytes, size_t size, NevaFsMutationV1* output);
NevaStatus filesystem_service_decode_rename(
    const uint8_t* bytes, size_t size, NevaFsRenameV1* output);
NevaStatus filesystem_service_decode_file_io(
    const uint8_t* bytes, size_t size, NevaFileIoV1* output);
NevaStatus filesystem_service_decode_enumerate(
    const uint8_t* bytes, size_t size, NevaDirectoryEnumerateV1* output);
