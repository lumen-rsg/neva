//
// shell — The Neva OS interactive command-line shell
//
// Runs at EL0 as a user process. Uses libneva for I/O and string ops.
// Communicates with kernel services exclusively through RPC syscalls.
// Launched by the init service manager.
//

#include "libneva.h"
#include "libsilt/libsilt.h"
#include "filesystem_service.h"
#include "named.h"

static int shell_test_vmo_contract(void) {
    int64_t result = sys_vmo_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    if (result <= 0 || result > UINT32_MAX) return -1;
    uint32_t vmo = (uint32_t)result;
    NevaVmObjectInfoV1 info = { 0 };
    int valid = (NevaStatus)(int64_t)sys_rpc(
            vmo, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            sizeof(info)) == NEVA_STATUS_OK
        && info.magic == NEVA_VM_OBJECT_INFO_MAGIC
        && info.version == NEVA_PAGER_ABI_VERSION
        && info.size == sizeof(info)
        && info.flags
               == (VM_OBJECT_FLAG_ANONYMOUS | VM_OBJECT_FLAG_RESIZABLE)
        && info.max_prot == (VM_PROT_READ | VM_PROT_WRITE)
        && info.object_id != 0 && info.generation == 1
        && info.size_bytes == 2 * USER_PAGE_SIZE
        && info.resident_pages == 0 && info.pager_id == 0
        && sys_mmap_raw(NULL, USER_PAGE_SIZE, VM_PROT_READ,
                        VM_MAP_SHARED | VM_MAP_INHERIT, vmo, 0)
               == NEVA_STATUS_NOT_SUPPORTED
        && sys_vmo_create_anonymous(
               USER_PAGE_SIZE - 1, VM_PROT_READ, 0)
               == NEVA_STATUS_INVALID_ARGUMENT
        && sys_vmo_create_anonymous(
               USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC, 0)
               == NEVA_STATUS_ACCESS_DENIED;
    int close_status = sys_handle_close(vmo);
    return valid && close_status == 0 ? 0 : -1;
}

