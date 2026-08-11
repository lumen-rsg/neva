//
// Item C4 counter-event and blocking child-wait integration coverage.
//

#include "libneva.h"

#define THREAD_BLOCKED_VALUE 2U
#define PROC_INFO_CAPACITY 32U

typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t pad;
} ProcInfoEntry;

static void fail(const char* reason) {
    neva_print("EVENT_WAIT_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static void interrupt_handler(int signal_number) {
    (void)signal_number;
}

static uint64_t deadline_after_ms(uint64_t milliseconds) {
    uint64_t uptime_ms = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    return (uptime_ms + milliseconds) * 1000000ULL;
}

static int child_is_blocked(uint32_t pid) {
    ProcInfoEntry entries[PROC_INFO_CAPACITY];
    uint64_t count = sys_rpc(3, SYSTEM_RPC_PROC_LIST,
                             (uint64_t)(uintptr_t)entries, sizeof(entries));
    for (uint64_t i = 0; i < count && i < PROC_INFO_CAPACITY; i++) {
        if (entries[i].pid == pid) return entries[i].state == THREAD_BLOCKED_VALUE;
    }
    return 0;
}

static int wait_until_blocked(uint32_t pid) {
    for (int round = 0; round < 128; round++) {
        if (child_is_blocked(pid)) return 0;
        sys_yield();
    }
    return -1;
}

static NevaStatus event_wait_raw(uint64_t handle, uint64_t deadline_ns,
                                 uint64_t flags) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = deadline_ns;
    register uint64_t x2 __asm__("x2") = flags;
    register uint64_t x8 __asm__("x8") = SYS_EVENT_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static NevaStatus wait_raw_options(uint64_t options) {
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x1 __asm__("x1") = options;
    register uint64_t x2 __asm__("x2") = NEVA_DEADLINE_INFINITE;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_WAIT;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        : "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static void test_counter_contract(void) {
    if (sys_event_create(0, 0) != NEVA_STATUS_INVALID_ARGUMENT
        || sys_event_create(2, 1) != NEVA_STATUS_INVALID_ARGUMENT) {
        fail("create validation");
    }

    int64_t created = sys_event_create(2, 3);
    if (created <= 0) fail("counter create");
    uint32_t event = (uint32_t)created;
    if (sys_event_wait(event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_OK
        || sys_event_wait(event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_OK
        || sys_event_wait(event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_WOULD_BLOCK
        || sys_event_signal(event, 4) != NEVA_STATUS_OVERFLOW
        || sys_event_wait(event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_WOULD_BLOCK
        || sys_event_signal(event, 3) != NEVA_STATUS_OK
        || sys_event_signal(event, 1) != NEVA_STATUS_OVERFLOW) {
        fail("counter semantics");
    }
    for (int i = 0; i < 3; i++) {
        if (sys_event_wait(event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_OK) {
            fail("counter consume");
        }
    }
    if (sys_event_signal(event, 0) != NEVA_STATUS_INVALID_ARGUMENT
        || sys_event_wait(event, 0, 2U) != NEVA_STATUS_INVALID_ARGUMENT
        || event_wait_raw(event, 0, 1ULL << 32) != NEVA_STATUS_INVALID_ARGUMENT
        || event_wait_raw((1ULL << 32) | event, 0, EVENT_WAIT_NONBLOCK)
            != NEVA_STATUS_BAD_HANDLE
        || sys_event_signal(1, 1) != NEVA_STATUS_BAD_HANDLE
        || sys_event_wait(1, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_BAD_HANDLE
        || sys_handle_close(event) != 0) {
        fail("event validation");
    }
}

static void test_event_rights(void) {
    int64_t created = sys_event_create(0, 2);
    if (created <= 0) fail("rights create");
    uint32_t event = (uint32_t)created;
    if (sys_ns_register("c4.event.read", event, HANDLE_RIGHT_READ) != 0
        || sys_ns_register("c4.event.write", event, HANDLE_RIGHT_WRITE) != 0) {
        fail("rights publish");
    }
    uint32_t read_event = sys_ns_lookup("c4.event.read");
    uint32_t write_event = sys_ns_lookup("c4.event.write");
    if (read_event == NEVA_INVALID_HANDLE || write_event == NEVA_INVALID_HANDLE
        || sys_event_signal(read_event, 1) != NEVA_STATUS_BAD_HANDLE
        || sys_event_wait(write_event, 0, EVENT_WAIT_NONBLOCK)
            != NEVA_STATUS_BAD_HANDLE
        || sys_event_signal(write_event, 1) != NEVA_STATUS_OK
        || sys_event_wait(read_event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_OK
        || sys_handle_close(read_event) != 0
        || sys_handle_close(write_event) != 0
        || sys_handle_close(event) != 0) {
        fail("event rights");
    }
}

static void event_wait_child(uint32_t event, int expected, int exit_code) {
    NevaStatus status = sys_event_wait(event, NEVA_DEADLINE_INFINITE, 0);
    sys_exit(status == expected ? exit_code : 1);
}

static void test_fifo_and_overflow(void) {
    int64_t created = sys_event_create(0, 1);
    if (created <= 0) fail("fifo create");
    uint32_t event = (uint32_t)created;

    int64_t first = sys_fork();
    if (first == 0) event_wait_child(event, NEVA_STATUS_OK, 31);
    if (first < 0 || wait_until_blocked((uint32_t)first) < 0) fail("first enqueue");

    int64_t second = sys_fork();
    if (second == 0) event_wait_child(event, NEVA_STATUS_OK, 32);
    if (second < 0 || wait_until_blocked((uint32_t)second) < 0) fail("second enqueue");

    if (sys_event_signal(event, 4) != NEVA_STATUS_OVERFLOW
        || !child_is_blocked((uint32_t)first)
        || !child_is_blocked((uint32_t)second)) {
        fail("overflow atomicity");
    }
    if (sys_event_signal(event, 1) != NEVA_STATUS_OK) fail("first signal");
    NevaWaitResult report = sys_wait_raw(
        0, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_OK || report.child_pid != (uint32_t)first
        || report.exit_status != 31 || report.kind != WAIT_KIND_EXITED) {
        fail("event fifo");
    }
    if (sys_event_signal(event, 1) != NEVA_STATUS_OK
        || sys_wait((uint32_t)second) != 32
        || sys_handle_close(event) != 0) {
        fail("second signal");
    }
}

static void test_timeout_interrupt_and_revoke(void) {
    int64_t created = sys_event_create(0, 1);
    if (created <= 0) fail("timeout create");
    uint32_t event = (uint32_t)created;
    uint64_t start = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    if (sys_event_wait(event, deadline_after_ms(20), 0) != NEVA_STATUS_TIMED_OUT
        || sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0) < start + 10) {
        fail("event timeout");
    }

    int64_t child = sys_fork();
    if (child == 0) {
        sys_sigaction(SIGUSR1, interrupt_handler);
        event_wait_child(event, NEVA_STATUS_INTERRUPTED, 41);
    }
    if (child < 0 || wait_until_blocked((uint32_t)child) < 0
        || sys_kill((uint32_t)child, SIGUSR1) != 0
        || sys_wait((uint32_t)child) != 41) {
        fail("event interruption");
    }

    child = sys_fork();
    if (child == 0) event_wait_child(event, NEVA_STATUS_PEER_CLOSED, 42);
    if (child < 0 || wait_until_blocked((uint32_t)child) < 0
        || sys_revoke(event, (uint32_t)child) != 0
        || sys_wait((uint32_t)child) != 42
        || sys_handle_close(event) != 0) {
        fail("event revocation");
    }
}

static void test_child_wait_contract(void) {
    NevaWaitResult report = sys_wait_raw(
        0, WAIT_REPORT_EXITED | WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_NO_CHILD) fail("no child");

    int64_t exited = sys_fork();
    if (exited == 0) sys_exit(50);
    if (exited < 0) fail("exit before wait fork");
    sys_sleep(20);
    report = sys_wait_raw((uint32_t)exited, WAIT_REPORT_EXITED,
                          NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_OK
        || report.child_pid != (uint32_t)exited || report.exit_status != 50
        || report.kind != WAIT_KIND_EXITED) {
        fail("exit before wait");
    }

    int64_t child = sys_fork();
    if (child == 0) {
        sys_sleep(40);
        sys_exit(51);
    }
    report = sys_wait_raw((uint32_t)child, WAIT_REPORT_EXITED | WAIT_NOHANG,
                          NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_WOULD_BLOCK
        || sys_wait((uint32_t)child) != 51) {
        fail("wait nohang");
    }

    int64_t slow = sys_fork();
    if (slow == 0) {
        sys_sleep(40);
        sys_exit(61);
    }
    int64_t fast = sys_fork();
    if (fast == 0) sys_exit(62);
    if (slow < 0 || fast < 0) fail("wait any fork");
    report = sys_wait_raw(0, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_OK || report.child_pid != (uint32_t)fast
        || report.exit_status != 62 || sys_wait((uint32_t)slow) != 61) {
        fail("wait any order");
    }

    int64_t created = sys_event_create(0, 1);
    if (created <= 0) fail("wait timeout event");
    uint32_t event = (uint32_t)created;
    child = sys_fork();
    if (child == 0) event_wait_child(event, NEVA_STATUS_PEER_CLOSED, 63);
    if (child < 0 || wait_until_blocked((uint32_t)child) < 0) {
        fail("wait timeout setup");
    }
    report = sys_wait_raw((uint32_t)child, WAIT_REPORT_EXITED,
                          deadline_after_ms(20));
    if (report.status != NEVA_STATUS_TIMED_OUT
        || sys_revoke(event, (uint32_t)child) != 0
        || sys_wait((uint32_t)child) != 63
        || sys_handle_close(event) != 0) {
        fail("wait timeout");
    }

    uint32_t parent_pid = sys_getpid();
    sys_sigaction(SIGUSR2, interrupt_handler);
    child = sys_fork();
    if (child == 0) {
        sys_sleep(20);
        if (sys_kill(parent_pid, SIGUSR2) != 0) sys_exit(1);
        sys_exit(64);
    }
    report = sys_wait_raw((uint32_t)child, WAIT_REPORT_EXITED,
                          NEVA_DEADLINE_INFINITE);
    if (report.status != NEVA_STATUS_INTERRUPTED) {
        fail("wait interruption");
    }
    (void)sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    if (sys_wait((uint32_t)child) != 64) fail("wait interruption retry");

    if (sys_wait_raw(0, 0, NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_wait_raw(0, WAIT_REPORT_STOPPED, NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_NOT_SUPPORTED
        || wait_raw_options((1ULL << 32) | WAIT_REPORT_EXITED)
            != NEVA_STATUS_INVALID_ARGUMENT) {
        fail("wait validation");
    }
}

void main(void) {
    test_counter_contract();
    test_event_rights();
    test_fifo_and_overflow();
    test_timeout_interrupt_and_revoke();
    test_child_wait_contract();
    neva_println("EVENT_WAIT_TEST: PASS");
    sys_exit(0);
}
