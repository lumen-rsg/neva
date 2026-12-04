//
// ttyd — bounded EL0 terminal and PTY line discipline
//

#include "libneva.h"
#include "signal.h"
#include "console_limits.h"

#define TTY_UART_OBJECT_ID 1ULL
#define TTY_CLIENT_CONTROLLER_ID 2ULL
#define TTY_EDIT_CAPACITY 255U
#define INITD_CONTROL_READY 1U

typedef struct {
    uint8_t bytes[NEVA_TTY_INPUT_CAPACITY];
    uint16_t head;
    uint16_t count;
} InputQueue;

typedef struct {
    uint8_t bytes[NEVA_TTY_OUTPUT_CAPACITY];
    uint16_t head;
    uint16_t count;
} OutputQueue;

typedef struct {
    uint8_t active;
    uint8_t uart;
    uint8_t hung_up;
    uint8_t eof_pending;
    uint32_t flags;
    uint32_t rows;
    uint32_t columns;
    uint32_t foreground_group;
    uint32_t foreground_generation;
    uint64_t session_id;
    uint64_t terminal_id;
    uint64_t last_heartbeat_ms;
    NevaTtyAttributesV1 attributes;
    InputQueue input;
    OutputQueue output;
    uint8_t edit[TTY_EDIT_CAPACITY];
    uint16_t edit_length;
    uint32_t input_queue_rejects;
    uint32_t output_queue_rejects;
} TtyState;

// Read-only QEMU snapshots inspect these scalars without shipping EL0 DWARF.
// Keep the diagnostic layout in tools/qemu_snapshot.py synchronized.
_Static_assert(sizeof(TtyState) == 1136 && offsetof(TtyState, flags) == 4
    && offsetof(TtyState, foreground_group) == 16 && offsetof(TtyState, foreground_generation) == 20
    && offsetof(TtyState, session_id) == 24 && offsetof(TtyState, edit_length) == 1120
    && offsetof(TtyState, input.head) == 344 && offsetof(TtyState, input.count) == 346
    && offsetof(TtyState, output.count) == 862, "update QEMU terminal snapshot layout");

static uint32_t g_port;
static uint32_t g_binding;
static uint32_t g_console;
static uint32_t g_system;
static uint32_t g_state_event;
static TtyState g_uart;
static TtyState g_pairs[NEVA_TTY_MAX_PAIRS];

typedef struct {
    uint64_t job_control_id;
    uint32_t session_leader;
    uint32_t owner_uid;
    uint8_t posix;
    uint8_t granted;
    uint8_t unlocked;
    uint8_t slave_opened;
    uint8_t minimum;
    uint8_t timeout_deciseconds;
    uint8_t quit;
    uint8_t input_flags;
    uint8_t extended;
    // Byte/record-end/empty-EOF markers preserve canonical record boundaries.
    uint8_t input_kind[NEVA_TTY_INPUT_CAPACITY];
} TtyOwnership;

static TtyOwnership g_uart_owner;
static TtyOwnership g_pair_owners[NEVA_TTY_MAX_PAIRS];
static uint64_t g_next_terminal_id;

static TtyOwnership* tty_owner(TtyState* tty) {
    return tty == &g_uart ? &g_uart_owner : &g_pair_owners[tty - g_pairs];
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    return neva_startup_find(name, &record) == NEVA_STATUS_OK
            && (type == 0 || record.object_type == type)
        ? record.handle : NEVA_INVALID_HANDLE;
}

static uint64_t uptime_ms(void) {
    return sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);
}

static void state_changed(void) {
    (void)sys_event_signal(g_state_event, 1);
}

static int input_push(TtyState* tty, uint8_t byte) {
    if (tty->input.count >= NEVA_TTY_INPUT_CAPACITY) {
        if (tty->input_queue_rejects != UINT32_MAX) {
            tty->input_queue_rejects++;
        }
        return -1;
    }
    uint16_t tail = (uint16_t)((tty->input.head + tty->input.count)
                               % NEVA_TTY_INPUT_CAPACITY);
    tty->input.bytes[tail] = byte;
    tty_owner(tty)->input_kind[tail] = 0;
    tty->input.count++;
    return 0;
}

static int input_pop(TtyState* tty, uint8_t* byte) {
    if (tty->input.count == 0) return -1;
    *byte = tty->input.bytes[tty->input.head];
    tty->input.head = (uint16_t)((tty->input.head + 1U)
                                 % NEVA_TTY_INPUT_CAPACITY);
    tty->input.count--;
    return 0;
}

static int output_push(TtyState* tty, const uint8_t* bytes, uint32_t count) {
    if (count > NEVA_TTY_OUTPUT_CAPACITY - tty->output.count) {
        if (tty->output_queue_rejects != UINT32_MAX) {
            tty->output_queue_rejects++;
        }
        return -1;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint16_t tail = (uint16_t)((tty->output.head + tty->output.count)
                                   % NEVA_TTY_OUTPUT_CAPACITY);
        tty->output.bytes[tail] = bytes[i];
        tty->output.count++;
    }
    return 0;
}

static int output_pop(TtyState* tty, uint8_t* byte) {
    if (tty->output.count == 0) return -1;
    *byte = tty->output.bytes[tty->output.head];
    tty->output.head = (uint16_t)((tty->output.head + 1U)
                                  % NEVA_TTY_OUTPUT_CAPACITY);
    tty->output.count--;
    return 0;
}

static NevaStatus tty_write_output(TtyState* tty, const uint8_t* bytes,
                                   uint32_t count) {
    if (!tty || !bytes || count == 0 || count > NEVA_TTY_IO_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (tty->hung_up) return NEVA_STATUS_PEER_CLOSED;
    if (tty->uart) {
        // PRINT's bound includes its terminating NUL. A full 512-byte tty
        // payload therefore needs two console calls; never acknowledge a
        // rejected chunk. Embedded NULs use the byte interface explicitly.
        char text[CONSOLE_RPC_TEXT_MAX];
        uint32_t sent = 0;
        while (sent < count) {
            if (bytes[sent] == 0) {
                if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PUTC, 0, 0) < 0) return NEVA_STATUS_IO;
                sent++;
                continue;
            }
            uint32_t length = 0;
            while (sent + length < count && length < sizeof(text) - 1U && bytes[sent + length]) {
                text[length] = (char)bytes[sent + length];
                length++;
            }
            text[length] = '\0';
            if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PRINT, (uintptr_t)text, 0) < 0)
                return NEVA_STATUS_IO;
            sent += length;
        }
        return NEVA_STATUS_OK;
    }
    int onlcr = (tty->flags & (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR))
        == (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR);
    uint32_t expanded = count;
    if (onlcr) {
        for (uint32_t i = 0; i < count; i++) {
            if (bytes[i] == '\n') expanded++;
        }
    }
    if (expanded > NEVA_TTY_OUTPUT_CAPACITY) return NEVA_STATUS_INVALID_ARGUMENT;
    if (expanded > NEVA_TTY_OUTPUT_CAPACITY - tty->output.count) {
        if (tty->output_queue_rejects != UINT32_MAX) {
            tty->output_queue_rejects++;
        }
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (onlcr && bytes[i] == '\n') {
            static const uint8_t cr = '\r';
            (void)output_push(tty, &cr, 1);
        }
        (void)output_push(tty, &bytes[i], 1);
    }
    state_changed();
    return NEVA_STATUS_OK;
}

