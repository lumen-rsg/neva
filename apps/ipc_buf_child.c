//
// ipc_buf_child — Test IPC data buffer transfer (child/sender side)
//
// Sends a buffered message to the parent, then receives a buffered reply.
//

#include "libneva.h"

void main(void) {
    uint32_t parent_pid = 0;
    // In Neva, getppid isn't available, but we know pid 10 is init.
    // The parent spawns us, so we look up parent from getppid via
    // a simple approach: the parent PID is passed via argv or we find it.
    // Actually, the parent blocks on IPC_RECV before we send, so just
    // use PID 1 less than ours... but that's fragile.
    // Better: parent_pid is the init process (pid 10 by default).
    // Actually in Neva the init shell spawns with its own PID. Let's
    // just try the convention that parent sends to us by spawning.
    // Since we're the child, we need to find the parent PID.
    // Simplest: use argv from parent.

    // For now, we know parent is the one who spawned us.
    // We'll use the fact that init is pid 10 and spawn assigns sequential PIDs.
    // Actually, let's just use a different approach: child calls IPC_RECV first
    // but that won't work since parent is already waiting for us.
    //
    // Let's just have the child CALL the parent. We need the parent PID.
    // The parent spawns us, and its PID is our parent_pid.
    // There's no getppid syscall, but we can find it:
    // For testing, parent_pid is typically 10 (init) + 1 for each spawn before us.
    // Actually the simplest: just hardcode looking for any process that's RECVing.
    // But IPC_CALL needs a specific target PID.
    //
    // Let's use the approach: parent spawns us with argv containing its PID.
    // OR: use the fact that parent is our parent_pid field... but we don't have
    // a syscall for that. Let's just use PID 10 (init's default).
    // Wait - the parent (ipc_buf_parent) is launched by init's "run" command,
    // which spawns it. So ipc_buf_parent gets pid=11 (or similar), then
    // ipc_buf_child gets pid=12 (or similar).
    //
    // Better approach: child just receives first, parent sends first.
    // No — parent RECVs first. So child should CALL parent.
    //
    // The real issue: we need the parent's PID. Since there's no getppid(),
    // let's use a workaround: iterate PIDs and try to call.
    // Actually the simplest fix: let's just have the child try to call
    // back the parent by guessing. Since parent is always spawned just
    // before child, parent_pid = child_pid - 1.
    //
    // Even simpler: parent gets child_pid from spawn return. But child
    // doesn't know parent_pid. Let's change the approach:
    // Parent will register itself in the nameserver, child looks it up.

    // Actually, we have a simpler approach: the child knows its own PID.
    // Parent PID = child PID - 1 (parent was spawned first, then spawns child).
    // This works because PIDs are sequential in Neva.
    uint32_t my_pid = sys_getpid();
    parent_pid = my_pid - 1;

    // Send a buffered message to parent
    char payload[] = "hello from child!";
    neva_print("[buf_child] sending buffered message to pid=");
    neva_print_int(parent_pid);
    neva_print("\n");

    uint64_t invalid = sys_ipc_call_buf(parent_pid, 41,
                                        (const void*)0x30000000ULL, 16, 0, 0);
    uint64_t oversized = sys_ipc_call_buf(parent_pid, 41, payload, 4096, 0, 0);
    if (invalid != (uint64_t)-1 || oversized != (uint64_t)-1) {
        neva_println("[buf_child] FAIL: invalid buffer accepted");
        sys_exit(0);
    }

    uint64_t result = sys_ipc_call_buf(parent_pid, 42,
                                        payload, 18, 0, 0);

    if (result == (uint64_t)-1) {
        neva_println("[buf_child] FAIL: ipc_call_buf returned -1");
        sys_exit(0);
    }

    neva_print("[buf_child] call returned: ");
    neva_print_int(result);
    neva_print("\n");

    if (payload[0] != 'H') {
        neva_println("[buf_child] FAIL: reply buffer was not copied back");
        sys_exit(0);
    }

    neva_println("[buf_child] PASS");
}
