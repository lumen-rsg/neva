//
// Nameserver — User-space service registry for Neva OS
//
// IPC-based nameserver that replaces the kernel-internal nameserver.
// Listens for REGISTER and LOOKUP requests via IPC.
//
// Method 1: REGISTER(name via IPC buffer, handle via transfer)
// Method 2: LOOKUP(name via IPC buffer) → reply with handle transfer
//

#include "libneva.h"

#define MAX_SERVICES 16
#define MAX_NAME_LEN 32

typedef struct {
    char     name[MAX_NAME_LEN];
    uint32_t handle;
    uint32_t rights;
    uint32_t owner_pid;    // PID of registering process (for IPC services)
    int      is_pid;       // 1 = handle field is a PID for IPC lookup
    int      active;
} ServiceEntry;

static ServiceEntry services[MAX_SERVICES];
static int service_count = 0;

// IPC method numbers
#define NS_REGISTER      1
#define NS_LOOKUP        2
#define NS_REGISTER_PID  3
#define NS_LOOKUP_PID    4

// Find a service by name. Returns index or -1.
static int find_service(const char* name) {
    int len = 0;
    while (name[len] && len < MAX_NAME_LEN) len++;
    if (len == 0) return -1;

    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) continue;

        int match = 1;
        for (int j = 0; j <= len; j++) {
            if (services[i].name[j] != name[j]) { match = 0; break; }
        }
        if (match) return i;
    }
    return -1;
}

// Store a service registration. Returns 0 on success.
static int store_service(const char* name, uint32_t handle, uint32_t rights) {
    // Check for duplicate
    if (find_service(name) >= 0) return -1;

    if (service_count >= MAX_SERVICES) return -1;

    // Find a free slot
    int slot = -1;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;

    // Copy name
    int len = 0;
    while (name[len] && len < MAX_NAME_LEN - 1) {
        services[slot].name[len] = name[len];
        len++;
    }
    services[slot].name[len] = '\0';

    services[slot].handle = handle;
    services[slot].rights = rights;
    services[slot].owner_pid = 0;
    services[slot].is_pid = 0;
    services[slot].active = 1;
    service_count++;

    return 0;
}

// Store a PID-based service registration. Returns 0 on success.
static int store_service_pid(const char* name, uint32_t pid) {
    // Check for duplicate
    if (find_service(name) >= 0) return -1;

    if (service_count >= MAX_SERVICES) return -1;

    // Find a free slot
    int slot = -1;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;

    // Copy name
    int len = 0;
    while (name[len] && len < MAX_NAME_LEN - 1) {
        services[slot].name[len] = name[len];
        len++;
    }
    services[slot].name[len] = '\0';

    services[slot].handle = pid;
    services[slot].rights = 0;
    services[slot].owner_pid = pid;
    services[slot].is_pid = 1;
    services[slot].active = 1;
    service_count++;

    return 0;
}

void main(void) {
    neva_println("nameserv: started");

    while (1) {
        IpcMessage msg;
        sys_ipc_recv(&msg);

        // Get the IPC buffer pointer (name string lives here)
        const char* buf = (const char*)USER_IPCBUF_BASE;

        if (msg.method == NS_REGISTER) {
            // msg.handle = transferred handle
            // buf = service name (null-terminated string in IPC buffer)
            int rc = store_service(buf, msg.handle, 0);
            if (rc == 0) {
                neva_print("nameserv: registered '");
                neva_print(buf);
                neva_println("'");
            }
            sys_ipc_reply(rc == 0 ? 0 : (uint64_t)-1, 0);

        } else if (msg.method == NS_LOOKUP) {
            // buf = service name to look up
            int idx = find_service(buf);
            if (idx >= 0) {
                // Reply with handle transfer
                sys_ipc_reply(0, services[idx].handle);
            } else {
                sys_ipc_reply((uint64_t)-1, 0);
            }

        } else if (msg.method == NS_REGISTER_PID) {
            // Register the sender's PID under the name in IPC buffer
            int rc = store_service_pid(buf, msg.from_pid);
            if (rc == 0) {
                neva_print("nameserv: registered pid ");
                neva_print_int(msg.from_pid);
                neva_print(" as '");
                neva_print(buf);
                neva_println("'");
            }
            sys_ipc_reply(rc == 0 ? 0 : (uint64_t)-1, 0);

        } else if (msg.method == NS_LOOKUP_PID) {
            // Look up a name and return the PID as retval (not handle transfer)
            int idx = find_service(buf);
            if (idx >= 0 && services[idx].is_pid) {
                sys_ipc_reply(services[idx].owner_pid, 0);
            } else {
                sys_ipc_reply((uint64_t)-1, 0);
            }

        } else {
            sys_ipc_reply((uint64_t)-1, 0);
        }
    }
}