static void tty_echo(TtyState* tty, const uint8_t* bytes, uint32_t count) {
    if ((tty->flags & NEVA_TTY_FLAG_ECHO) != 0) {
        (void)tty_write_output(tty, bytes, count);
    }
}

static void tty_clear_edit(TtyState* tty, int echo) {
    static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
    while (tty->edit_length > 0) {
        tty->edit_length--;
        if (echo) tty_echo(tty, erase_sequence, sizeof(erase_sequence));
    }
}

static NevaStatus tty_commit_edit(TtyState* tty, int newline) {
    uint32_t required = tty->edit_length + (newline ? 1U : 0U);
    if (required > NEVA_TTY_INPUT_CAPACITY - tty->input.count) {
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint16_t i = 0; i < tty->edit_length; i++) {
        (void)input_push(tty, tty->edit[i]);
    }
    if (newline) (void)input_push(tty, '\n');
    if (required) {
        uint32_t last = (tty->input.head + tty->input.count - 1U) % NEVA_TTY_INPUT_CAPACITY;
        tty_owner(tty)->input_kind[last] = 1;
    }
    tty->edit_length = 0;
    state_changed();
    return NEVA_STATUS_OK;
}

static void tty_signal_foreground(TtyState* tty, uint32_t signal_number) {
    if (!tty->foreground_group || !tty->foreground_generation) return;
    (void)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_SIGNAL,
                  signal_number, tty->foreground_generation);
}

static NevaStatus tty_input_byte(TtyState* tty, uint8_t byte) {
    if (!tty || tty->hung_up) return NEVA_STATUS_PEER_CLOSED;
    TtyOwnership* owner = tty_owner(tty);
    if (owner->extended || owner->posix) {
        if (owner->input_flags & NEVA_TTY_INPUT_STRIP) byte &= 0x7fU;
        if (byte == '\r') {
            if (owner->input_flags & NEVA_TTY_INPUT_IGNORE_CR) return NEVA_STATUS_OK;
            if (owner->input_flags & NEVA_TTY_INPUT_CR_TO_NL) byte = '\n';
        } else if (byte == '\n' && (owner->input_flags & NEVA_TTY_INPUT_NL_TO_CR)) byte = '\r';
    } else if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) && byte == '\r') byte = '\n';
    if ((tty->flags & NEVA_TTY_FLAG_SIGNALS) != 0
        && ((tty->attributes.intr && byte == tty->attributes.intr)
            || (tty->attributes.susp && byte == tty->attributes.susp)
            || (tty_owner(tty)->quit && byte == tty_owner(tty)->quit))) {
        static const uint8_t interrupt_echo[] = { '^', 'C', '\n' };
        static const uint8_t suspend_echo[] = { '^', 'Z', '\n' };
        static const uint8_t quit_echo[] = { '^', '\\', '\n' };
        tty_signal_foreground(
            tty, byte == tty->attributes.intr ? SIGINT : byte == tty->attributes.susp ? SIGTSTP : SIGQUIT);
        if (!(tty->flags & NEVA_TTY_FLAG_NOFLSH)) {
            tty_clear_edit(tty, 0);
            tty->input.head = tty->input.count = 0;
            tty->output.head = tty->output.count = 0;
        }
        tty_echo(tty,
                 byte == tty->attributes.intr
                    ? interrupt_echo : byte == tty->attributes.susp ? suspend_echo : quit_echo,
                 3);
        state_changed();
        return NEVA_STATUS_OK;
    }
    if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) == 0) {
        if (input_push(tty, byte) < 0) return NEVA_STATUS_WOULD_BLOCK;
        tty_echo(tty, &byte, 1);
        state_changed();
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.erase && byte == tty->attributes.erase) {
        if (tty->edit_length > 0) {
            static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
            tty->edit_length--;
            if ((!owner->extended && !owner->posix) || (tty->flags & NEVA_TTY_FLAG_ECHO_ERASE)) {
                tty_echo(tty, erase_sequence, sizeof(erase_sequence));
            } else tty_echo(tty, &byte, 1);
        }
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.kill && byte == tty->attributes.kill) {
        if (owner->extended || owner->posix) {
            tty_clear_edit(tty, 0);
            uint8_t echo = (tty->flags & NEVA_TTY_FLAG_ECHO_KILL) ? '\n' : byte;
            tty_echo(tty, &echo, 1);
        } else tty_clear_edit(tty, 1);
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.eof && byte == tty->attributes.eof) {
        if (tty->edit_length == 0) {
            if (input_push(tty, 0) < 0) return NEVA_STATUS_WOULD_BLOCK;
            uint32_t last = (tty->input.head + tty->input.count - 1U) % NEVA_TTY_INPUT_CAPACITY;
            tty_owner(tty)->input_kind[last] = 2;
            state_changed();
            return NEVA_STATUS_OK;
        }
        return tty_commit_edit(tty, 0);
    }
    if (byte == '\n') {
        static const uint8_t newline = '\n';
        NevaStatus status = tty_commit_edit(tty, 1);
        if (status == NEVA_STATUS_OK) {
            if (tty->flags & NEVA_TTY_FLAG_ECHO_NEWLINE) (void)tty_write_output(tty, &newline, 1);
            else tty_echo(tty, &newline, 1);
        }
        return status;
    }
    uint32_t edit_capacity = owner->posix || owner->extended ? TTY_EDIT_CAPACITY : 128U;
    if (tty->edit_length >= edit_capacity) {
        return NEVA_STATUS_LIMIT_REACHED;
    }
    tty->edit[tty->edit_length++] = byte;
    tty_echo(tty, &byte, 1);
    return NEVA_STATUS_OK;
}

static NevaStatus tty_input(TtyState* tty, const uint8_t* bytes,
                            uint32_t count) {
    if (!bytes || count == 0 || count > NEVA_TTY_IO_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) == 0
        && count > NEVA_TTY_INPUT_CAPACITY - tty->input.count) {
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint32_t i = 0; i < count; i++) {
        NevaStatus status = tty_input_byte(tty, bytes[i]);
        if (status != NEVA_STATUS_OK) return status;
    }
    return NEVA_STATUS_OK;
}

