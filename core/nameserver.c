#include "nameserver.h"
#include "debug.h"

#include <stdint.h>
#include <stddef.h>

#define MAX_SERVICES 16
#define MAX_NAME_LEN 32

typedef struct {
    char name[MAX_NAME_LEN];
    NevaObject* obj;
    uint32_t rights;
    uint32_t owner_pid;
    int active;
} ServiceEntry;

static ServiceEntry services[MAX_SERVICES];
static int service_count = 0;

void ns_init(void) {
    for (int i = 0; i < MAX_SERVICES; i++) {
        services[i].active = 0;
    }
    service_count = 0;
}

int ns_register(const char* name, NevaObject* obj, uint32_t rights, uint32_t owner_pid) {
    if (!name || !obj) return -1;

    // Check name length
    int len = 0;
    while (name[len] && len < MAX_NAME_LEN) len++;
    if (len == 0 || len >= MAX_NAME_LEN) return -1;

    // Check for duplicate
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].active) {
            int match = 1;
            for (int j = 0; j <= len; j++) {
                if (services[i].name[j] != name[j]) { match = 0; break; }
            }
            if (match) return -1; // Duplicate name
        }
    }

    // Find a free slot
    if (service_count >= MAX_SERVICES) return -1;

    int slot = -1;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;

    // Fill the entry
    for (int i = 0; i <= len; i++) services[slot].name[i] = name[i];
    services[slot].obj = obj;
    services[slot].rights = rights;
    services[slot].owner_pid = owner_pid;
    services[slot].active = 1;
    // Registry entries own an object reference independently of the
    // registering process capability.
    obj->ref_count++;
    service_count++;

    return 0;
}

NevaObject* ns_lookup(const char* name, uint32_t* rights_out) {
    if (!name) return NULL;

    int len = 0;
    while (name[len] && len < MAX_NAME_LEN) len++;

    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) continue;

        int match = 1;
        for (int j = 0; j <= len; j++) {
            if (services[i].name[j] != name[j]) { match = 0; break; }
        }
        if (match) {
            if (rights_out) *rights_out = services[i].rights;
            return services[i].obj;
        }
    }
    return NULL;
}
