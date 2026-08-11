#include "filesystem_service_format.h"

#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    NevaFsResolveV1 resolve;
    NevaFsMutationV1 mutation;
    NevaFsRenameV1 rename;
    NevaFileIoV1 io;
    NevaDirectoryEnumerateV1 enumeration;
    (void)filesystem_service_decode_resolve(data, size, &resolve);
    (void)filesystem_service_decode_mutation(data, size, &mutation);
    (void)filesystem_service_decode_rename(data, size, &rename);
    (void)filesystem_service_decode_file_io(data, size, &io);
    (void)filesystem_service_decode_enumerate(data, size, &enumeration);
    return 0;
}
