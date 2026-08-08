//
// revoke_test — Test capability revocation
//
// Forks a child, transfers a handle via IPC, revokes it from the child,
// then verifies the child can no longer use it.
//

#include "libneva.h"

#define TEST_RIGHT_READ     (1U << 0)
#define TEST_RIGHT_RPC      (1U << 2)
#define TEST_RIGHT_TRANSFER (1U << 3)
#define TEST_RIGHT_ALL      (TEST_RIGHT_READ | (1U << 1) | \
                             TEST_RIGHT_RPC | TEST_RIGHT_TRANSFER)

void main(void) {
    neva_println("[revoke] starting test");
    int pass = 1;

    // Look up the console handle via nameserver
    uint32_t vfs_h = sys_ns_lookup("vfs");
    neva_print("[revoke] vfs handle=");
    neva_print_int(vfs_h);
    neva_print("\n");

    // Register an attenuated VFS capability, then try to amplify it through a
    // second registration. The final handle must still lack RPC authority.
    int attenuated_rc = sys_ns_register(
        "revoke-vfs-attenuated", vfs_h,
        TEST_RIGHT_READ | TEST_RIGHT_TRANSFER);
    uint32_t attenuated_h = sys_ns_lookup("revoke-vfs-attenuated");
    int chained_rc = sys_ns_register(
        "revoke-vfs-chained", attenuated_h, TEST_RIGHT_ALL);
    uint32_t chained_h = sys_ns_lookup("revoke-vfs-chained");
    char list_buf[16];
    uint64_t amplified_rpc = sys_rpc(
        chained_h, VFS_RPC_LIST, (uint64_t)list_buf, sizeof(list_buf));
    if (attenuated_rc != 0 || attenuated_h == 0 || chained_rc != 0
        || chained_h == 0 || amplified_rpc != (uint64_t)-1) {
        neva_println("[revoke] FAIL: nameserver amplified rights");
        pass = 0;
    } else {
        neva_println("[revoke] nameserver rights attenuation PASS");
    }

    uint32_t console_h = sys_ns_lookup("console");
    int console_register_rc = sys_ns_register(
        "revoke-console-transfer", console_h, TEST_RIGHT_TRANSFER);
    uint32_t transfer_only_console = sys_ns_lookup("revoke-console-transfer");
    uint64_t console_child = sys_spawn_with_console(
        "test_console_rights", transfer_only_console, NULL, 0);
    int console_child_status = console_child == (uint64_t)-1
        ? -1 : sys_wait((uint32_t)console_child);
    if (console_register_rc != 0 || transfer_only_console == 0
        || console_child == (uint64_t)-1 || console_child_status != 0) {
        neva_println("[revoke] FAIL: spawn amplified console rights");
        pass = 0;
    } else {
        neva_println("[revoke] spawn console attenuation PASS");
    }

    // Fork a child
    int64_t fork_ret = sys_fork();
    if (fork_ret < 0) {
        neva_println("[revoke] FAIL: fork failed");
        sys_exit(0);
    }

    if (fork_ret == 0) {
        // === CHILD ===
        // Child has inherited the vfs handle from parent
        neva_print("[revoke_child] my vfs handle=");
        neva_print_int(vfs_h);
        neva_print("\n");

        // Try using the handle (should work before revocation)
        // Use method=1 (OPEN) with an invalid pointer — we just test that
        // the kernel resolves the handle. A fault return is OK, what matters
        // is it doesn't return -1 (which means handle invalid).
        char buf[64];
        uint64_t r1 = sys_rpc(vfs_h, VFS_RPC_LIST, (uint64_t)buf, 64);
        neva_print("[revoke_child] pre-revoke rpc result=");
        neva_print_int((int)r1);
        neva_print("\n");

        // Wait for parent to revoke (yield a few times)
        sys_yield();
        sys_yield();
        sys_yield();
        sys_yield();
        sys_yield();

        // Try using the handle after revocation (should fail)
        uint64_t r2 = sys_rpc(vfs_h, VFS_RPC_LIST, (uint64_t)buf, 64);
        neva_print("[revoke_child] post-revoke rpc result=");
        neva_print_int((int)r2);
        neva_print("\n");

        if (r2 == (uint64_t)-1) {
            neva_println("[revoke_child] handle correctly revoked");
        } else {
            neva_println("[revoke_child] FAIL: handle still works after revoke");
            pass = 0;
        }

        if (pass) {
            neva_println("[revoke_child] PASS");
        } else {
            neva_println("[revoke_child] FAIL");
        }
        sys_exit(0);
    }

    // === PARENT ===
    uint32_t child_pid = (uint32_t)fork_ret;
    neva_print("[revoke] child pid=");
    neva_print_int(child_pid);
    neva_print("\n");

    // Let child use the handle first
    sys_yield();
    sys_yield();

    // Revoke the vfs handle from child
    neva_println("[revoke] revoking child's vfs handle...");
    int result = sys_revoke(vfs_h, child_pid);
    neva_print("[revoke] revoke result=");
    neva_print_int(result);
    neva_print("\n");

    if (result != 0) {
        neva_println("[revoke] FAIL: revoke returned error");
        pass = 0;
    }

    // Wait for child to finish
    sys_wait(child_pid);

    // Test 2: Revoke without TRANSFER right should fail
    // We can't easily test this since all inherited handles have ALL rights.
    // The revoke syscall itself checks HANDLE_RIGHT_TRANSFER.

    if (pass) {
        neva_println("[revoke] PASS");
    } else {
        neva_println("[revoke] FAIL");
    }
}
