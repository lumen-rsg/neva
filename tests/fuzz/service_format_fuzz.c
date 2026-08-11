#include "service_format.h"

#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    NevaSpawnSpecView view;
    if (service_spawn_spec_validate(data, size, &view) == NEVA_STATUS_OK) {
        NevaSpawnHandleV1 binding;
        for (uint16_t index = 0; index < view.header.binding_count; index++) {
            (void)service_spawn_binding_at(&view, index, &binding);
        }
    }
    return 0;
}
