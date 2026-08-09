#pragma once

#include "object.h"
#include "handle.h"

#include <stdint.h>

struct NevaThread;

// Create a transferable send endpoint for target_pid. The endpoint contains
// only an immutable scheduler identity; resolving it also takes a lifecycle
// pin, so a stale endpoint fails closed after peer death.
NevaObject* ipc_endpoint_create(uint32_t target_pid);

// Resolve an endpoint held by caller to a lifecycle-pinned target thread.
// The returned thread must be released with scheduler_thread_release().
struct NevaThread* ipc_endpoint_resolve(struct NevaThread* caller,
                                        neva_handle_t endpoint);