static void tty_detach_session(TtyState* tty, int signal_leader) {
    TtyOwnership* owner = tty_owner(tty);
    if (owner->session_leader) {
        NevaProcessInfoV1 leader;
        int foreground_leader = tty->foreground_group
            && (NevaStatus)(int64_t)sys_rpc(owner->session_leader, PROCESS_RPC_QUERY,
                (uintptr_t)&leader, sizeof(leader)) == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
                leader.process_id, tty->foreground_generation) == NEVA_STATUS_OK;
        if (signal_leader && !foreground_leader) {
            (void)sys_rpc(owner->session_leader, PROCESS_RPC_SIGNAL, SIGHUP, 0);
        }
        (void)sys_handle_close(owner->session_leader);
        owner->session_leader = 0;
    }
    tty->session_id = 0;
    owner->job_control_id = 0;
    if (tty->foreground_group) {
        tty_signal_foreground(tty, SIGHUP);
        // A stopped foreground job must resume to observe terminal loss.
        if (signal_leader) tty_signal_foreground(tty, SIGCONT);
        (void)sys_handle_close(tty->foreground_group);
        tty->foreground_group = 0;
    }
    state_changed();
}

static void tty_hangup(TtyState* tty) {
    if (!tty || tty->hung_up) return;
    tty->hung_up = 1;
    tty_detach_session(tty, 1);
}

static void tty_init(TtyState* tty, uint64_t terminal_id, int uart) {
    memset(tty, 0, sizeof(*tty));
    tty->active = 1;
    tty_owner(tty)->minimum = 1;
    tty_owner(tty)->quit = 0x1c;
    tty_owner(tty)->input_flags = NEVA_TTY_INPUT_CR_TO_NL;
    tty->uart = uart != 0;
    tty->flags = NEVA_TTY_FLAG_CANONICAL | NEVA_TTY_FLAG_ECHO
        | NEVA_TTY_FLAG_SIGNALS;
    tty->rows = 24;
    tty->columns = 80;
    tty->terminal_id = terminal_id;
    tty->last_heartbeat_ms = uptime_ms();
    tty->attributes = (NevaTtyAttributesV1){
        .magic = NEVA_TTY_ATTRIBUTES_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(tty->attributes),
        .flags = tty->flags,
        .erase = NEVA_TTY_DEFAULT_ERASE,
        .kill = NEVA_TTY_DEFAULT_KILL,
        .eof = NEVA_TTY_DEFAULT_EOF,
        .intr = NEVA_TTY_DEFAULT_INTR,
        .susp = NEVA_TTY_DEFAULT_SUSP,
    };
}

static TtyState* tty_for_invocation(const NevaServiceInvocation* call,
                                    int master) {
    if (!call) return NULL;
    if (!master && call->object_type == NEVA_OBJECT_TYPE_PTY_SLAVE
        && call->object_id == TTY_UART_OBJECT_ID) return &g_uart;
    for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
        if (!g_pairs[i].active) continue;
        uint64_t expected = g_pairs[i].terminal_id - (master ? 1U : 0U);
        if (call->object_id == expected) return &g_pairs[i];
    }
    return NULL;
}

static uint32_t mint_remote(uint32_t type, uint64_t interface_id,
                            uint64_t object_id, uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        g_port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static uint32_t mint_slave(uint64_t object_id, int client, uint32_t access) {
    uint32_t methods = 0;
    for (uint32_t method = PTY_SLAVE_RPC_QUERY;
         method <= PTY_SLAVE_RPC_GET_METADATA; method++) {
        methods |= neva_tty_method_mask(method);
    }
    if (client) methods &= ~(neva_tty_method_mask(PTY_SLAVE_RPC_SET_FOREGROUND)
        | neva_tty_method_mask(PTY_SLAVE_RPC_HANGUP));
    if (client && (access & (NEVA_TTY_OPEN_READ | NEVA_TTY_OPEN_WRITE))) {
        if (!(access & NEVA_TTY_OPEN_READ)) methods &= ~neva_tty_method_mask(PTY_SLAVE_RPC_READ);
        if (!(access & NEVA_TTY_OPEN_WRITE)) methods &= ~neva_tty_method_mask(PTY_SLAVE_RPC_WRITE);
    }
    return mint_remote(NEVA_OBJECT_TYPE_PTY_SLAVE,
                       NEVA_PTY_SLAVE_INTERFACE_ID, object_id, methods);
}

static uint32_t mint_master(uint64_t object_id) {
    uint32_t methods = 0;
    for (uint32_t method = PTY_MASTER_RPC_QUERY;
         method <= PTY_MASTER_RPC_GET_METADATA; method++) {
        methods |= neva_tty_method_mask(method);
    }
    return mint_remote(NEVA_OBJECT_TYPE_PTY_MASTER,
                       NEVA_PTY_MASTER_INTERFACE_ID, object_id, methods);
}

static NevaStatus reply_handle(const NevaServiceInvocation* call, uint32_t handle) {
    if (!handle) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
        return NEVA_STATUS_NO_MEMORY;
    }
    NevaStatus status = sys_service_reply(
        g_binding, call->invocation, NEVA_STATUS_OK, handle);
    if (status != NEVA_STATUS_OK) (void)sys_handle_close(handle);
    return status;
}

