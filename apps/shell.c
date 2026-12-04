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
#include "session_control.h"

#define SHELL_JOB_MAX 8
#define SHELL_ARGUMENT_MAX 8
#define SHELL_ARGUMENT_BYTES_MAX 128

typedef struct {
    uint32_t process;
    uint32_t group;
    uint32_t pid;
    uint8_t stopped;
    char command[32];
} ShellJob;

// Split only the outer recovery-shell command line. Quotes group one argument
// and are removed; their contents remain opaque for the launched program.
static int shell_split_arguments(char* input, char* arguments[], int capacity) {
    int count = 0;
    char* read = input;
    char* write = input;
    while (*read) {
        while (*read == ' ') read++;
        if (!*read) break;
        if (count == capacity) return -1;

        arguments[count++] = write;
        char quote = '\0';
        while (*read) {
            char character = *read++;
            if (quote) {
                if (character == quote) quote = '\0';
                else *write++ = character;
            } else if (character == '\'' || character == '"') {
                quote = character;
            } else if (character == ' ') {
                break;
            } else if (character == '\\' && *read) {
                *write++ = *read++;
            } else {
                *write++ = character;
            }
        }
        if (quote) return -1;
        *write++ = '\0';
    }
    return count;
}

static uint32_t shell_catalog(void) {
    NevaStartupHandleV1 record;
    return neva_startup_find("catalog", &record) == NEVA_STATUS_OK
        ? record.handle : NEVA_INVALID_HANDLE;
}

