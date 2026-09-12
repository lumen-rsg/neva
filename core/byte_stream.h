#pragma once

#include "handle.h"
#include "thread.h"

NevaStatus byte_stream_create(NevaThread* caller, neva_handle_t* reader,
                              neva_handle_t* writer);