static void reply_state_event(const NevaServiceInvocation* call) {
    uint32_t duplicate = sys_handle_dup(
        g_state_event, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    reply_handle(call, duplicate);
}

static void reply_metadata(const NevaServiceInvocation* call, TtyState* tty, int master) {
    NevaStatus status = !tty || !tty->active ? NEVA_STATUS_NOT_FOUND
        : call->payload_length != sizeof(NevaTtyMetadataV1)
            || (call->method != TTY_CONTROLLER_RPC_STAT_SLAVE && call->arg1)
        ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
    if (status == NEVA_STATUS_OK) {
        TtyOwnership* owner = tty_owner(tty);
        NevaTtyMetadataV1* metadata = (void*)(uintptr_t)USER_IPCBUF_BASE;
        *metadata = (NevaTtyMetadataV1){
            .terminal_id = tty->terminal_id - (master ? 1U : 0U),
            .uid = owner->owner_uid,
            .gid = 0,
            .mode = tty->uart ? 0666 : master || !owner->granted ? 0600 : 0620,
        };
    }
    (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
}

static NevaStatus caller_group(const NevaServiceInvocation* call, NevaProcessGroupInfoV1* info) {
    if (!call->handle) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_QUERY,
        (uintptr_t)info, sizeof(*info));
    return status == NEVA_STATUS_OK ? (NevaStatus)(int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_CONTAINS_PROCESS, call->caller_pid, info->generation) : status;
}

static NevaStatus caller_identity(const NevaServiceInvocation* call, NevaProcessInfoV1* info) {
    NevaProcessGroupInfoV1 group;
    NevaStatus status = caller_group(call, &group);
    int64_t process = status == NEVA_STATUS_OK ? (int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS, call->caller_pid, 0) : status;
    if (process <= 0 || process > UINT32_MAX) return (NevaStatus)process;
    status = (NevaStatus)(int64_t)sys_rpc((uint32_t)process, PROCESS_RPC_QUERY,
        (uintptr_t)info, sizeof(*info));
    (void)sys_handle_close((uint32_t)process);
    return status;
}

static TtyState* controlling_terminal(const NevaProcessGroupInfoV1* group) {
    if (!g_uart.hung_up && g_uart.session_id == group->session_id
        && g_uart_owner.job_control_id == group->job_control_id) return &g_uart;
    for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
        if (g_pairs[i].active && !g_pairs[i].hung_up && g_pairs[i].session_id == group->session_id
            && g_pair_owners[i].job_control_id == group->job_control_id) return &g_pairs[i];
    }
    return NULL;
}

static void open_posix_slave(const NevaServiceInvocation* call, TtyState* tty, uint32_t open_flags) {
    NevaProcessGroupInfoV1 own;
    NevaProcessInfoV1 identity;
    NevaStatus status = caller_group(call, &own);
    if (status == NEVA_STATUS_OK) status = caller_identity(call, &identity);
    TtyOwnership* owner = tty ? tty_owner(tty) : NULL;
    if (status == NEVA_STATUS_OK && (!tty || tty->hung_up)) status = NEVA_STATUS_NOT_FOUND;
    if (status == NEVA_STATUS_OK && tty != &g_uart
        && (!owner->granted || !owner->unlocked
            || (identity.euid != 0 && identity.euid != owner->owner_uid
                && (identity.egid != 0 || !(open_flags & NEVA_TTY_OPEN_WRITE)
                    || (open_flags & NEVA_TTY_OPEN_READ))))) status = NEVA_STATUS_ACCESS_DENIED;
    uint32_t leader = 0, foreground = 0;
    if (status == NEVA_STATUS_OK && !(open_flags & NEVA_TTY_OPEN_NOCTTY)
        && !tty->session_id && !controlling_terminal(&own)) {
        int64_t handle = (int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_DUP_SESSION_LEADER, 0, 0);
        NevaProcessInfoV1 leader_info;
        if (handle > 0 && handle <= UINT32_MAX) {
            leader = (uint32_t)handle;
            status = (NevaStatus)(int64_t)sys_rpc(leader, PROCESS_RPC_QUERY,
                (uintptr_t)&leader_info, sizeof(leader_info));
            if (status == NEVA_STATUS_OK && leader_info.process_id != call->caller_pid) {
                (void)sys_handle_close(leader); leader = 0;
            }
            if (status == NEVA_STATUS_OK && leader) {
                foreground = sys_handle_dup(call->handle,
                    HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_SIGNAL);
                if (!foreground) status = NEVA_STATUS_NO_MEMORY;
            }
        } else if (handle == NEVA_STATUS_NO_MEMORY) status = NEVA_STATUS_NO_MEMORY;
    }
    uint32_t slave = status == NEVA_STATUS_OK ? mint_slave(tty->terminal_id, 1, open_flags) : 0;
    if (status == NEVA_STATUS_OK && !slave) status = NEVA_STATUS_NO_MEMORY;
    if (status == NEVA_STATUS_OK) {
        status = reply_handle(call, slave);
        if (status == NEVA_STATUS_OK) {
            owner->slave_opened = 1;
            // All preparation can fail; association publication after successful
            // handle delivery cannot. The next request sees this complete state.
            if (leader) {
                owner->session_leader = leader; leader = 0;
                owner->job_control_id = own.job_control_id;
                tty->session_id = own.session_id;
                tty->foreground_group = foreground; foreground = 0;
                tty->foreground_generation = own.generation;
                state_changed();
            }
        }
    } else {
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    }
    if (leader) (void)sys_handle_close(leader);
    if (foreground) (void)sys_handle_close(foreground);
}