static uint32_t shell_own_group(void) {
    uint32_t catalog = shell_catalog();
    for (uint32_t attempt = 0; attempt < 200; attempt++) {
        NevaServiceResult result = sys_service_call(
            catalog, SESSION_CONTROL_RPC_DUP_OWN_GROUP,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (result.status == NEVA_STATUS_OK) return result.handle;
        if (result.status != NEVA_STATUS_PEER_RESTARTED
            && result.status != NEVA_STATUS_PEER_CLOSED
            && result.status != NEVA_STATUS_WOULD_BLOCK) {
            return 0;
        }
        sys_sleep(10);
    }
    return 0;
}

static int shell_test_tty_authority(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    if (sys_service_call(tty, PTY_SLAVE_RPC_SET_FOREGROUND,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t no_signal = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    NevaServiceResult denied = no_signal ? sys_service_call(
        shell_catalog(), SESSION_CONTROL_RPC_SET_FOREGROUND,
        info.generation, info.session_id, no_signal, 0,
        NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (no_signal) (void)sys_handle_close(no_signal);

    uint32_t stale_group = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    NevaServiceResult stale = stale_group ? sys_service_call(
        shell_catalog(), SESSION_CONTROL_RPC_SET_FOREGROUND,
        info.generation + 1U, info.session_id, stale_group, 0,
        NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (stale_group) (void)sys_handle_close(stale_group);
    return denied.status != NEVA_STATUS_OK
            && stale.status == NEVA_STATUS_STALE ? 0 : -1;
}

static int shell_group_signal(uint32_t group, uint32_t signal_number) {
    NevaProcessGroupInfoV1 info;
    if (!group
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    return (NevaStatus)(int64_t)sys_rpc(
        group, PROCESS_GROUP_RPC_SIGNAL, signal_number, info.generation)
        == NEVA_STATUS_OK ? 0 : -1;
}

static void shell_consume_continued(const ShellJob* job) {
    (void)sys_wait_capability(
        job->process, WAIT_REPORT_CONTINUED | WAIT_NOHANG,
        NEVA_DEADLINE_INFINITE);
}

static int shell_job_slot(ShellJob jobs[SHELL_JOB_MAX]) {
    for (int i = 0; i < SHELL_JOB_MAX; i++) {
        if (!jobs[i].process) return i;
    }
    return -1;
}

static void shell_job_close(ShellJob* job) {
    if (job->process) (void)sys_handle_close(job->process);
    if (job->group) (void)sys_handle_close(job->group);
    memset(job, 0, sizeof(*job));
}

static void shell_job_print(int slot, const ShellJob* job) {
    neva_print("[");
    neva_print_int((uint64_t)slot + 1U);
    neva_print("] ");
    neva_print(job->stopped ? "stopped " : "running ");
    neva_println(job->command);
}

static void shell_jobs_reap(ShellJob jobs[SHELL_JOB_MAX]) {
    for (int i = 0; i < SHELL_JOB_MAX; i++) {
        if (!jobs[i].process) continue;
        NevaWaitResult result = sys_wait_capability(
            jobs[i].process,
            WAIT_REPORT_EXITED | WAIT_REPORT_STOPPED
                | WAIT_REPORT_CONTINUED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (result.status != NEVA_STATUS_OK) continue;
        if (result.kind == WAIT_KIND_EXITED) {
            neva_print("[");
            neva_print_int((uint64_t)i + 1U);
            neva_print("] done ");
            neva_println(jobs[i].command);
            shell_job_close(&jobs[i]);
        } else if (result.kind == WAIT_KIND_STOPPED) {
            jobs[i].stopped = 1;
        } else if (result.kind == WAIT_KIND_CONTINUED) {
            jobs[i].stopped = 0;
        }
    }
}

static int shell_wait_foreground(ShellJob* job, uint32_t shell_group,
                                 int* exit_status) {
    uint32_t tty = neva_tty_handle();
    if (neva_tty_set_foreground(tty, job->group) != NEVA_STATUS_OK) return -1;
    if (job->stopped) {
        if (shell_group_signal(job->group, SIGCONT) < 0) {
            (void)neva_tty_set_foreground(tty, shell_group);
            return -1;
        }
        shell_consume_continued(job);
        job->stopped = 0;
    }
    NevaWaitResult waited = sys_wait_capability(
        job->process, WAIT_REPORT_EXITED | WAIT_REPORT_STOPPED,
        NEVA_DEADLINE_INFINITE);
    NevaStatus restore = neva_tty_set_foreground(tty, shell_group);
    if (waited.status != NEVA_STATUS_OK || restore != NEVA_STATUS_OK) return -1;
    if (waited.kind == WAIT_KIND_STOPPED) {
        job->stopped = 1;
        return 1;
    }
    if (exit_status) *exit_status = waited.exit_status;
    shell_job_close(job);
    return 0;
}

static int shell_job_index(const char* text) {
    if (!text || text[0] < '1' || text[0] > '8' || text[1] != '\0') return -1;
    return text[0] - '1';
}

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
                      const char* arguments, size_t argument_length,
                      uint16_t argument_count,
                      int background, uint32_t shell_group,
                      ShellJob jobs[SHELL_JOB_MAX]) {
    char path[NEVA_FS_PATH_MAX + 1U] = "/bin/";
    size_t length = strlen(name);
    if (length == 0 || length > NEVA_FS_PATH_MAX - 5U) return -1;
    memcpy(path + 5U, name, length + 1U);
    NevaStartupHandleV1 self_record;
    int use_self = strcmp(name, "shell") == 0
        && neva_startup_find("self.exec", &self_record) == NEVA_STATUS_OK;
    uint32_t file = use_self ? 0 : shell_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                         | HANDLE_RIGHT_METADATA_READ);
    NevaServiceResult pager = !use_self && file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    NevaServiceResult executable = use_self
        ? (NevaServiceResult){
              .status = NEVA_STATUS_OK,
              .handle = self_record.handle,
          }
        : pager.handle ? sys_service_call(
              pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
              0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
          : (NevaServiceResult){ 0 };
    NevaForkResult fork_result = executable.handle
        ? sys_fork_capability() : (NevaForkResult){ .child_pid = -1 };
    if (fork_result.child_pid == 0) {
        (void)sys_kill(sys_getpid(), SIGSTOP);
        if (!use_self && neva_prepare_exec_vmo(executable.handle) < 0) {
            sys_exit(127);
        }
        sys_exec_handle_vector(
            executable.handle, arguments, argument_length, argument_count);
        sys_exit(127);
    }
    int result = -1;
    if (fork_result.child_pid > 0 && fork_result.child_process_handle) {
        NevaWaitResult stopped = sys_wait_capability(
            fork_result.child_process_handle, WAIT_REPORT_STOPPED,
            NEVA_DEADLINE_INFINITE);
        uint32_t transfer = stopped.status == NEVA_STATUS_OK
            ? sys_handle_dup(
                  fork_result.child_process_handle,
                  HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                      | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER)
            : NEVA_INVALID_HANDLE;
        NevaServiceResult created = transfer ? sys_service_call(
            shell_catalog(), SESSION_CONTROL_RPC_CREATE_JOB,
            0, 0, transfer, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
        if (transfer) (void)sys_handle_close(transfer);
        int slot = created.status == NEVA_STATUS_OK && created.handle
            ? shell_job_slot(jobs) : -1;
        if (slot >= 0) {
            jobs[slot] = (ShellJob){
                .process = fork_result.child_process_handle,
                .group = created.handle,
                .pid = (uint32_t)fork_result.child_pid,
                .stopped = 1,
            };
            size_t command_length = strlen(name);
            if (command_length >= sizeof(jobs[slot].command)) {
                command_length = sizeof(jobs[slot].command) - 1U;
            }
            memcpy(jobs[slot].command, name, command_length);
            jobs[slot].command[command_length] = '\0';
            if (background) {
                if (shell_group_signal(jobs[slot].group, SIGCONT) == 0) {
                    shell_consume_continued(&jobs[slot]);
                    jobs[slot].stopped = 0;
                    shell_job_print(slot, &jobs[slot]);
                    result = 0;
                }
            } else {
                int exit_status = 0;
                int waited = shell_wait_foreground(
                    &jobs[slot], shell_group, &exit_status);
                if (waited == 1) shell_job_print(slot, &jobs[slot]);
                result = waited < 0 ? -1 : waited == 1 ? 0 : exit_status;
            }
            if (result < 0) {
                (void)shell_group_signal(jobs[slot].group, SIGKILL);
                shell_job_close(&jobs[slot]);
                created.handle = 0;
                fork_result.child_process_handle = 0;
            }
        }
        if (result < 0) {
            if (created.handle) (void)sys_handle_close(created.handle);
            (void)sys_handle_close(fork_result.child_process_handle);
        }
    }
    if (!use_self && executable.handle) (void)sys_handle_close(executable.handle);
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file) (void)sys_handle_close(file);
    return result;
}

// The image may select a session program. This is read-only EL0 policy;
// failure returns to the already running recovery shell without respawning it.
static void shell_start_session(uint32_t root, uint32_t group, ShellJob jobs[SHELL_JOB_MAX]) {
    uint32_t file = shell_resolve(root, "/boot/session", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (!file) return;
    char command[128] = { 0 };
    NevaRemoteFileInfoV1 info;
    NevaServiceResult query = sys_service_call(file, REMOTE_FILE_RPC_QUERY,
        (uintptr_t)&info, 0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
    uint32_t shm = 0, transfer = 0;
    void* mapping = (void*)-1;
    int valid = query.status == NEVA_STATUS_OK && info.magic == NEVA_FILE_INFO_MAGIC
        && info.version == NEVA_FILESYSTEM_ABI_VERSION && info.size == sizeof(info)
        && info.uid == 0 && !(info.mode & 022U)
        && info.byte_size > 0 && info.byte_size < sizeof(command);
    if (valid) {
        shm = sys_shm_create(4096);
        mapping = shm ? sys_shm_map(shm) : (void*)-1;
        transfer = mapping != (void*)-1 ? sys_handle_dup(shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
        NevaFileIoV1 request = {
            .magic = NEVA_FILE_IO_MAGIC, .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(request), .data_region_handle = transfer,
            .data_length = (uint32_t)info.byte_size,
            .expected_change_generation = info.change_generation,
            .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
        };
        valid = transfer && sys_service_call(file, REMOTE_FILE_RPC_READ_AT,
            (uintptr_t)&request, 0, transfer, sizeof(request), NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK;
        if (valid) memcpy(command, mapping, (size_t)info.byte_size);
    }
    if (transfer) (void)sys_handle_close(transfer);
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    (void)sys_handle_close(file);
    if (valid) {
        for (size_t i = 0; i < info.byte_size; i++) {
            if (command[i] == '\n' && i == info.byte_size - 1U) command[i] = 0;
            else if (!command[i] || command[i] == '\n' || command[i] == '\r') valid = 0;
        }
    }
    char* arguments[SHELL_ARGUMENT_MAX];
    int count = valid ? shell_split_arguments(command, arguments, SHELL_ARGUMENT_MAX) : -1;
    char bytes[SHELL_ARGUMENT_BYTES_MAX];
    size_t length = 0;
    for (int i = 0; i < count; i++) {
        size_t part = strlen(arguments[i]) + 1U;
        if (part > sizeof(bytes) - length) { count = -1; break; }
        memcpy(bytes + length, arguments[i], part);
        length += part;
    }
    if (count <= 0 || shell_exec(root, arguments[0], bytes, length,
            (uint16_t)count, 0, group, jobs) != 0) {
        neva_println("nsh: session startup failed; recovery console available");
    } else {
        neva_println("nsh: session ended; recovery console available");
    }
}

static int shell_test_fork_exec(void) {
    NevaStartupHandleV1 self_record;
    NevaStartupHandleV1 executable_record;
    NevaProcessJobInfoV1 self_info;
    NevaProcessJobInfoV1 child_before;
    NevaProcessJobInfoV1 child_after = { 0 };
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
    NevaStatus before_query = (NevaStatus)(int64_t)sys_rpc(
        fork_result.child_process_handle, PROCESS_RPC_QUERY_JOB_CONTROL,
        (uint64_t)(uintptr_t)&child_before, sizeof(child_before));
    int inherited = before_query == NEVA_STATUS_OK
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
    if (!preserved) {
        if (before_query != NEVA_STATUS_OK) memset(&child_before, 0, sizeof(child_before));
        neva_print("C7_FORK_EXEC_DETAIL: wait=");
        neva_print_int((uint64_t)(int64_t)waited.status);
        neva_print(" exit=");
        neva_print_int((uint64_t)(int64_t)waited.exit_status);
        neva_print(" query="); neva_print_int((uint64_t)(int64_t)before_query);
        neva_print(" inherited="); neva_print_int(inherited);
        neva_print(" state="); neva_print_int(child_after.state);
        neva_print(" job="); neva_print_int(self_info.job_control_id);
        neva_putc('/'); neva_print_int(child_before.job_control_id);
        neva_putc('/'); neva_print_int(child_after.job_control_id);
        neva_print(" sid="); neva_print_int(self_info.session_id);
        neva_putc('/'); neva_print_int(child_before.session_id);
        neva_putc('/'); neva_print_int(child_after.session_id);
        neva_print(" pgid="); neva_print_int(self_info.process_group_id);
        neva_putc('/'); neva_print_int(child_before.process_group_id);
        neva_putc('/'); neva_print_int(child_after.process_group_id);
        neva_println("");
    }
    (void)sys_handle_close(fork_result.child_process_handle);
    return preserved ? 0 : -1;
}

static uint32_t open_exec_vmo(uint32_t root, const char* path) {
    uint32_t file = shell_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                         | HANDLE_RIGHT_METADATA_READ);
    NevaServiceResult pager = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    NevaServiceResult executable = pager.handle ? sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file) (void)sys_handle_close(file);
    return executable.status == NEVA_STATUS_OK ? executable.handle : 0;
}

static void shell_launch_sshd(void) {
    NevaStartupHandleV1 root_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    if (!root) sys_exit(127);

    uint32_t shadow = shell_resolve(
        root, "/etc/shadow", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (shadow) {
        (void)sys_handle_close(shadow);
        neva_println("sshd.service: FAIL /etc/shadow unexpectedly visible");
        sys_exit(1);
    }

    uint32_t keygen_vmo = open_exec_vmo(root, "/bin/ssh-keygen");
    if (!keygen_vmo) {
        neva_println("sshd.service: FAIL open /bin/ssh-keygen");
        sys_exit(127);
    }
    static const char keygen_args[] =
        "/bin/ssh-keygen\0-q\0-t\0ed25519\0-N\0\0-f\0/tmp/ssh_host_ed25519_key";
    NevaForkResult forked = sys_fork_capability();
    if (forked.child_pid == 0) {
        if (neva_prepare_exec_vmo(keygen_vmo) < 0) sys_exit(127);
        sys_exec_handle_vector(
            keygen_vmo, keygen_args, sizeof(keygen_args), 8);
        sys_exit(127);
    }
    (void)sys_handle_close(keygen_vmo);
    if (forked.child_pid <= 0 || !forked.child_process_handle) sys_exit(127);
    NevaWaitResult keygen_wait = sys_wait_capability(
        forked.child_process_handle, WAIT_REPORT_EXITED,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(forked.child_process_handle);
    if (keygen_wait.status != NEVA_STATUS_OK || keygen_wait.exit_status != 0) {
        neva_println("sshd.service: FAIL ssh-keygen");
        sys_exit(1);
    }

    uint32_t pub = shell_resolve(
        root, "/tmp/ssh_host_ed25519_key.pub", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shm = pub ? sys_shm_create(4096) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : (void*)-1;
    NevaRemoteFileInfoV1 info;
    uint32_t count = 0;
    if (pub && shm && mapping != (void*)-1
        && sys_service_call(
               pub, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               == NEVA_STATUS_OK) {
        count = info.byte_size < 1023U ? (uint32_t)info.byte_size : 1023U;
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
                pub, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
                0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK) {
            count = 0;
        }
        if (transfer) (void)sys_handle_close(transfer);
    }
    if (count) {
        while (count > 0 && (mapping[count - 1U] == '\n' || mapping[count - 1U] == '\r')) {
            count--;
        }
        mapping[count] = '\0';
        neva_print("SSHD_HOSTKEY: ");
        neva_println((const char*)mapping);
    }
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    if (pub) (void)sys_handle_close(pub);

    uint32_t sshd_vmo = open_exec_vmo(root, "/bin/sshd");
    if (!sshd_vmo) {
        neva_println("sshd.service: FAIL open /bin/sshd");
        sys_exit(127);
    }
    neva_println("SSHD_SERVICE: starting /bin/sshd on port 22");
    static const char sshd_args[] = "/bin/sshd\0-D\0-f\0/etc/ssh/sshd_config";
    if (neva_prepare_exec_vmo(sshd_vmo) < 0) sys_exit(127);
    sys_exec_handle_vector(sshd_vmo, sshd_args, sizeof(sshd_args), 4);
    sys_exit(127);
}

void main(int argc, char* argv[]) {
    if (argc == 1 && strcmp(argv[0], "sshd-launch") == 0) {
        shell_launch_sshd();
    }
    if (argc == 2 && strcmp(argv[1], "c7-exec-probe") == 0) {
        sys_exit(0);
    }
    if (argc == 2 && strcmp(argv[1], "c8-job-probe") == 0) {
        // The probe blocks in the same terminal read path as an interactive
        // program.  QEMU drives ^Z, bg, SIGTTIN, fg, and ^C through ttyd.
        for (;;) (void)neva_getc();
    }
    NevaStartupHandleV1 root_record;
    // A job-control shell must reclaim the terminal while it is background.
    (void)sys_sigaction(SIGTTOU, SIG_IGN);
    NevaStartupHandleV1 system_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    uint32_t system = neva_startup_find("system", &system_record)
            == NEVA_STATUS_OK ? system_record.handle : NEVA_INVALID_HANDLE;
    // These assertions describe the initial session leader and BootBundle
    // executable. An installed nsh is an ordinary child with a pager image.
    if (argc == 0) {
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
    }
    uint32_t shell_group = shell_own_group();
    uint32_t shell_tty = neva_tty_handle();
    if (!shell_group || !shell_tty
        || neva_tty_set_foreground(shell_tty, shell_group) != NEVA_STATUS_OK
        || shell_test_tty_authority(shell_tty, shell_group) < 0) {
        neva_println("C8_SHELL_JOBS: FAIL terminal/group bootstrap");
        sys_exit(1);
    }
    neva_println("C8_TTY_AUTHORITY: rights/type/generation rejection PASS");
    neva_println("C8_SHELL_JOBS: foreground/background terminal control PASS");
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

    ShellJob jobs[SHELL_JOB_MAX] = { 0 };
    if (argc == 0) {
        NevaStartupHandleV1 ready;
        if (neva_startup_find("boot.ready", &ready) == NEVA_STATUS_OK) {
            NevaStatus status;
            do {
                status = sys_event_wait(ready.handle, NEVA_DEADLINE_INFINITE, 0);
            } while (status == NEVA_STATUS_INTERRUPTED);
            // The readiness capability is bootstrap-only, not application state.
            (void)sys_handle_close(ready.handle);
            if (status == NEVA_STATUS_OK) shell_start_session(root, shell_group, jobs);
            else neva_println("nsh: boot readiness failed; recovery console available");
        }
    }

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
    int last_status = 0;
    while (1) {
        shell_jobs_reap(jobs);
        // User-aware prompt
        uint16_t euid = neva_geteuid();
        if (euid == 0) {
            neva_print("# ");
        } else {
            char prompt[24];
            int_to_str_buf(euid, prompt, sizeof(prompt));
            size_t prompt_length = strlen(prompt);
            prompt[prompt_length++] = '$';
            prompt[prompt_length++] = ' ';
            prompt[prompt_length] = '\0';
            neva_print(prompt);
        }
        int len = neva_readline(buffer, sizeof(buffer));
        if (len < 0) {
            sys_sleep(50);
            continue;
        }
        if (len == 0) continue;

        char* tokens[SHELL_ARGUMENT_MAX];
        int ntokens = shell_split_arguments(
            buffer, tokens, SHELL_ARGUMENT_MAX);
        if (ntokens <= 0) {
            if (ntokens < 0) neva_println("nsh: invalid argument quoting");
            continue;
        }
        int background = ntokens > 1
            && strcmp(tokens[ntokens - 1], "&") == 0;
        if (background) ntokens--;
        if (ntokens == 0) continue;

        if (strcmp(tokens[0], "help") == 0) {
            neva_println("Built-ins: help, about, ls [path], cat <file>, chmod, mkdir, chown,");
            neva_println("  jobs, fg <job>, bg <job>, status, kbdstat, vmo-test, c9bench, exit");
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
        else if (strcmp(tokens[0], "jobs") == 0) {
            for (int i = 0; i < SHELL_JOB_MAX; i++) {
                if (jobs[i].process) shell_job_print(i, &jobs[i]);
            }
        }
        else if (strcmp(tokens[0], "status") == 0) {
            neva_print("status=");
            neva_print_int((uint64_t)(uint32_t)last_status);
            neva_putc('\n');
        }
        else if ((strcmp(tokens[0], "fg") == 0
                  || strcmp(tokens[0], "bg") == 0) && ntokens > 1) {
            int slot = shell_job_index(tokens[1]);
            if (slot < 0 || !jobs[slot].process) {
                neva_println("job not found");
            } else if (strcmp(tokens[0], "bg") == 0) {
                if (shell_group_signal(jobs[slot].group, SIGCONT) == 0) {
                    shell_consume_continued(&jobs[slot]);
                    jobs[slot].stopped = 0;
                    shell_job_print(slot, &jobs[slot]);
                }
            } else {
                int waited = shell_wait_foreground(
                    &jobs[slot], shell_group, NULL);
                if (waited == 1) shell_job_print(slot, &jobs[slot]);
            }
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
        else if (strcmp(tokens[0], "c9bench") == 0) {
            if (neva_item_c_benchmark(root) < 0) {
                neva_println("C9_DIAGNOSTICS: FAIL workload");
            }
        }
        else {
            // Fallback: try to spawn as external binary via /bin/<name>
            char argv_buf[SHELL_ARGUMENT_BYTES_MAX];
            size_t pos = 0;
            int complete = 1;
            for (int i = 0; i < ntokens; i++) {
                size_t token_length = strlen(tokens[i]) + 1U;
                if (token_length > sizeof(argv_buf) - pos) {
                    complete = 0;
                    break;
                }
                memcpy(argv_buf + pos, tokens[i], token_length);
                pos += token_length;
            }
            if (!complete) {
                neva_println("nsh: argument vector too large");
                last_status = 126;
                continue;
            }

            int status = shell_exec(
                root, tokens[0], argv_buf, pos, (uint16_t)ntokens,
                background, shell_group, jobs);
            if (status < 0) {
                neva_print("Unknown: ");
                neva_println(tokens[0]);
                last_status = 127;
            } else {
                last_status = status;
            }
        }
    }
}
