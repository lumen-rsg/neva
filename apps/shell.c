//
// shell — The Neva OS interactive command-line shell
//
// Runs at EL0 as a user process. Uses libneva for I/O and string ops.
// Communicates with kernel services exclusively through RPC syscalls.
// Launched by the init service manager.
//

#include "libneva.h"

void main(void) {
    // Resolve VFS handles via nameserver
    uint32_t vfs_h = sys_ns_lookup("vfs");

    neva_print("\n======================\n");
    neva_print("d8b   db .d8888. db   db\n");
    neva_print("888o  88 88'  YP 88   88\n");
    neva_print("88V8o 88 `8bo.   88ooo88\n");
    neva_print("88 V8o88   `Y8b. 88~~~88\n");
    neva_print("88  V888 db   8D 88   88\n");
    neva_print("VP   V8P `8888Y' YP   YP\n");
    neva_println("");
    neva_println("neva shell (nsh) version 1.0");
    neva_println("");
    neva_println("======================");

    char buffer[128];
    while (1) {
        // User-aware prompt
        uint16_t euid = neva_geteuid();
        if (euid == 0) {
            neva_print("# ");
        } else {
            neva_print_int(euid);
            neva_print("$ ");
        }
        int len = neva_readline(buffer, sizeof(buffer));
        if (len == 0) continue;

        char* tokens[8];
        int ntokens = str_split(buffer, tokens, 8);
        if (ntokens == 0) continue;

        if (strcmp(tokens[0], "help") == 0) {
            neva_println("Built-ins: help, about, ls [path], cat <file>, chmod, mkdir, chown,");
            neva_println("  kbdstat, exit");
            neva_println("External: cp, rm, mv, touch, ln, ps, meminfo, kmsg, uname, sleep,");
            neva_println("  hostname, id, whoami, passwd, su, adduser, echo, ...");
        }
        else if (strcmp(tokens[0], "about") == 0) {
            neva_println("nsh: neva shell v1.0");
        }
        else if (strcmp(tokens[0], "ls") == 0) {
            char lsbuf[512];
            for (int i = 0; i < 512; i++) lsbuf[i] = 0;
            if (ntokens == 1) {
                // ls — list all files from all mounts
                int n = (int)sys_rpc(vfs_h, VFS_RPC_LIST, (uint64_t)lsbuf, sizeof(lsbuf));
                if (n > 0) neva_print(lsbuf);
            } else {
                // ls <path> — list a specific mount or directory
                char path[64];
                int j = 0;
                if (tokens[1][0] != '/') {
                    path[j++] = '/';
                }
                for (int i = 0; tokens[1][i] && j < 63; i++, j++) {
                    path[j] = tokens[1][i];
                }
                path[j] = '\0';
                int n = (int)sys_rpc5(vfs_h, VFS_RPC_LIST, (uint64_t)lsbuf, sizeof(lsbuf), (uint64_t)path);
                if (n > 0) neva_print(lsbuf);
                else neva_println("Not found.");
            }
        }
        else if (strcmp(tokens[0], "cat") == 0 && ntokens > 1) {
            // Open file via unified VFS (handles both bare names and /mount/path)
            uint32_t file_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)tokens[1], 0);
            if (file_h > 0) {
                char fb[128];
                for (int i = 0; i < 128; i++) fb[i] = 0;
                sys_rpc(file_h, FILE_RPC_READ, (uint64_t)fb, 0);
                neva_println(fb);
            } else {
                neva_println("File not found.");
            }
        }
        else if (strcmp(tokens[0], "exit") == 0) {
            neva_println("Goodbye.");
            sys_exit(0);
        }
        else if (strcmp(tokens[0], "chmod") == 0 && ntokens > 2) {
            // chmod <mode> <path> — open file, call FILE_RPC_CHMOD
            uint32_t file_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)tokens[2], 0);
            if (file_h == 0) {
                neva_println("File not found.");
            } else {
                // Parse mode (octal number)
                uint16_t mode = 0;
                for (int i = 0; tokens[1][i]; i++) {
                    if (tokens[1][i] >= '0' && tokens[1][i] <= '7')
                        mode = mode * 8 + (tokens[1][i] - '0');
                }
                uint64_t result = sys_rpc(file_h, FILE_RPC_CHMOD, (uint64_t)mode, 0);
                if ((int64_t)result < 0) neva_println("Permission denied.");
                else neva_println("Mode changed.");
                sys_rpc(file_h, FILE_RPC_CLOSE, 0, 0);
            }
        }
        else if (strcmp(tokens[0], "mkdir") == 0 && ntokens > 1) {
            int64_t result = (int64_t)sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)tokens[1], 0);
            if (result < 0) neva_println("mkdir failed.");
            else neva_println("Directory created.");
        }
        else if (strcmp(tokens[0], "chown") == 0 && ntokens > 3) {
            // chown <uid> <gid> <path>
            uint32_t file_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)tokens[3], 0);
            if (file_h == 0) {
                neva_println("File not found.");
            } else {
                uint16_t new_uid = 0, new_gid = 0;
                for (int i = 0; tokens[1][i]; i++)
                    if (tokens[1][i] >= '0' && tokens[1][i] <= '9')
                        new_uid = new_uid * 10 + (tokens[1][i] - '0');
                for (int i = 0; tokens[2][i]; i++)
                    if (tokens[2][i] >= '0' && tokens[2][i] <= '9')
                        new_gid = new_gid * 10 + (tokens[2][i] - '0');
                uint64_t result = sys_rpc(file_h, FILE_RPC_CHOWN, (uint64_t)new_uid, (uint64_t)new_gid);
                if ((int64_t)result < 0) neva_println("Permission denied.");
                else neva_println("Owner changed.");
                sys_rpc(file_h, FILE_RPC_CLOSE, 0, 0);
            }
        }
        else if (strcmp(tokens[0], "kbdstat") == 0) {
            uint64_t info[20];
            sys_rpc(3, SYSTEM_RPC_KBD_DEBUG, (uint64_t)info, 0);
            neva_print("irq=");
            neva_print_int(info[0]);
            neva_print(" keys=");
            neva_print_int(info[1] & 0xFFFFFFFF);
            neva_print(" dev=0x");
            // hex helper
            char hex[17];
            for (int i = 15; i >= 0; i--) {
                int d = (int)(info[2] >> (i * 4)) & 0xF;
                hex[15 - i] = d < 10 ? '0' + d : 'a' + d - 10;
            }
            hex[16] = '\0';
            neva_print(hex);
            neva_print("\n used_drv=");
            neva_print_int(info[3]);
            neva_print(" used_dev=");
            neva_print_int(info[4]);
            neva_print(" spi=");
            neva_print_int(info[5]);
            neva_print("\n gicd_ctlr=0x");
            {
                uint32_t ctlr = (uint32_t)(info[2] >> 32);
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(ctlr >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print(" irouter=0x");
            {
                uint32_t irouter = (uint32_t)(info[1] >> 32);
                for (int i = 15; i >= 0; i--) {
                    int d = (int)(irouter >> (i * 4)) & 0xF;
                    hex[15 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[16] = '\0';
                neva_print(hex);
            }
            neva_print("\n isenabler=0x");
            for (int i = 7; i >= 0; i--) {
                int d = (int)(info[6] >> (i * 4)) & 0xF;
                hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
            }
            hex[8] = '\0';
            neva_print(hex);
            neva_print(" ispendr=0x");
            for (int i = 7; i >= 0; i--) {
                int d = (int)(info[8] >> (i * 4)) & 0xF;
                hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
            }
            hex[8] = '\0';
            neva_print(hex);
            neva_print(" isactiver=0x");
            for (int i = 7; i >= 0; i--) {
                int d = (int)(info[9] >> (i * 4)) & 0xF;
                hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
            }
            hex[8] = '\0';
            neva_print(hex);
            neva_print(" igroupr=0x");
            {
                uint32_t grp = (uint32_t)(info[9] >> 32);
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(grp >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print(" icfgr=0x");
            {
                uint32_t cfg = (uint32_t)(info[9] & 0xFFFFFFFF);
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(cfg >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print("\n dev_status=0x");
            {
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(info[10] >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print(" int_status=0x");
            {
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(info[11] >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print("\n version=");
            neva_print_int(info[12]);
            neva_print(" transport=");
            neva_print_int(info[13]);
            neva_print(" hw_version=");
            neva_print_int(info[14]);
            neva_print("\n ispendr[32-63]=0x");
            {
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(info[15] >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print(" [64-95]=0x");
            {
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(info[16] >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print(" [96-127]=0x");
            {
                for (int i = 7; i >= 0; i--) {
                    int d = (int)(info[17] >> (i * 4)) & 0xF;
                    hex[7 - i] = d < 10 ? '0' + d : 'a' + d - 10;
                }
                hex[8] = '\0';
                neva_print(hex);
            }
            neva_print("\n");
            // Transport scan: info[18] = count[0:15] | t0[16:31] | t1[32:47] | t2[48:63]
            {
                uint32_t cnt = (uint32_t)(info[18] & 0xFFFF);
                uint32_t t0 = (uint32_t)((info[18] >> 16) & 0xFFFF);
                uint32_t t1 = (uint32_t)((info[18] >> 32) & 0xFFFF);
                neva_print(" input_devs=");
                neva_print_int(cnt);
                neva_print(" t0=");
                neva_print_int(t0);
                neva_print(" t1=");
                neva_print_int(t1);
                neva_print(" spi0=");
                neva_print_int(t0 + 48);
                neva_print(" spi1=");
                neva_print_int(t1 + 48);
            }
            // IRQ diagnostic counters: info[19] = nontimer[32:47] | unhandled[16:31] | last_unknown[0:15]
            neva_print("\n nontimer_irq=");
            neva_print_int((uint32_t)(info[19] >> 32) & 0xFFFF);
            neva_print(" unhandled=");
            neva_print_int((uint32_t)(info[19] >> 16) & 0xFFFF);
            neva_print(" last_unk=");
            neva_print_int((uint32_t)(info[19] & 0xFFFF));
            neva_print("\n");
        }
        else {
            // Fallback: try to spawn as external binary via /bin/<name>
            char argv_buf[128];
            int pos = 0;
            for (int i = 0; i < ntokens && pos < 120; i++) {
                if (i > 0) argv_buf[pos++] = ' ';
                int tlen = (int)strlen(tokens[i]);
                for (int j = 0; j < tlen && pos < 127; j++) {
                    argv_buf[pos++] = tokens[i][j];
                }
            }
            argv_buf[pos] = '\0';

            uint64_t pid = sys_spawn_argv(tokens[0], argv_buf, (size_t)pos);
            if ((int64_t)pid > 0) {
                sys_wait((uint32_t)pid);
            } else {
                neva_print("Unknown: ");
                neva_println(tokens[0]);
            }
        }
    }
}