static void serve_controller(const NevaServiceInvocation* call) {
    if (call->method == TTY_CONTROLLER_RPC_DUP_CLIENT) {
        uint32_t methods = neva_tty_method_mask(TTY_CONTROLLER_RPC_QUERY)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_CREATE_PTY)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_OPEN_SLAVE)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_OPEN_CONTROLLING)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_STAT_SLAVE);
        reply_handle(call, mint_remote(NEVA_OBJECT_TYPE_TTY_CONTROLLER,
            NEVA_TTY_CONTROLLER_INTERFACE_ID, TTY_CLIENT_CONTROLLER_ID, methods));
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_OPEN_SLAVE
        || call->method == TTY_CONTROLLER_RPC_OPEN_CONTROLLING
        || call->method == TTY_CONTROLLER_RPC_STAT_SLAVE) {
        TtyState* tty = NULL;
        if (call->method == TTY_CONTROLLER_RPC_OPEN_CONTROLLING) {
            NevaProcessGroupInfoV1 own;
            if (caller_group(call, &own) == NEVA_STATUS_OK) tty = controlling_terminal(&own);
        } else {
            for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
                if (g_pairs[i].active && g_pair_owners[i].posix
                    && g_pairs[i].terminal_id == (call->method == TTY_CONTROLLER_RPC_STAT_SLAVE
                        ? call->arg1 : call->arg0)) tty = &g_pairs[i];
            }
        }
        if (call->method == TTY_CONTROLLER_RPC_STAT_SLAVE) {
            reply_metadata(call, tty, 0);
        } else if (call->payload_length || call->second_handle || (call->arg1 & ~NEVA_TTY_OPEN_FLAGS_MASK)) {
            (void)sys_service_reply(g_binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
        } else open_posix_slave(call, tty, (uint32_t)call->arg1);
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_QUERY) {
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_TTY_MAX_PAIRS, 0);
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_OPEN_UART) {
        if (call->arg0 > NEVA_TTY_OPEN_CLIENT || call->arg1 || call->payload_length
            || call->handle || call->second_handle) {
            (void)sys_service_reply(g_binding, call->invocation,
                                    (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
        } else {
            reply_handle(call, mint_slave(TTY_UART_OBJECT_ID, call->arg0 == NEVA_TTY_OPEN_CLIENT, 0));
        }
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_CREATE_PTY) {
        NevaProcessInfoV1 identity = { 0 };
        NevaStatus status = call->arg0 == NEVA_TTY_CREATE_POSIX
            ? caller_identity(call, &identity) : call->handle ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_OK;
        if ((call->object_id == TTY_CLIENT_CONTROLLER_ID && call->arg0 != NEVA_TTY_CREATE_POSIX)
            || call->arg0 > NEVA_TTY_CREATE_POSIX || call->arg1 || call->payload_length
            || call->second_handle) status = NEVA_STATUS_INVALID_ARGUMENT;
        if (status != NEVA_STATUS_OK) {
            (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
            return;
        }
        for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
            if (g_pairs[i].active) continue;
            uint64_t terminal_id = g_next_terminal_id;
            g_next_terminal_id += 2;
            tty_init(&g_pairs[i], terminal_id, 0);
            g_pair_owners[i] = (TtyOwnership){ .posix = call->arg0 == NEVA_TTY_CREATE_POSIX,
                .owner_uid = identity.uid, .minimum = 1, .quit = 0x1c,
                .input_flags = NEVA_TTY_INPUT_CR_TO_NL };
            if (g_pair_owners[i].posix) {
                g_pairs[i].flags |= NEVA_TTY_FLAG_ECHO_ERASE | NEVA_TTY_FLAG_ECHO_KILL
                    | NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR;
            }
            uint32_t master = mint_master(terminal_id - 1U);
            if (!master) memset(&g_pairs[i], 0, sizeof(g_pairs[i]));
            reply_handle(call, master);
            return;
        }
        (void)sys_service_reply(
            g_binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
        return;
    }
    (void)sys_service_reply(
        g_binding, call->invocation,
        (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
}

static void serve_master(const NevaServiceInvocation* call) {
    TtyState* tty = tty_for_invocation(call, 1);
    if (!tty) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_STALE, 0);
        return;
    }
    if (call->method == PTY_MASTER_RPC_GET_METADATA) {
        reply_metadata(call, tty, 1);
    } else if (call->method == PTY_MASTER_RPC_QUERY) {
        if (call->arg0 == NEVA_TTY_QUERY_READINESS) {
            TtyOwnership* owner = tty_owner(tty);
            int slave_closed = owner->posix && owner->slave_opened
                && sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE, tty->terminal_id,
                           NEVA_OBJECT_TYPE_PTY_SLAVE) == 0;
            uint64_t ready = 0;
            if (tty->output.count > 0) ready |= NEVA_TTY_READY_READABLE;
            if (!tty->hung_up && !slave_closed
                && tty->input.count < NEVA_TTY_INPUT_CAPACITY) {
                ready |= NEVA_TTY_READY_WRITABLE;
            }
            if (tty->hung_up || slave_closed) ready |= NEVA_TTY_READY_HUNG_UP;
            (void)sys_service_reply(g_binding, call->invocation, ready, 0);
        } else {
            uint64_t packed = ((uint64_t)tty->rows << 48)
                | ((uint64_t)tty->columns << 32)
                | ((uint64_t)tty->input.count << 16) | tty->output.count;
            (void)sys_service_reply(g_binding, call->invocation, packed, 0);
        }
    } else if (call->method == PTY_MASTER_RPC_GET_SLAVE_ID) {
        (void)sys_service_reply(g_binding, call->invocation, tty->terminal_id, 0);
    } else if (call->method == PTY_MASTER_RPC_GRANT || call->method == PTY_MASTER_RPC_UNLOCK) {
        TtyOwnership* owner = tty_owner(tty);
        NevaStatus status = !owner->posix || tty->hung_up ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK && call->method == PTY_MASTER_RPC_GRANT) {
            NevaProcessInfoV1 identity;
            status = caller_identity(call, &identity);
            if (status == NEVA_STATUS_OK) { owner->owner_uid = identity.uid; owner->granted = 1; }
        } else if (status == NEVA_STATUS_OK) owner->unlocked = 1;
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_MASTER_RPC_OPEN_SLAVE) {
        if (tty_owner(tty)->posix) {
            (void)sys_service_reply(g_binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        } else reply_handle(call, mint_slave(tty->terminal_id, 0, 0));
    } else if (call->method == PTY_MASTER_RPC_WRITE_INPUT) {
        const uint8_t* bytes = (const uint8_t*)(uintptr_t)USER_IPCBUF_BASE;
        int64_t result = NEVA_STATUS_INVALID_ARGUMENT;
        if (call->payload_length && tty_owner(tty)->posix) {
            uint32_t accepted = 0;
            NevaStatus status = NEVA_STATUS_OK;
            while (accepted < call->payload_length) {
                // Reserve the largest possible echo for this input byte.
                uint32_t echo = 4U;
                if ((tty->flags & (NEVA_TTY_FLAG_ECHO | NEVA_TTY_FLAG_ECHO_NEWLINE))
                    && echo > NEVA_TTY_OUTPUT_CAPACITY - tty->output.count) {
                    status = NEVA_STATUS_WOULD_BLOCK; break;
                }
                status = tty_input_byte(tty, bytes[accepted]);
                if (status != NEVA_STATUS_OK) break;
                accepted++;
            }
            result = accepted ? (int64_t)accepted : status;
        } else if (call->payload_length) result = tty_input(tty, bytes, call->payload_length);
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)result, 0);
    } else if (call->method == PTY_MASTER_RPC_READ_OUTPUT) {
        uint8_t byte;
        TtyOwnership* owner = tty_owner(tty);
        int slave_closed = owner->posix && owner->slave_opened
            && sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE, tty->terminal_id,
                NEVA_OBJECT_TYPE_PTY_SLAVE) == 0;
        int64_t result = output_pop(tty, &byte) == 0
            ? (int64_t)NEVA_TTY_BYTE_ENCODE(byte)
            : tty->hung_up || slave_closed ? NEVA_STATUS_IO : NEVA_STATUS_WOULD_BLOCK;
        if (result > 0) state_changed();
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)result, 0);
    } else if (call->method == PTY_MASTER_RPC_SET_WINDOW) {
        uint32_t rows = (uint32_t)(call->arg0 >> 32);
        uint32_t columns = (uint32_t)call->arg0;
        NevaStatus status = rows == 0 || columns == 0
                || rows > UINT16_MAX || columns > UINT16_MAX
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK) {
            tty->rows = rows;
            tty->columns = columns;
            state_changed();
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_MASTER_RPC_HANGUP) {
        tty_hangup(tty);
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_MASTER_RPC_HEARTBEAT) {
        tty->last_heartbeat_ms = uptime_ms();
        (void)sys_service_reply(g_binding, call->invocation,
                                tty->hung_up ? NEVA_STATUS_PEER_CLOSED
                                             : NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_MASTER_RPC_DUP_STATE_EVENT) {
        reply_state_event(call);
    } else if (call->method == PTY_MASTER_RPC_QUERY_STATS) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            NEVA_TTY_STATS_PACK(tty->input_queue_rejects,
                                tty->output_queue_rejects), 0);
    } else {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
    }
}

