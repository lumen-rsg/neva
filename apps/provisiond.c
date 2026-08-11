// One-shot first-boot provisioning unit. Its only writable authority is the
// explicitly named bootstrap VFS capability supplied by initd.

#include "libneva.h"

#define INITD_CONTROL_READY 1U

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static void write_file(uint32_t vfs, const char* path, const char* content,
                       uint32_t mode) {
    uint32_t file = (uint32_t)sys_rpc(
        vfs, VFS_RPC_CREATE, (uint64_t)(uintptr_t)path, mode);
    if (file == 0 || file == UINT32_MAX
        || sys_rpc(file, FILE_RPC_WRITE, (uint64_t)(uintptr_t)content,
                   strlen(content)) == (uint64_t)-1) {
        neva_println("provisiond: write failed");
        sys_exit(1);
    }
    if (mode != 0) (void)sys_rpc(file, FILE_RPC_CHMOD, mode, 0);
    (void)sys_handle_close(file);
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_print("provisiond: readiness status=");
        neva_print_int((uint64_t)(int64_t)result.status);
        neva_putc('\n');
        neva_println("provisiond: readiness failed");
        sys_exit(1);
    }
}

void main(void) {
    uint32_t vfs = startup_handle("vfs", 0);
    if (!vfs) sys_exit(1);
    (void)sys_rpc(vfs, VFS_RPC_MKDIR, (uint64_t)(uintptr_t)"/etc", 0);
    (void)sys_rpc(vfs, VFS_RPC_MKDIR, (uint64_t)(uintptr_t)"/home", 0);
    (void)sys_rpc(vfs, VFS_RPC_MKDIR, (uint64_t)(uintptr_t)"/root", 0);

    uint32_t existing = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/etc/passwd", 0);
    uint64_t existing_size = 0;
    if (existing != NEVA_INVALID_HANDLE && existing != UINT32_MAX) {
        existing_size = sys_rpc(existing, FILE_RPC_SIZE, 0, 0);
        (void)sys_handle_close(existing);
    }
    if (existing_size == 0) {
        write_file(vfs, "/etc/passwd", "root:x:0:0:root:/root:/bin/nsh\n", 0644);
        write_file(vfs, "/etc/shadow", "root:!:0:0:99999:7:::\n", 0600);
        write_file(vfs, "/etc/group", "root:x:0:\n", 0644);
    }
    neva_println("provisiond: complete");
    notify_ready();
    sys_exit(0);
}
