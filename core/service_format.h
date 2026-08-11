#pragma once

#include "service.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    NevaSpawnSpecV1 header;
    const uint8_t* bytes;
} NevaSpawnSpecView;

NevaStatus service_spawn_spec_validate(const uint8_t* bytes, size_t size,
                                       NevaSpawnSpecView* output);
NevaStatus service_spawn_binding_at(const NevaSpawnSpecView* view,
                                    uint16_t index,
                                    NevaSpawnHandleV1* output);