static int foreground_contains(const TtyState* tty, uint32_t pid) {
    if (!tty->foreground_group || !tty->foreground_generation) return 0;
    return (NevaStatus)(int64_t)sys_rpc(
        tty->foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
        pid, tty->foreground_generation) == NEVA_STATUS_OK;
}

static NevaStatus background_access(const NevaServiceInvocation* call, int foreground, int sig) {
    if (foreground) return NEVA_STATUS_OK;
    if (!call->handle) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED, call->caller_pid, (uint64_t)sig);
    // Suppression must not stop peers or leave a pending signal in the caller.
    if (status == NEVA_STATUS_WOULD_BLOCK) {
        return sig == SIGTTIN ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_OK;
    }
    if (status == NEVA_STATUS_OK) {
        return sig == SIGTTIN ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_INTERRUPTED;
    }
    return status;
}

static int caller_outside_controlling_session(const TtyState* tty,
                                               const NevaServiceInvocation* call) {
    if (!call->handle || !tty->session_id) return 0;
    NevaProcessGroupInfoV1 group;
    return (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_QUERY,
               (uintptr_t)&group, sizeof(group)) == NEVA_STATUS_OK
        && (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
               call->caller_pid, group.generation) == NEVA_STATUS_OK
        && group.session_id != tty->session_id;
}

