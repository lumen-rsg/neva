//
// test_user_access — Adversarial tests for the EL0 memory boundary.
//

#include "libneva.h"

static const uint64_t g_read_only_output[4] = { 0, 0, 0, 0 };
static uint64_t g_writable_handler_target;
static char g_vfs_list_output[4096];
static const char g_unterminated_name[64] = {
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
};

static void valid_signal_handler(int sig) {
    (void)sig;
}

static int check_file_read_boundary(uint32_t file, char expected) {
    const uintptr_t unmapped = 0x30000000ULL;
    const uintptr_t kernel = 0x40000000ULL;
    char output[16] = { 0 };

    if (file == 0 || file == (uint32_t)-1) return -1;
    if (sys_rpc(file, FILE_RPC_READ, unmapped, sizeof(output)) != (uint64_t)-1
        || sys_rpc(file, FILE_RPC_READ, kernel, sizeof(output)) != (uint64_t)-1
        || sys_rpc(file, FILE_RPC_READ,
                   (uint64_t)(uintptr_t)g_read_only_output,
                   sizeof(output)) != (uint64_t)-1) {
        return -1;
    }

    uint64_t read = sys_rpc(file, FILE_RPC_READ,
                            (uint64_t)(uintptr_t)output, sizeof(output));
    if (read == 0 || read == (uint64_t)-1) return -1;
    if (expected != '\0' && output[0] != expected) return -1;
    return 0;
}

static int check_vfs_boundary(uint32_t vfs, const char* valid_path) {
    const uintptr_t unmapped = 0x30000000ULL;
    const uintptr_t kernel = 0x40000000ULL;
    char unterminated_path[512];
    for (size_t i = 0; i < sizeof(unterminated_path); i++) {
        unterminated_path[i] = 'x';
    }

    if (vfs == 0 || vfs == (uint32_t)-1) return -1;
    if (sys_rpc(vfs, VFS_RPC_OPEN, unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_OPEN, kernel, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_OPEN,
                   (uint64_t)(uintptr_t)unterminated_path, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_OPEN_EXEC, unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_OPEN_EXEC, kernel, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_OPEN_EXEC,
                   (uint64_t)(uintptr_t)unterminated_path, 0) != (uint64_t)-1
        || sys_rpc5(vfs, VFS_RPC_LIST, unmapped, 64, 0) != (uint64_t)-1
        || sys_rpc5(vfs, VFS_RPC_LIST,
                    (uint64_t)(uintptr_t)g_read_only_output, 64, 0) != (uint64_t)-1
        || sys_rpc5(vfs, VFS_RPC_LIST,
                    (uint64_t)(uintptr_t)g_vfs_list_output,
                    sizeof(g_vfs_list_output), unmapped) != (uint64_t)-1) {
        return -1;
    }

    uint64_t opened = sys_rpc(vfs, VFS_RPC_OPEN,
                              (uint64_t)(uintptr_t)valid_path, 0);
    uint64_t listed = sys_rpc5(vfs, VFS_RPC_LIST,
                               (uint64_t)(uintptr_t)g_vfs_list_output,
                               sizeof(g_vfs_list_output), 0);
    if (opened == 0 || opened == (uint64_t)-1
        || listed == 0 || listed == (uint64_t)-1) {
        return -1;
    }
    return 0;
}

