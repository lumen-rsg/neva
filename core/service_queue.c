#include "service_queue.h"

uint32_t service_queue_oldest_index(const void* entries, size_t entry_size,
                                    uint32_t entry_count) {
    if (!entries || entry_size < sizeof(uint64_t)) {
        return SERVICE_QUEUE_INDEX_NONE;
    }

    const uint8_t* bytes = (const uint8_t*)entries;
    uint64_t oldest_sequence = 0;
    uint32_t oldest_index = SERVICE_QUEUE_INDEX_NONE;
    for (uint32_t index = 0; index < entry_count; index++) {
        uint64_t sequence = *(const uint64_t*)(
            bytes + (size_t)index * entry_size);
        if (sequence != 0
            && (oldest_sequence == 0 || sequence < oldest_sequence)) {
            oldest_sequence = sequence;
            oldest_index = index;
        }
    }
    return oldest_index;
}
