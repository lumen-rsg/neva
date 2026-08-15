#include "service_queue.h"

#include <stdio.h>

typedef struct {
    uint64_t queue_sequence;
    uint32_t payload;
} TestEntry;

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
}

int main(void) {
    int failed = 0;
    TestEntry entries[4] = { 0 };

    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4)
            == SERVICE_QUEUE_INDEX_NONE,
        "empty queue has no selected slot");

    // A later admission reuses a lower array slot. Receive must still select
    // the older sequence in the higher slot.
    entries[3] = (TestEntry){ .queue_sequence = 41, .payload = 1 };
    entries[0] = (TestEntry){ .queue_sequence = 42, .payload = 2 };
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 3,
        "slot reuse cannot overtake an older admission");

    entries[3].queue_sequence = 0;
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 0,
        "dispatch exposes the next admitted call");

    entries[2] = (TestEntry){
        .queue_sequence = UINT64_MAX,
        .payload = 3,
    };
    failed += expect(
        service_queue_oldest_index(entries, sizeof(entries[0]), 4) == 0,
        "large sequence does not wrap ahead of an older call");
    failed += expect(
        service_queue_oldest_index(NULL, sizeof(entries[0]), 4)
            == SERVICE_QUEUE_INDEX_NONE
            && service_queue_oldest_index(entries, 1, 4)
                   == SERVICE_QUEUE_INDEX_NONE,
        "invalid storage fails closed");

    if (failed) return 1;
    puts("service_queue_test: PASS");
    return 0;
}