void main(void) {
    int failed = 0;
    uint64_t info[4] = { 0, 0, 0, 0 };
    const char* unmapped = (const char*)0x30000000ULL;
    const char* kernel = (const char*)0x40000000ULL;

    uint64_t result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)info, sizeof(info));
    if (result != 4 || info[1] == 0 || info[3] == 0) {
        neva_println("USER_ACCESS_TEST: FAIL valid output");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, 0x40000000ULL, sizeof(info));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL kernel address accepted");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, 0x30000000ULL, sizeof(info));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL unmapped address accepted");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO,
                     (uint64_t)(uintptr_t)g_read_only_output, sizeof(g_read_only_output));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL read-only address accepted");
        failed++;
    }

    uint64_t process_entries[96] = { 0 };
    uint64_t input_stats[SYSTEM_INPUT_STATS_WORDS] = { 0 };
    if (sys_rpc(3, SYSTEM_RPC_PROC_LIST,
                (uint64_t)(uintptr_t)process_entries,
                sizeof(process_entries)) == (uint64_t)-1
        || sys_rpc(3, SYSTEM_RPC_PROC_LIST,
                   (uint64_t)(uintptr_t)unmapped, 24) != (uint64_t)-1
        || sys_rpc(3, SYSTEM_RPC_PROC_LIST,
                   (uint64_t)(uintptr_t)g_read_only_output, 24) != (uint64_t)-1
        || sys_rpc(3, SYSTEM_RPC_INPUT_STATS,
                   (uint64_t)(uintptr_t)input_stats, 0) != SYSTEM_INPUT_STATS_WORDS
        || sys_rpc(3, SYSTEM_RPC_INPUT_STATS,
                   (uint64_t)(uintptr_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(3, SYSTEM_RPC_INPUT_STATS,
                   (uint64_t)(uintptr_t)g_read_only_output, 0) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL System RPC output boundary");
        failed++;
    }
    if (input_stats[2] > 32 || input_stats[3] > 255
        || (input_stats[2] != 0 && input_stats[4] >= 32)
        || input_stats[7] > 1) {
        neva_println("USER_ACCESS_TEST: FAIL input statistics disclosed invalid state");
        failed++;
    }

    if (sys_spawn(unmapped) != (uint64_t)-1
        || sys_spawn(kernel) != (uint64_t)-1
        || sys_spawn(g_unterminated_name) != (uint64_t)-1
        || sys_spawn_argv("sysinfo", unmapped, 1) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL SPAWN input accepted");
        failed++;
    }

    if (sys_exec(unmapped, NULL, 0) != -1
        || sys_exec("ps", unmapped, 1) != -1) {
        neva_println("USER_ACCESS_TEST: FAIL EXEC input accepted");
        failed++;
    }

    if (sys_ns_lookup(unmapped) != 0
        || sys_ns_lookup(kernel) != 0
        || sys_ns_lookup(g_unterminated_name) != 0) {
        neva_println("USER_ACCESS_TEST: FAIL NS_LOOKUP input accepted");
        failed++;
    }

    uint32_t console = sys_ns_lookup("console");
    if (console == 0 || sys_ns_register(unmapped, console, 0) != -1) {
        neva_println("USER_ACCESS_TEST: FAIL NS_REGISTER input accepted");
        failed++;
    }

    char unterminated_console[512];
    for (size_t i = 0; i < sizeof(unterminated_console); i++) {
        unterminated_console[i] = 'x';
    }
    if (console == 0
        || sys_rpc(console, CONSOLE_RPC_PRINT, (uint64_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(console, CONSOLE_RPC_PRINT, (uint64_t)kernel, 0) != (uint64_t)-1
        || sys_rpc(console, CONSOLE_RPC_PRINT,
                   (uint64_t)unterminated_console, 0) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL console string boundary");
        failed++;
    }

    int64_t ipc_console = sys_create_ipc_console();
    if (ipc_console < 0
        || sys_rpc((uint32_t)ipc_console, CONSOLE_RPC_PRINT,
                   (uint64_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc((uint32_t)ipc_console, CONSOLE_RPC_PRINT,
                   (uint64_t)kernel, 0) != (uint64_t)-1
        || sys_rpc((uint32_t)ipc_console, CONSOLE_RPC_PRINT,
                   (uint64_t)unterminated_console, 0) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL IPC console string boundary");
        failed++;
    }

    if (console != 0
        && (sys_spawn_with_console(unmapped, console, NULL, 0) != (uint64_t)-1
            || sys_spawn_with_console("shell", console, unmapped, 1) != (uint64_t)-1)) {
        neva_println("USER_ACCESS_TEST: FAIL SPAWN_WITH_CONSOLE input accepted");
        failed++;
    }

    sighandler_t old_handler = sys_sigaction(SIGUSR2, valid_signal_handler);
    if (old_handler == (sighandler_t)(uint64_t)-1
        || sys_sigaction(SIGUSR2, (sighandler_t)(uintptr_t)unmapped)
               != (sighandler_t)(uint64_t)-1
        || sys_sigaction(SIGUSR2, (sighandler_t)(uintptr_t)kernel)
               != (sighandler_t)(uint64_t)-1
        || sys_sigaction(SIGUSR2,
                         (sighandler_t)(uintptr_t)&g_writable_handler_target)
               != (sighandler_t)(uint64_t)-1
        || sys_sigaction(SIGUSR2,
                         (sighandler_t)((uintptr_t)valid_signal_handler + 1))
               != (sighandler_t)(uint64_t)-1
        || sys_sigaction(SIGUSR2, old_handler) != valid_signal_handler) {
        neva_println("USER_ACCESS_TEST: FAIL signal handler boundary");
        failed++;
    }

    uint32_t net = sys_ns_lookup("net0");
    if (net != 0) {
        uint8_t mac[6];
        if (sys_rpc(net, NET_RPC_GET_MAC, (uint64_t)mac, 0) != 0
            || sys_rpc(net, NET_RPC_GET_MAC, (uint64_t)unmapped, 0) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_GET_MAC,
                       (uint64_t)g_read_only_output, 0) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_SEND, (uint64_t)unmapped, 64) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_RECV, (uint64_t)unmapped, 64) != (uint64_t)-1) {
            neva_println("USER_ACCESS_TEST: FAIL network buffer boundary");
            failed++;
        }
    }

    uint32_t input = sys_ns_lookup("input0");
    if (input != 0) {
        NevaInputEvent event;
        if (sys_rpc(input, INPUT_RPC_GET_RAW, (uint64_t)&event, 1) == (uint64_t)-1
            || sys_rpc(input, INPUT_RPC_GET_RAW,
                       (uint64_t)unmapped, 1) != (uint64_t)-1
            || sys_rpc(input, INPUT_RPC_GET_RAW,
                       (uint64_t)g_read_only_output, 1) != (uint64_t)-1) {
            neva_println("USER_ACCESS_TEST: FAIL input buffer boundary");
            failed++;
        }
    }

    uint32_t ramfs = sys_ns_lookup("ramfs");
    uint32_t fat32 = sys_ns_lookup("fat32");
    uint32_t ext4 = sys_ns_lookup("ext4");
    uint32_t nevfs = sys_ns_lookup("nevfs");
    uint32_t vfs = sys_ns_lookup("vfs");
    uint32_t kmsg = sys_ns_lookup("kmsg");

    if (check_vfs_boundary(ramfs, "etc/hello.txt") < 0
        || check_vfs_boundary(fat32, "test.txt") < 0
        || check_vfs_boundary(ext4, "test.txt") < 0
        || check_vfs_boundary(nevfs, "etc/passwd") < 0
        || check_vfs_boundary(vfs, "/etc/passwd") < 0) {
        neva_println("USER_ACCESS_TEST: FAIL VFS path/list boundary");
        failed++;
    }

    uint32_t ram_file = (uint32_t)sys_rpc(ramfs, VFS_RPC_OPEN,
                                           (uint64_t)(uintptr_t)"etc/hello.txt", 0);
    uint32_t fat_file = (uint32_t)sys_rpc(fat32, VFS_RPC_OPEN,
                                           (uint64_t)(uintptr_t)"test.txt", 0);
    uint32_t ext_file = (uint32_t)sys_rpc(ext4, VFS_RPC_OPEN,
                                           (uint64_t)(uintptr_t)"test.txt", 0);
    uint32_t nev_file = (uint32_t)sys_rpc(nevfs, VFS_RPC_OPEN,
                                           (uint64_t)(uintptr_t)"etc/passwd", 0);
    uint32_t proc_file = (uint32_t)sys_rpc(vfs, VFS_RPC_OPEN,
                                            (uint64_t)(uintptr_t)"/proc/version", 0);

    if (check_file_read_boundary(ram_file, 'H') < 0
        || check_file_read_boundary(fat_file, 'H') < 0
        || check_file_read_boundary(ext_file, 'H') < 0
        || check_file_read_boundary(nev_file, 'r') < 0
        || check_file_read_boundary(proc_file, 'n') < 0
        || check_file_read_boundary(kmsg, '\0') < 0) {
        neva_println("USER_ACCESS_TEST: FAIL file read boundary");
        failed++;
    }

    uint32_t write_file = (uint32_t)sys_rpc(vfs, VFS_RPC_CREATE,
                                             (uint64_t)(uintptr_t)"/tmp/user-access.tmp", 0);
    static const char valid_write[] = "safe";
    if (write_file == 0 || write_file == (uint32_t)-1
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)unmapped, sizeof(valid_write) - 1) != (uint64_t)-1
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)kernel, sizeof(valid_write) - 1) != (uint64_t)-1
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)valid_write, 4097) != (uint64_t)-1
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)valid_write, 0x100000004ULL) != (uint64_t)-1
        || sys_rpc(write_file, FILE_RPC_SIZE, 0, 0) != 0
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)g_read_only_output, 4) != 4
        || sys_rpc(write_file, FILE_RPC_WRITE,
                   (uint64_t)(uintptr_t)valid_write, sizeof(valid_write) - 1) != 4
        || sys_rpc(write_file, FILE_RPC_SIZE, 0, 0) != 8) {
        neva_println("USER_ACCESS_TEST: FAIL file write boundary");
        failed++;
    }

    if (sys_rpc(vfs, VFS_RPC_CREATE, (uint64_t)(uintptr_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_MKDIR, (uint64_t)(uintptr_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_RMDIR, (uint64_t)(uintptr_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_RENAME,
                   (uint64_t)(uintptr_t)"/tmp/user-access.tmp",
                   (uint64_t)(uintptr_t)unmapped) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_LINK,
                   (uint64_t)(uintptr_t)"/tmp/user-access.tmp",
                   (uint64_t)(uintptr_t)unmapped) != (uint64_t)-1
        || sys_rpc(vfs, VFS_RPC_LINK,
                   (uint64_t)(uintptr_t)"/tmp/user-access.tmp",
                   (uint64_t)(uintptr_t)"/tmp/user-access.link") != 0
        || sys_rpc(vfs, VFS_RPC_UNLINK,
                   (uint64_t)(uintptr_t)"/tmp/user-access.link", 0) != 0
        || sys_rpc(vfs, VFS_RPC_UNLINK,
                   (uint64_t)(uintptr_t)"/tmp/user-access.tmp", 0) != 0
        || sys_rpc(vfs, VFS_RPC_MKDIR,
                   (uint64_t)(uintptr_t)"/tmp/user-access.dir", 0) != 0
        || sys_rpc(vfs, VFS_RPC_RMDIR,
                   (uint64_t)(uintptr_t)"/tmp/user-access.dir", 0) != 0) {
        neva_println("USER_ACCESS_TEST: FAIL VFS mutation boundary");
        failed++;
    }

    uint16_t original_groups[16];
    int original_group_count = neva_getgroups(original_groups, 16);
    if (neva_geteuid() == 0 && original_group_count >= 0) {
        const uint16_t test_groups[2] = { 7, 8 };
        uint16_t copied_groups[16] = { 0 };
        int group_failed = 0;
        int invalid_getgroups = neva_getgroups((uint16_t*)unmapped, 2);
        if (neva_setgroups(test_groups, 2) != -1
            || (original_group_count > 0
                ? invalid_getgroups != -1 : invalid_getgroups != 0)
            || neva_setgroups((const uint16_t*)unmapped, 2) != -1
            || neva_getgroups(copied_groups, 16) != original_group_count) {
            group_failed = 1;
        }
        if (group_failed) {
            neva_println("USER_ACCESS_TEST: FAIL supplementary group boundary");
            failed++;
        }
    }

    if (failed == 0) {
        neva_println("USER_ACCESS_TEST: PASS");
    }
    sys_exit(failed == 0 ? 0 : 1);
}