static void serve_slave(const NevaServiceInvocation* call) {
    TtyState* tty = tty_for_invocation(call, 0);
    if (!tty) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_STALE, 0);
        return;
    }
    // A retained terminal descriptor survives setsid, but is no longer this
    // caller's controlling terminal. Its ordinary I/O must not generate job
    // control signals for the old session. Membership comes from the kernel.
    int foreground = !tty->foreground_group
        || foreground_contains(tty, call->caller_pid)
        || caller_outside_controlling_session(tty, call);
    // A restarted UART has no owner until sessiond restores its retained
    // authority. Do not temporarily grant input/output to every session job.
    if (tty->uart && !tty->foreground_group
        && (call->method == PTY_SLAVE_RPC_READ || call->method == PTY_SLAVE_RPC_WRITE
            || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES
            || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2)) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
        return;
    }
    if (call->method == PTY_SLAVE_RPC_GET_METADATA) {
        reply_metadata(call, tty, 0);
    } else if (call->method == PTY_SLAVE_RPC_QUERY) {
        if (call->arg0 == NEVA_TTY_QUERY_READINESS) {
            uint64_t ready = 0;
            if (tty->input.count > 0 || tty->eof_pending) ready |= NEVA_TTY_READY_READABLE;
            if (!tty->hung_up && tty->output.count < NEVA_TTY_OUTPUT_CAPACITY) {
                ready |= NEVA_TTY_READY_WRITABLE;
            }
            if (tty->hung_up) ready |= NEVA_TTY_READY_HUNG_UP;
            (void)sys_service_reply(g_binding, call->invocation, ready, 0);
        } else {
            uint64_t packed = ((uint64_t)tty->flags << 32)
                | (tty->hung_up ? NEVA_TTY_STATE_HUNG_UP : 0)
                | (tty->uart ? NEVA_TTY_STATE_UART : 0)
                | (tty->foreground_group ? NEVA_TTY_STATE_FOREGROUND : 0);
            (void)sys_service_reply(g_binding, call->invocation, packed, 0);
        }
    } else if (call->method == PTY_SLAVE_RPC_READ) {
        // The service invocation supplies the kernel-authenticated caller PID,
        // but only the caller's transferred ProcessGroup capability authorizes
        // stopping the complete background job.
        NevaStatus background_signal = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_access(call, foreground, SIGTTIN);
        uint8_t byte;
        uint8_t kind = tty_owner(tty)->input_kind[tty->input.head];
        int64_t result = tty->hung_up && tty_owner(tty)->posix
            ? input_pop(tty, &byte) == 0 ? (int64_t)NEVA_TTY_BYTE_ENCODE(byte) : 0
            : tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : !foreground && background_signal != NEVA_STATUS_OK
            ? background_signal
            : !foreground ? NEVA_STATUS_ACCESS_DENIED
            : input_pop(tty, &byte) == 0 ? (int64_t)NEVA_TTY_BYTE_ENCODE(byte)
            : tty->eof_pending ? 0 : NEVA_STATUS_WOULD_BLOCK;
        if (result > 0) {
            if (kind == 2) result = 0;
            else if (kind == 1 && call->arg0 == 1) result |= NEVA_TTY_READ_RECORD_END;
        }
        if (result == 0 && tty->eof_pending) tty->eof_pending = 0;
        if (result >= 0) state_changed();
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)result, 0);
    } else if (call->method == PTY_SLAVE_RPC_WRITE) {
        int stopped_write = !foreground
            && (tty->flags & NEVA_TTY_FLAG_TOSTOP) != 0;
        NevaStatus background_signal = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_access(call, !stopped_write, SIGTTOU);
        NevaStatus status = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_signal != NEVA_STATUS_OK ? background_signal
            : call->payload_length == 0 ? NEVA_STATUS_INVALID_ARGUMENT
            : tty_write_output(
                  tty, (const uint8_t*)(uintptr_t)USER_IPCBUF_BASE,
                  call->payload_length);
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_DUP_STATE_EVENT) {
        reply_state_event(call);
    } else if (call->method == PTY_SLAVE_RPC_GET_ATTRIBUTES) {
        uint64_t controls = tty->attributes.erase
            | ((uint64_t)tty->attributes.kill << 8)
            | ((uint64_t)tty->attributes.eof << 16)
            | ((uint64_t)tty->attributes.intr << 24)
            | ((uint64_t)tty->attributes.susp << 32)
            | ((uint64_t)tty_owner(tty)->quit << 40);
        (void)sys_service_reply(g_binding, call->invocation,
            call->arg0 == 3 ? tty_owner(tty)->input_flags
                : call->arg0 == 2 ? tty_owner(tty)->minimum | ((uint64_t)tty_owner(tty)->timeout_deciseconds << 8)
                : call->arg0 == 1 ? controls : tty->flags, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_FOREGROUND) {
        NevaProcessGroupInfoV1 info;
        NevaStatus status = tty->foreground_group ? (NevaStatus)(int64_t)sys_rpc(
            tty->foreground_group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) : NEVA_STATUS_NOT_FOUND;
        (void)sys_service_reply(g_binding, call->invocation,
            status == NEVA_STATUS_OK ? info.leader_process_id : (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_FOREGROUND_INFO) {
        NevaStatus status = call->payload_length != sizeof(NevaProcessGroupInfoV1)
            || call->handle || call->second_handle ? NEVA_STATUS_INVALID_ARGUMENT
            : !tty->foreground_group ? NEVA_STATUS_NOT_FOUND
            : (NevaStatus)(int64_t)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_QUERY,
                  USER_IPCBUF_BASE, sizeof(NevaProcessGroupInfoV1));
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_DRAIN || call->method == PTY_SLAVE_RPC_FLUSH) {
        NevaStatus status = background_access(call, foreground, SIGTTOU);
        if (status == NEVA_STATUS_OK && call->method == PTY_SLAVE_RPC_DRAIN) {
            if (call->arg0 || call->arg1 || call->payload_length) status = NEVA_STATUS_INVALID_ARGUMENT;
            else if (tty->output.count) status = NEVA_STATUS_WOULD_BLOCK;
        } else if (status == NEVA_STATUS_OK) {
            if (call->arg0 < NEVA_TTY_FLUSH_INPUT || call->arg0 > NEVA_TTY_FLUSH_BOTH
                || call->arg1 || call->payload_length) status = NEVA_STATUS_INVALID_ARGUMENT;
            else {
                if (call->arg0 & NEVA_TTY_FLUSH_INPUT) {
                    tty->input.head = tty->input.count = tty->edit_length = tty->eof_pending = 0;
                }
                if (call->arg0 & NEVA_TTY_FLUSH_OUTPUT) tty->output.head = tty->output.count = 0;
                state_changed();
            }
        }
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES
               || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2) {
        int extended = call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2;
        NevaTtyAttributesV1* attributes =
            (NevaTtyAttributesV1*)(uintptr_t)USER_IPCBUF_BASE;
        uint32_t expected_size = extended ? sizeof(NevaTtyAttributesV2) : sizeof(*attributes);
        NevaStatus status = call->payload_length != expected_size
                || call->arg1 > 2
                || attributes->magic != NEVA_TTY_ATTRIBUTES_MAGIC
                || attributes->version != (extended ? 2U : NEVA_TTY_ABI_VERSION)
                || attributes->size != expected_size
                || (attributes->flags & ~NEVA_TTY_FLAGS_MASK) != 0
                || attributes->reserved0[0] || attributes->reserved0[1] || attributes->reserved0[2]
                || attributes->reserved[0] != 0
                || attributes->reserved[1] != 0
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK && extended) {
            const NevaTtyAttributesV2* v2 = (const NevaTtyAttributesV2*)attributes;
            if (v2->input_flags & ~NEVA_TTY_INPUT_FLAGS_MASK) status = NEVA_STATUS_INVALID_ARGUMENT;
            for (uint32_t i = 0; i < sizeof(v2->reserved); i++) {
                if (v2->reserved[i]) status = NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
        if (status == NEVA_STATUS_OK) {
            status = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
                : background_access(call, foreground, SIGTTOU);
        }
        if (status == NEVA_STATUS_OK && call->arg1 && tty->output.count) status = NEVA_STATUS_WOULD_BLOCK;
        if (status == NEVA_STATUS_OK) {
            if (call->arg1 == 2) tty->input.head = tty->input.count = tty->edit_length = tty->eof_pending = 0;
            tty_owner(tty)->extended = extended;
            if (extended) {
                NevaTtyAttributesV2* v2 = (NevaTtyAttributesV2*)attributes;
                tty_owner(tty)->minimum = v2->minimum;
                tty_owner(tty)->timeout_deciseconds = v2->timeout_deciseconds;
                tty_owner(tty)->quit = v2->quit;
                tty_owner(tty)->input_flags = v2->input_flags;
            }
            tty->attributes = *attributes;
            tty->flags = attributes->flags;
            state_changed();
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_WINDOW) {
        uint64_t packed = ((uint64_t)tty->rows << 32) | tty->columns;
        (void)sys_service_reply(g_binding, call->invocation, packed, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_FOREGROUND_CLIENT) {
        NevaProcessGroupInfoV1 own, target;
        const NevaTtyForegroundClientV1* request = (const void*)(uintptr_t)USER_IPCBUF_BASE;
        NevaStatus status = caller_group(call, &own);
        if (status == NEVA_STATUS_OK) status = call->second_handle && call->payload_length == sizeof(*request)
            && request->magic == NEVA_TTY_CONTROL_MAGIC && request->version == NEVA_TTY_ABI_VERSION
            && request->size == sizeof(*request) && !request->reserved && !call->arg1
            ? (NevaStatus)(int64_t)sys_rpc(call->second_handle, PROCESS_GROUP_RPC_QUERY,
                (uintptr_t)&target, sizeof(target)) : NEVA_STATUS_INVALID_ARGUMENT;
        if (status == NEVA_STATUS_OK && (tty->hung_up || !target.member_count
            || own.session_id != tty->session_id
            || own.job_control_id != tty_owner(tty)->job_control_id
            || target.session_id != own.session_id || target.job_control_id != own.job_control_id
            || target.generation != request->target_generation || target.session_id != request->session_id)) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        if (status == NEVA_STATUS_OK) status = background_access(call, foreground, SIGTTOU);
        uint32_t retained = status == NEVA_STATUS_OK ? sys_handle_dup(call->second_handle,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_SIGNAL) : 0;
        if (status == NEVA_STATUS_OK && !retained) status = NEVA_STATUS_NO_MEMORY;
        if (status == NEVA_STATUS_OK) {
            if (tty->foreground_group) (void)sys_handle_close(tty->foreground_group);
            tty->foreground_group = retained;
            tty->foreground_generation = target.generation;
            state_changed();
        }
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_FOREGROUND) {
        NevaTtyForegroundV1* foreground_request =
            (NevaTtyForegroundV1*)(uintptr_t)USER_IPCBUF_BASE;
        NevaStatus status = call->payload_length != sizeof(*foreground_request)
                || !call->handle
                || foreground_request->magic != NEVA_TTY_CONTROL_MAGIC
                || foreground_request->version != NEVA_TTY_ABI_VERSION
                || foreground_request->size != sizeof(*foreground_request)
                || foreground_request->process_group_handle == 0
                || foreground_request->expected_group_generation == 0
                || foreground_request->session_id == 0
                || foreground_request->reserved != 0
            ? NEVA_STATUS_INVALID_ARGUMENT
            : (NevaStatus)(int64_t)sys_rpc(
                  call->handle,
                  PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY,
                  foreground_request->expected_group_generation,
                  foreground_request->session_id);
        uint32_t durable_group = status == NEVA_STATUS_OK
            ? sys_handle_dup(call->handle,
                             HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK && !durable_group) {
            durable_group = sys_handle_dup(call->handle, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL);
        }
        if (status == NEVA_STATUS_OK && !durable_group) {
            status = NEVA_STATUS_NO_MEMORY;
        }
        uint32_t leader = 0;
        NevaProcessGroupInfoV1 target;
        if (status == NEVA_STATUS_OK) status = (NevaStatus)(int64_t)sys_rpc(call->handle,
            PROCESS_GROUP_RPC_QUERY, (uintptr_t)&target, sizeof(target));
        if (status == NEVA_STATUS_OK && !tty_owner(tty)->session_leader) {
            int64_t result = (int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_DUP_SESSION_LEADER, 0, 0);
            if (result > 0 && result <= UINT32_MAX) leader = (uint32_t)result;
            else status = (NevaStatus)result;
        }
        if (status == NEVA_STATUS_OK) {
            if (leader) tty_owner(tty)->session_leader = leader;
            tty_owner(tty)->job_control_id = target.job_control_id;
            if (tty->foreground_group) {
                (void)sys_handle_close(tty->foreground_group);
            }
            tty->foreground_group = durable_group;
            tty->foreground_generation =
                foreground_request->expected_group_generation;
            tty->session_id = foreground_request->session_id;
            state_changed();
        } else {
            if (durable_group) (void)sys_handle_close(durable_group);
            if (leader) (void)sys_handle_close(leader);
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
        return;
    } else if (call->method == PTY_SLAVE_RPC_HANGUP) {
        tty_hangup(tty);
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_SLAVE_RPC_QUERY_STATS) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            NEVA_TTY_STATS_PACK(tty->input_queue_rejects,
                                tty->output_queue_rejects), 0);
    } else {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
    }
}

static uint32_t bind_port(uint32_t receive_event) {
    NevaStartupHandleV1 domain_record;
    NevaServicePortInfoV1 info;
    if (neva_startup_find("domain", &domain_record) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               g_port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return 0;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain_record.handle,
        .receive_event_handle = receive_event,
    };
    int64_t result = (int64_t)sys_rpc(
        g_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    return sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0,
        NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK;
}

static void drain_uart(void) {
    for (;;) {
        uint8_t byte = (uint8_t)sys_rpc(g_console, CONSOLE_RPC_GETC, 0, 0);
        if (byte == 0) break;
        // Bytes received in the recovery gap have no authenticated owner.
        if (!g_uart.foreground_group) continue;
        (void)tty_input_byte(&g_uart, byte);
    }
}

static void expire_master_leases(void) {
    uint64_t now = uptime_ms();
    for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
        TtyState* tty = &g_pairs[i];
        if (!tty->active) continue;
        TtyOwnership* owner = &g_pair_owners[i];
        if (owner->posix) {
            int64_t masters = (int64_t)sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id - 1U, NEVA_OBJECT_TYPE_PTY_MASTER);
            int64_t slaves = (int64_t)sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id, NEVA_OBJECT_TYPE_PTY_SLAVE);
            if (masters == 0) tty_hangup(tty);
            if (masters == 0 && slaves == 0) {
                memset(tty, 0, sizeof(*tty)); memset(owner, 0, sizeof(*owner));
            }
        } else if (!tty->hung_up && now - tty->last_heartbeat_ms > NEVA_TTY_MASTER_LEASE_MS) {
            tty_hangup(tty);
        }
        if (owner->session_leader) {
            NevaProcessInfoV1 leader;
            if ((NevaStatus)(int64_t)sys_rpc(owner->session_leader, PROCESS_RPC_QUERY,
                    (uintptr_t)&leader, sizeof(leader)) != NEVA_STATUS_OK
                || leader.state == NEVA_PROCESS_EXITED) tty_detach_session(tty, 0);
        }
    }
}

void main(void) {
    g_port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    g_console = startup_handle("console", 0);
    g_system = startup_handle("system", 0);
    int64_t read_event = sys_event_create(0, UINT64_MAX);
    int64_t state_event = sys_event_create(0, UINT64_MAX);
    if (!g_port || !g_console || !g_system || read_event <= 0
        || read_event > UINT32_MAX || state_event <= 0
        || state_event > UINT32_MAX) {
        neva_println("C8_TTYD: FAIL bootstrap");
        sys_exit(1);
    }
    g_state_event = (uint32_t)state_event;
    const NevaStartupInfoV1* startup = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    g_next_terminal_id = ((uint64_t)startup->instance_generation << 32) | 3U;
    tty_init(&g_uart, TTY_UART_OBJECT_ID, 1);
    if ((int64_t)sys_rpc(
            g_console, CONSOLE_RPC_REGISTER_READ_EVENT,
            (uint32_t)read_event, 0) != 0) {
        neva_println("C8_TTYD: FAIL UART event");
        sys_exit(1);
    }
    g_binding = bind_port((uint32_t)read_event);
    if (!g_binding
        || (NevaStatus)(int64_t)sys_rpc(
               g_binding, SERVICE_BINDING_RPC_REGISTER_PEER_EVENT,
               g_state_event, 0) != NEVA_STATUS_OK
        || !notify_ready()) {
        neva_println("C8_TTYD: FAIL bind");
        sys_exit(1);
    }
    neva_println("C8_TTYD: EL0 line discipline ready");

    for (;;) {
        uint64_t deadline = (uptime_ms() + 100U) * 1000000ULL;
        NevaServiceInvocation call = sys_service_recv(g_binding, deadline);
        drain_uart();
        expire_master_leases();
        if (call.status != NEVA_STATUS_OK) continue;
        if (call.object_type == NEVA_OBJECT_TYPE_TTY_CONTROLLER
            && call.interface_id == NEVA_TTY_CONTROLLER_INTERFACE_ID
            && (call.object_id == TTY_UART_OBJECT_ID || call.object_id == TTY_CLIENT_CONTROLLER_ID)) {
            serve_controller(&call);
        } else if (call.object_type == NEVA_OBJECT_TYPE_PTY_MASTER
                   && call.interface_id == NEVA_PTY_MASTER_INTERFACE_ID) {
            serve_master(&call);
        } else if (call.object_type == NEVA_OBJECT_TYPE_PTY_SLAVE
                   && call.interface_id == NEVA_PTY_SLAVE_INTERFACE_ID) {
            serve_slave(&call);
        } else {
            (void)sys_service_reply(
                g_binding, call.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
        }
        // Admission transfers are transient for every method, including
        // rejected requests. Durable ownership always uses a separate handle.
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
    }
}
