#include "libneva.h"

#define IPC_SAMPLE_COUNT 256U
#define STORAGE_BYTES (1024U * 1024U)
#define BLOCK_BYTES 4096U

static uint64_t counter_read(void) {
    return sys_rpc(3, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
}

static int run_ipc_baseline(void) {
    uint64_t child = sys_spawn("item_b_baseline_peer");
    if (child == (uint64_t)-1) return -1;

    for (uint32_t i = 0; i < IPC_SAMPLE_COUNT; i++) {
        IpcMessage message;
        if (sys_ipc_recv(&message) == 0 || message.method != 1
            || message.arg0 != i) {
            return -1;
        }
        sys_ipc_reply(i, 0);
    }
    return sys_wait((uint32_t)child);
}

static int run_storage_baseline(void) {
    static uint8_t block[BLOCK_BYTES];
    uint32_t vfs = neva_catalog_lookup("vfs");
    if (vfs == 0) {
        neva_println("ITEM_B_BASELINE: storage_stage=lookup");
        return -1;
    }
    for (uint32_t i = 0; i < BLOCK_BYTES; i++) block[i] = (uint8_t)i;

    (void)sys_rpc(vfs, VFS_RPC_UNLINK, (uint64_t)"/tmp/item-b-baseline", 0);
    uint64_t file = sys_rpc(vfs, VFS_RPC_CREATE,
                            (uint64_t)"/tmp/item-b-baseline", 0600);
    if (file == (uint64_t)-1 || file == 0) {
        neva_println("ITEM_B_BASELINE: storage_stage=create");
        return -1;
    }

    uint64_t write_start = counter_read();
    for (uint32_t offset = 0; offset < STORAGE_BYTES; offset += BLOCK_BYTES) {
        if (sys_rpc((uint32_t)file, FILE_RPC_WRITE,
                    (uint64_t)block, BLOCK_BYTES) != BLOCK_BYTES) {
            neva_print("ITEM_B_BASELINE: storage_stage=write offset=");
            neva_print_int(offset);
            neva_println("");
            sys_handle_close((uint32_t)file);
            return -1;
        }
    }
    uint64_t write_ticks = counter_read() - write_start;

    if (sys_rpc((uint32_t)file, FILE_RPC_SEEK, 0, 0) != 0) {
        neva_println("ITEM_B_BASELINE: storage_stage=seek");
        sys_handle_close((uint32_t)file);
        return -1;
    }
    uint64_t read_start = counter_read();
    for (uint32_t offset = 0; offset < STORAGE_BYTES; offset += BLOCK_BYTES) {
        if (sys_rpc((uint32_t)file, FILE_RPC_READ,
                    (uint64_t)block, BLOCK_BYTES) != BLOCK_BYTES) {
            neva_print("ITEM_B_BASELINE: storage_stage=read offset=");
            neva_print_int(offset);
            neva_println("");
            sys_handle_close((uint32_t)file);
            return -1;
        }
    }
    uint64_t read_ticks = counter_read() - read_start;

    sys_handle_close((uint32_t)file);
    if (sys_rpc(vfs, VFS_RPC_UNLINK,
                (uint64_t)"/tmp/item-b-baseline", 0) != 0) {
        neva_println("ITEM_B_BASELINE: storage_stage=unlink");
        return -1;
    }

    neva_print("ITEM_B_BASELINE: storage_1m_write_ticks=");
    neva_print_int(write_ticks);
    neva_print(" read_ticks=");
    neva_print_int(read_ticks);
    neva_print(" block_bytes=4096 cpu=");
    neva_print_int(sys_rpc(3, SYSTEM_RPC_GET_CPU_ID, 0, 0));
    neva_println("");
    sys_handle_close(vfs);
    return 0;
}

void main(void) {
    neva_print("ITEM_B_BASELINE: counter_hz=");
    neva_print_int(sys_rpc(3, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0));
    neva_println(" environment=qemu-cortex-a72 placement=uncontrolled");

    if (run_ipc_baseline() != 0) {
        neva_println("ITEM_B_BASELINE: FAIL (IPC)");
        sys_exit(1);
    }
    if (run_storage_baseline() != 0) {
        neva_println("ITEM_B_BASELINE: FAIL (storage)");
        sys_exit(1);
    }
    neva_println("ITEM_B_BASELINE: PASS");
    sys_exit(0);
}
