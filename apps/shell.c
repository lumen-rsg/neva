//
// shell — The Neva OS interactive command-line shell
//
// Runs at EL0 as a user process. Uses libneva for I/O and string ops.
// Communicates with kernel services exclusively through RPC syscalls.
// Launched by the init service manager.
//

#include "libneva.h"

void main(void) {
    NevaStartupHandleV1 vfs_record;
    uint32_t vfs_h = neva_startup_find("vfs", &vfs_record) == NEVA_STATUS_OK
        ? vfs_record.handle : NEVA_INVALID_HANDLE;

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
            uint64_t info[SYSTEM_INPUT_STATS_WORDS] = { 0 };
            uint64_t count = sys_rpc(3, SYSTEM_RPC_INPUT_STATS,
                                     (uint64_t)info, 0);
            if (count != SYSTEM_INPUT_STATS_WORDS) {
                neva_println("input statistics unavailable");
                continue;
            }
            neva_print("irq=");
            neva_print_int(info[0]);
            neva_print(" keys=");
            neva_print_int(info[1]);
            neva_print(" devices=");
            neva_print_int(info[2]);
            neva_print(" spi=");
            neva_print_int(info[3]);
            neva_print(" transport=");
            neva_print_int(info[4]);
            neva_print("\nused_drv=");
            neva_print_int(info[5]);
            neva_print(" used_dev=");
            neva_print_int(info[6]);
            neva_print(" failed=");
            neva_print_int(info[7]);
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
