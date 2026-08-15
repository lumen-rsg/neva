#pragma once

#include <stddef.h>
#include <stdint.h>

#define SERVICE_QUEUE_INDEX_NONE UINT32_MAX

// Queue sequence must be the first uint64_t in each entry. A zero sequence
// marks an entry that is not queued. The oldest admitted entry wins regardless
// of which reusable storage slot currently contains it.
uint32_t service_queue_oldest_index(const void* entries, size_t entry_size,
                                    uint32_t entry_count);
