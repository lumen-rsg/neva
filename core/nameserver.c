#include "nameserver.h"
#include "debug.h"
#include "handle.h"
#include "spinlock.h"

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

typedef struct {
    _Alignas(64) SpinLock lock;
    uint8_t pad[64U - sizeof(SpinLock)];
} NsAlignedLock;

static ServiceEntry services[MAX_SERVICES];
static int service_count = 0;
static NsAlignedLock service_lock = { 0 };

void ns_init(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&service_lock.lock);
    for (int i = 0; i < MAX_SERVICES; i++) {
        services[i].active = 0;
    }
    service_count = 0;
    spinlock_release(&service_lock.lock);
    spinlock_irq_restore(irq_state);
}

int ns_register(const char* name, NevaObject* obj, uint32_t rights, uint32_t owner_pid) {
    if (!name || !obj) return -1;

    // Check name length
    int len = 0;
    while (name[len] && len < MAX_NAME_LEN) len++;
    if (len == 0 || len >= MAX_NAME_LEN) return -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&service_lock.lock);

    // Check for duplicate
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].active) {
            int match = 1;
            for (int j = 0; j <= len; j++) {
                if (services[i].name[j] != name[j]) { match = 0; break; }
            }
            if (match) {
                spinlock_release(&service_lock.lock);
                spinlock_irq_restore(irq_state);
                return -1; // Duplicate name
            }
        }
    }

    // Find a free slot
    if (service_count >= MAX_SERVICES) {
        spinlock_release(&service_lock.lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        spinlock_release(&service_lock.lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    // Fill the entry
    for (int i = 0; i <= len; i++) services[slot].name[i] = name[i];
    services[slot].obj = obj;
    services[slot].rights = rights;
    services[slot].owner_pid = owner_pid;
    services[slot].active = 1;
    // Registry entries own an object reference independently of the
    // registering process capability (lock-free atomic refcount).
    object_acquire(obj);
    service_count++;
    spinlock_release(&service_lock.lock);
    spinlock_irq_restore(irq_state);

    return 0;
}

NevaObject* ns_lookup(const char* name, uint32_t* rights_out) {
    if (!name) return NULL;

    int len = 0;
    while (name[len] && len < MAX_NAME_LEN) len++;
    if (len == 0 || len >= MAX_NAME_LEN) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&service_lock.lock);

    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) continue;

        int match = 1;
        for (int j = 0; j <= len; j++) {
            if (services[i].name[j] != name[j]) { match = 0; break; }
        }
        if (match) {
            if (rights_out) *rights_out = services[i].rights;
            NevaObject* obj = object_acquire(services[i].obj);
            spinlock_release(&service_lock.lock);
            spinlock_irq_restore(irq_state);
            return obj;
        }
    }
    spinlock_release(&service_lock.lock);
    spinlock_irq_restore(irq_state);
    return NULL;
}

void ns_unregister_owner(uint32_t owner_pid) {
    if (owner_pid == 0) return;

    NevaObject* released[MAX_SERVICES] = { 0 };
    int release_count = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&service_lock.lock);
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active || services[i].owner_pid != owner_pid) continue;
        released[release_count++] = services[i].obj;
        services[i].obj = NULL;
        services[i].rights = 0;
        services[i].owner_pid = 0;
        services[i].active = 0;
        service_count--;
    }
    spinlock_release(&service_lock.lock);
    spinlock_irq_restore(irq_state);

    for (int i = 0; i < release_count; i++) object_release(released[i]);
}
