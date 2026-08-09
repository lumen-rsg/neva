//
// init — The Neva OS service manager (PID 11)
//
// Reads init.cfg from ramfs and launches services in declaration order.
// Services are spawned sequentially with a yield between each to allow
// the previous service to initialize before the next starts.
//
// Config format (one service per line):
//   service <name>
//   service <name> after=<dep1>,<dep2>
//
// The "after=" clause is currently informational — services are always
// launched in the order they appear in init.cfg.
//

#include "libneva.h"

#define MAX_SERVICES 16
#define MAX_NAME     32

typedef struct {
    char name[MAX_NAME];
    int  launched;
} ServiceDecl;

// Parse init.cfg into service declarations.
// Returns the number of services parsed.
static int parse_config(const char* cfg, int cfg_len, ServiceDecl* services) {
    int count = 0;
    int pos = 0;

    while (pos < cfg_len && count < MAX_SERVICES) {
        // Skip whitespace
        while (pos < cfg_len && (cfg[pos] == ' ' || cfg[pos] == '\t' || cfg[pos] == '\n'))
            pos++;
        if (pos >= cfg_len) break;

        // Expect "service " prefix (8 chars including the space)
        const char* prefix = "service ";
        int prefix_len = 8;
        int match = 1;
        for (int i = 0; i < prefix_len; i++) {
            if (pos + i >= cfg_len || cfg[pos + i] != prefix[i]) {
                match = 0;
                break;
            }
        }

        if (!match) {
            // Skip to next line
            while (pos < cfg_len && cfg[pos] != '\n') pos++;
            continue;
        }

        pos += prefix_len;

        // Read service name (up to next space, tab, newline, or end)
        ServiceDecl* sd = &services[count];
        int npos = 0;
        while (pos < cfg_len && cfg[pos] != ' ' && cfg[pos] != '\t'
               && cfg[pos] != '\n' && cfg[pos] != '\0' && npos < MAX_NAME - 1) {
            sd->name[npos++] = cfg[pos++];
        }
        sd->name[npos] = '\0';
        sd->launched = 0;

        // Skip rest of line (including any after= clause)
        while (pos < cfg_len && cfg[pos] != '\n') pos++;

        if (sd->name[0] != '\0') count++;
    }

    return count;
}

void main(void) {
    neva_println("init: service manager starting");

    // Resolve VFS handle (kernel nameserver already has "vfs" registered)
    uint32_t vfs_h = sys_ns_lookup("vfs");

    // --- First-boot setup: ensure /etc config files exist and are populated ---
    {
        // Check if passwd exists and is non-empty
        int need_setup = 1;
        uint32_t check_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
        if (check_h) {
            // File exists — check if it has content
            uint64_t sz = sys_rpc(check_h, FILE_RPC_SIZE, 0, 0); // FILE_RPC_SIZE
            sys_rpc(check_h, FILE_RPC_CLOSE, 0, 0); // close
            if (sz > 0) need_setup = 0;
        }

        if (need_setup) {
            neva_println("init: setting up /etc on nevfs");

            // Create directories (may already exist, that's OK)
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/etc", 0);
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/home", 0);
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/root", 0);

            // Write /etc/passwd (CREATE replaces if exists)
            {
                const char* passwd = "root:x:0:0:root:/root:/bin/nsh\n";
                uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/passwd", 0);
                if (ph) {
                    int wlen = (int)sys_rpc(ph, FILE_RPC_WRITE, (uint64_t)passwd, (uint64_t)strlen(passwd));
                    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0); // close
                    if (wlen <= 0) neva_println("init: WARNING: passwd write failed");
                } else {
                    neva_println("init: WARNING: passwd create failed");
                }
            }

            // Write /etc/shadow
            {
                const char* shadow = "root:!:0:0:99999:7:::\n";
                uint32_t sh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/shadow", 0);
                if (sh) {
                    int wlen = (int)sys_rpc(sh, FILE_RPC_WRITE, (uint64_t)shadow, (uint64_t)strlen(shadow));
                    sys_rpc(sh, FILE_RPC_CHMOD, 0600, 0);
                    sys_rpc(sh, FILE_RPC_CLOSE, 0, 0);
                    if (wlen <= 0) neva_println("init: WARNING: shadow write failed");
                }
            }

            // Write /etc/group
            {
                const char* group = "root:x:0:\n";
                uint32_t gh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/group", 0);
                if (gh) {
                    sys_rpc(gh, FILE_RPC_WRITE, (uint64_t)group, (uint64_t)strlen(group));
                    sys_rpc(gh, FILE_RPC_CLOSE, 0, 0);
                }
            }

            neva_println("init: setup complete");
        }
    }

    // Open init.cfg (bare name — searches all mounts, finds in ramfs)
    uint32_t cfg_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/init.cfg", 0);
    if (cfg_h == 0) {
        neva_println("init: no init.cfg found, launching shell");
        sys_spawn("shell");
        while (1) sys_yield();
    }

    // Read config file
    char cfg_buf[512];
    for (int i = 0; i < 511; i++) cfg_buf[i] = 0;
    int cfg_len = (int)sys_rpc(cfg_h, FILE_RPC_READ, (uint64_t)cfg_buf, 511);
    if (cfg_len <= 0) {
        neva_println("init: failed to read init.cfg, launching shell");
        sys_spawn("shell");
        while (1) sys_yield();
    }
    cfg_buf[cfg_len] = '\0';

    // Parse config
    ServiceDecl services[MAX_SERVICES];
    int svc_count = parse_config(cfg_buf, cfg_len, services);

    neva_print("init: ");
    neva_print_int(svc_count);
    neva_println(" services configured");

    // Launch services in order
    for (int i = 0; i < svc_count; i++) {
        neva_print("init: launching ");
        neva_println(services[i].name);
        sys_spawn(services[i].name);
        services[i].launched = 1;

        // Yield to let the service start before launching the next one
        sys_yield();
    }

    neva_println("init: all services launched");

    // Monitor loop — keep running as service manager
    while (1) sys_yield();
}