static int shell_check_user_catalog(void) {
    NevaStartupHandleV1 catalog_record;
    NevaStartupHandleV1 forbidden;
    NevaStatus catalog_status = neva_startup_find("catalog", &catalog_record);
    if (neva_geteuid() != 1000 || catalog_status != NEVA_STATUS_OK
        || catalog_record.object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || neva_startup_find("factory", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("auth", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("autologin", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("session.exec", &forbidden)
               != NEVA_STATUS_NOT_FOUND) {
        neva_println("B8_USER_CATALOG: startup authority mismatch");
        return -1;
    }
    NevaServiceResult count = sys_service_call(
        catalog_record.handle, NAMED_RPC_COUNT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult own_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 1000, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult foreign_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 1001, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult system_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (own_result.handle) (void)sys_handle_close(own_result.handle);
    int valid = count.status == 1 && own_result.status == NEVA_STATUS_OK
        && own_result.handle != 0
        && foreign_result.status == NEVA_STATUS_ACCESS_DENIED
        && system_result.status == NEVA_STATUS_ACCESS_DENIED;
    if (!valid) {
        neva_print("B8_USER_CATALOG: results count=");
        neva_print_int((uint64_t)(int64_t)count.status);
        neva_print(" own=");
        neva_print_int((uint64_t)(int64_t)own_result.status);
        neva_print(" handle=");
        neva_print_int(own_result.handle);
        neva_print(" foreign=");
        neva_print_int((uint64_t)(int64_t)foreign_result.status);
        neva_print(" system=");
        neva_print_int((uint64_t)(int64_t)system_result.status);
        neva_putc('\n');
    }
    return valid ? 0 : -1;
}

static int shell_check_session_manager(void) {
    int process_group = getpgrp();
    int session = getsid(0);
    return process_group > 0 && getpgid(0) == process_group && session > 0
        && setpgid(0, process_group) == NEVA_STATUS_OK
        && setsid() == NEVA_STATUS_ACCESS_DENIED
        && killpg(process_group, SIGCONT) == NEVA_STATUS_OK ? 0 : -1;
}

static uint32_t shell_resolve(uint32_t root, const char* path,
                              uint32_t flags, uint32_t rights) {
    uint16_t length = (uint16_t)strlen(path);
    if (!root || length == 0 || length > NEVA_FS_PATH_MAX) return 0;
    uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = length,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, length);
    NevaServiceResult result = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + length, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.handle : 0;
}

static int shell_cat(uint32_t root, const char* path) {
    uint32_t file = shell_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shm = file ? sys_shm_create(4096) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : (void*)-1;
    NevaRemoteFileInfoV1 info;
    uint32_t count = 0;
    if (file && shm && mapping != (void*)-1
        && sys_service_call(
               file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               == NEVA_STATUS_OK) {
        count = info.byte_size < 4095U ? (uint32_t)info.byte_size : 4095U;
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .data_region_handle = shm,
            .data_length = count,
        };
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer || sys_service_call(
                file, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
                0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK) count = 0;
        if (transfer) (void)sys_handle_close(transfer);
    }
    if (count) {
        mapping[count] = '\0';
        neva_print((char*)mapping);
        if (mapping[count - 1U] != '\n') neva_putc('\n');
    }
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    if (file) (void)sys_handle_close(file);
    return count ? 0 : -1;
}

static int shell_exec(uint32_t root, const char* name,
                      const char* arguments, size_t argument_length) {
    char path[NEVA_FS_PATH_MAX + 1U] = "/bin/";
    size_t length = strlen(name);
    if (length == 0 || length > NEVA_FS_PATH_MAX - 5U) return -1;
    memcpy(path + 5U, name, length + 1U);
    uint32_t file = shell_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                         | HANDLE_RIGHT_METADATA_READ);
    NevaServiceResult pager = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    NevaServiceResult snapshot = pager.handle ? sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_EXECUTABLE_SNAPSHOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    int64_t child = snapshot.handle ? sys_fork() : -1;
    if (child == 0) {
        sys_exec_handle(snapshot.handle, arguments, argument_length);
        sys_exit(127);
    }
    int result = child > 0 ? sys_wait((uint32_t)child) : -1;
    if (snapshot.handle) (void)sys_handle_close(snapshot.handle);
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file) (void)sys_handle_close(file);
    return result;
}

static int shell_test_fork_exec(void) {
    NevaStartupHandleV1 self_record;
    NevaStartupHandleV1 executable_record;
    NevaProcessJobInfoV1 self_info;
    NevaProcessJobInfoV1 child_before;
    NevaProcessJobInfoV1 child_after;
    if (neva_startup_find("process", &self_record) != NEVA_STATUS_OK) return -1;
    if (neva_startup_find("self.exec", &executable_record) != NEVA_STATUS_OK) {
        return -1;
    }
    if (executable_record.object_type != NEVA_OBJECT_TYPE_FILE) return -1;
    if ((NevaStatus)(int64_t)sys_rpc(
            self_record.handle, PROCESS_RPC_QUERY_JOB_CONTROL,
            (uint64_t)(uintptr_t)&self_info, sizeof(self_info))
            != NEVA_STATUS_OK) return -1;
    NevaForkResult fork_result = sys_fork_capability();
    if (fork_result.child_pid == 0) {
        static const char arguments[] = "shell c7-exec-probe";
        sys_exec_handle(
            executable_record.handle, arguments, sizeof(arguments) - 1U);
        sys_exit(127);
    }
    if (fork_result.child_pid < 0 || !fork_result.child_process_handle) {
        return -1;
    }
    int inherited = (NevaStatus)(int64_t)sys_rpc(
            fork_result.child_process_handle, PROCESS_RPC_QUERY_JOB_CONTROL,
            (uint64_t)(uintptr_t)&child_before, sizeof(child_before))
            == NEVA_STATUS_OK
        && child_before.job_control_id == self_info.job_control_id
        && child_before.session_id == self_info.session_id
        && child_before.process_group_id == self_info.process_group_id
        && child_before.process_group_generation
               == self_info.process_group_generation;
    NevaWaitResult waited = sys_wait_capability(
        fork_result.child_process_handle, WAIT_REPORT_EXITED,
        NEVA_DEADLINE_INFINITE);
    int preserved = inherited && waited.status == NEVA_STATUS_OK
        && waited.exit_status == 0
        && (NevaStatus)(int64_t)sys_rpc(
               fork_result.child_process_handle,
               PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&child_after, sizeof(child_after))
               == NEVA_STATUS_OK
        && child_after.state == NEVA_PROCESS_EXITED
        && child_after.job_control_id == child_before.job_control_id
        && child_after.session_id == child_before.session_id
        && child_after.process_group_id == child_before.process_group_id
        && child_after.process_group_generation
               == child_before.process_group_generation;
    (void)sys_handle_close(fork_result.child_process_handle);
    return preserved ? 0 : -1;
}

void main(int argc, char* argv[]) {
    if (argc == 2 && strcmp(argv[1], "c7-exec-probe") == 0) {
        sys_exit(0);
    }
    NevaStartupHandleV1 root_record;
    NevaStartupHandleV1 system_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    uint32_t system = neva_startup_find("system", &system_record)
            == NEVA_STATUS_OK ? system_record.handle : NEVA_INVALID_HANDLE;
    if (shell_check_user_catalog() < 0) {
        neva_println("B8_USER_CATALOG: FAIL");
        sys_exit(1);
    }
    if (shell_check_session_manager() < 0) {
        neva_println("C7_LIBSILT_MANAGER: FAIL");
        sys_exit(1);
    }
    neva_println("C7_LIBSILT_MANAGER: scoped POSIX subset PASS");
    int fork_exec_status = shell_test_fork_exec();
    if (fork_exec_status < 0) {
        neva_println("C7_FORK_EXEC: FAIL");
        sys_exit(1);
    }
    neva_println("C7_FORK_EXEC: inherited/preserved membership PASS");
    neva_println("B8_USER_CATALOG: own-only lookup/no manager authority PASS");
    uint32_t passwd = shell_resolve(
        root, "/etc/passwd", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shadow = shell_resolve(
        root, "/etc/shadow", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (!passwd || shadow) {
        if (passwd) (void)sys_handle_close(passwd);
        if (shadow) (void)sys_handle_close(shadow);
        neva_println("B8_SESSION_FILESYSTEM: FAIL secret view");
        sys_exit(1);
    }
    (void)sys_handle_close(passwd);
    neva_println("B8_SESSION_FILESYSTEM: passwd visible/shadow denied PASS");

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
            neva_println("  kbdstat, vmo-test, exit");
            neva_println("External: cp, rm, mv, touch, ln, ps, meminfo, kmsg, uname, sleep,");
            neva_println("  hostname, id, whoami, passwd, su, adduser, echo, ...");
        }
        else if (strcmp(tokens[0], "about") == 0) {
            neva_println("nsh: neva shell v1.0");
        }
        else if (strcmp(tokens[0], "ls") == 0) {
            neva_println("ls: remote enumeration is not available yet");
        }
        else if (strcmp(tokens[0], "cat") == 0 && ntokens > 1) {
            if (shell_cat(root, tokens[1]) < 0) neva_println("File not found.");
        }
        else if (strcmp(tokens[0], "exit") == 0) {
            neva_println("Goodbye.");
            sys_exit(0);
        }
        else if (strcmp(tokens[0], "chmod") == 0 && ntokens > 2) {
            neva_println("chmod: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "mkdir") == 0 && ntokens > 1) {
            neva_println("mkdir: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "chown") == 0 && ntokens > 3) {
            neva_println("chown: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "kbdstat") == 0) {
            uint64_t info[SYSTEM_INPUT_STATS_WORDS] = { 0 };
            uint64_t count = sys_rpc(system, SYSTEM_RPC_INPUT_STATS,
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
        else if (strcmp(tokens[0], "vmo-test") == 0) {
            neva_println(shell_test_vmo_contract() == 0
                ? "C6_VMO_TEST: PASS" : "C6_VMO_TEST: FAIL");
        }
        else if (strcmp(tokens[0], "c7-manager-test") == 0) {
            neva_println(shell_check_session_manager() == 0
                ? "C7_MANAGER_SURFACE: restart-stable calls PASS"
                : "C7_MANAGER_SURFACE: FAIL");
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

            if (shell_exec(root, tokens[0], argv_buf, (size_t)pos) < 0) {
                neva_print("Unknown: ");
                neva_println(tokens[0]);
            }
        }
    }
}
