//
// terminal — compositor-backed PTY terminal
//

#include "libdeco.h"
#include "../adapters/font8x16.h"

#define TERM_WIDTH 640U
#define TERM_HEIGHT 480U
#define TERM_COLS 80U
#define TERM_ROWS 30U
#define FG_COLOR 0x00CCCCCCU
#define BG_COLOR 0x001E1E2EU

static char g_grid[TERM_ROWS][TERM_COLS];
static uint32_t g_row;
static uint32_t g_column;
static uint32_t* g_pixels;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    return neva_startup_find(name, &record) == NEVA_STATUS_OK
            && (type == 0 || record.object_type == type)
        ? record.handle : NEVA_INVALID_HANDLE;
}

static void direct_print(uint32_t console, const char* text) {
    (void)sys_rpc(console, CONSOLE_RPC_PRINT, (uint64_t)(uintptr_t)text, 0);
}

static uint32_t compositor_endpoint(uint32_t activation) {
    NevaServiceResult result = sys_service_call(
        activation, SERVICE_ACTIVATION_RPC_RESOLVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.handle : 0;
}

static void term_scroll(void) {
    for (uint32_t row = 1; row < TERM_ROWS; row++) {
        memcpy(g_grid[row - 1U], g_grid[row], TERM_COLS);
    }
    memset(g_grid[TERM_ROWS - 1U], ' ', TERM_COLS);
    if (g_row > 0) g_row--;
}

static void term_putc(uint8_t byte) {
    if (byte == '\r') {
        g_column = 0;
    } else if (byte == '\n') {
        g_column = 0;
        if (++g_row >= TERM_ROWS) term_scroll();
    } else if (byte == '\b') {
        if (g_column > 0) g_column--;
    } else if (byte >= 32 && byte < 127) {
        g_grid[g_row][g_column] = (char)byte;
        if (++g_column >= TERM_COLS) {
            g_column = 0;
            if (++g_row >= TERM_ROWS) term_scroll();
        }
    }
}

static void render(void) {
    for (uint32_t row = 0; row < TERM_ROWS; row++) {
        for (uint32_t column = 0; column < TERM_COLS; column++) {
            uint8_t character = (uint8_t)g_grid[row][column];
            if (character < 32 || character > 126) character = ' ';
            const uint8_t* glyph = font8x16[character - 32U];
            for (uint32_t y = 0; y < 16; y++) {
                for (uint32_t x = 0; x < 8; x++) {
                    uint32_t pixel = (row * 16U + y) * TERM_WIDTH
                        + column * 8U + x;
                    g_pixels[pixel] = (glyph[y] & (0x80U >> x)) != 0
                        ? FG_COLOR : BG_COLOR;
                }
            }
        }
    }
}

static char keycode_to_ascii(uint16_t code) {
    if (code >= 2 && code <= 11) return "1234567890"[code - 2U];
    if (code >= 16 && code <= 25) return "qwertyuiop"[code - 16U];
    if (code >= 30 && code <= 38) return "asdfghjkl"[code - 30U];
    if (code >= 44 && code <= 50) return "zxcvbnm"[code - 44U];
    if (code == 14) return '\b';
    if (code == 28) return '\n';
    if (code == 57) return ' ';
    return 0;
}

static NevaStatus write_payload(uint32_t remote, uint32_t method,
                                const uint8_t* bytes, uint32_t count) {
    uint8_t payload[NEVA_TTY_IO_MAX];
    if (!bytes || count == 0 || count > sizeof(payload)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memcpy(payload, bytes, count);
    return sys_service_call(
        remote, method, (uint64_t)(uintptr_t)payload,
        0, 0, count, NEVA_DEADLINE_INFINITE).status;
}

static int drain_master(uint32_t master) {
    int changed = 0;
    for (;;) {
        NevaServiceResult result = sys_service_call(
            master, PTY_MASTER_RPC_READ_OUTPUT,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (result.status <= 0) break;
        term_putc(NEVA_TTY_BYTE_DECODE((uint32_t)result.status));
        changed = 1;
    }
    return changed;
}

static int expect_byte(uint32_t slave, int expected) {
    NevaServiceResult result = sys_service_call(
        slave, PTY_SLAVE_RPC_READ, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return expected < 0 ? result.status == expected
        : result.status == (NevaStatus)NEVA_TTY_BYTE_ENCODE(expected);
}

static int expect_output(uint32_t master, const uint8_t* expected,
                         uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        NevaServiceResult result = sys_service_call(
            master, PTY_MASTER_RPC_READ_OUTPUT,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (result.status
            != (NevaStatus)NEVA_TTY_BYTE_ENCODE(expected[i])) return 0;
    }
    return sys_service_call(
        master, PTY_MASTER_RPC_READ_OUTPUT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status
        == NEVA_STATUS_WOULD_BLOCK;
}

static int tty_contract_test(uint32_t controller) {
    NevaServiceResult master_result = sys_service_call(
        controller, TTY_CONTROLLER_RPC_CREATE_PTY,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult slave_result = master_result.handle ? sys_service_call(
        master_result.handle, PTY_MASTER_RPC_OPEN_SLAVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (master_result.status != NEVA_STATUS_OK
        || slave_result.status != NEVA_STATUS_OK) return -1;
    uint32_t master = master_result.handle;
    uint32_t slave = slave_result.handle;
    uint8_t canonical[] = { 'a', 'b', NEVA_TTY_DEFAULT_ERASE, 'c', '\n' };
    static const uint8_t canonical_echo[] = {
        'a', 'b', '\b', ' ', '\b', 'c', '\n',
    };
    int valid = write_payload(
            master, PTY_MASTER_RPC_WRITE_INPUT,
            canonical, sizeof(canonical)) == NEVA_STATUS_OK
        && expect_byte(slave, 'a') && expect_byte(slave, 'c')
        && expect_byte(slave, '\n')
        && expect_output(master, canonical_echo, sizeof(canonical_echo));
    uint8_t killed[] = { 'x', 'y', NEVA_TTY_DEFAULT_KILL, 'z', '\n' };
    static const uint8_t kill_echo[] = {
        'x', 'y', '\b', ' ', '\b', '\b', ' ', '\b', 'z', '\n',
    };
    valid = valid && write_payload(
            master, PTY_MASTER_RPC_WRITE_INPUT,
            killed, sizeof(killed)) == NEVA_STATUS_OK
        && expect_byte(slave, 'z') && expect_byte(slave, '\n')
        && expect_output(master, kill_echo, sizeof(kill_echo));
    uint8_t eof = NEVA_TTY_DEFAULT_EOF;
    valid = valid && write_payload(
        master, PTY_MASTER_RPC_WRITE_INPUT, &eof, 1) == NEVA_STATUS_OK;
    NevaServiceResult eof_result = sys_service_call(
        slave, PTY_SLAVE_RPC_READ, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaTtyAttributesV1 attributes = {
        .magic = NEVA_TTY_ATTRIBUTES_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(attributes),
        .flags = 0,
        .erase = NEVA_TTY_DEFAULT_ERASE,
        .kill = NEVA_TTY_DEFAULT_KILL,
        .eof = NEVA_TTY_DEFAULT_EOF,
        .intr = NEVA_TTY_DEFAULT_INTR,
        .susp = NEVA_TTY_DEFAULT_SUSP,
    };
    NevaServiceResult raw = sys_service_call(
        slave, PTY_SLAVE_RPC_SET_ATTRIBUTES,
        (uint64_t)(uintptr_t)&attributes, 0, 0, sizeof(attributes),
        NEVA_DEADLINE_INFINITE);
    uint8_t raw_byte = 0x01U;
    valid = valid && eof_result.status == 0
        && raw.status == NEVA_STATUS_OK
        && write_payload(master, PTY_MASTER_RPC_WRITE_INPUT,
                         &raw_byte, 1) == NEVA_STATUS_OK
        && expect_byte(slave, raw_byte);
    NevaServiceResult window = sys_service_call(
        master, PTY_MASTER_RPC_SET_WINDOW,
        ((uint64_t)42U << 32) | 100U,
        0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult read_window = sys_service_call(
        slave, PTY_SLAVE_RPC_GET_WINDOW,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaTtyForegroundV1 wrong_type = {
        .magic = NEVA_TTY_CONTROL_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(wrong_type),
        .process_group_handle = controller,
        .expected_group_generation = 1,
        .session_id = 1,
    };
    uint32_t controller_transfer = sys_handle_dup(
        controller, HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    wrong_type.process_group_handle = controller_transfer;
    NevaServiceResult rejected = controller_transfer ? sys_service_call(
        slave, PTY_SLAVE_RPC_SET_FOREGROUND,
        (uint64_t)(uintptr_t)&wrong_type, 0, controller_transfer,
        sizeof(wrong_type), NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (controller_transfer) (void)sys_handle_close(controller_transfer);
    uint8_t output[NEVA_TTY_OUTPUT_CAPACITY];
    memset(output, 'x', sizeof(output));
    valid = valid && window.status == NEVA_STATUS_OK
        && read_window.status == (NevaStatus)(((uint64_t)42U << 32) | 100U)
        && rejected.status != NEVA_STATUS_OK
        && write_payload(slave, PTY_SLAVE_RPC_WRITE,
                         output, sizeof(output)) == NEVA_STATUS_OK
        && write_payload(slave, PTY_SLAVE_RPC_WRITE,
                         output, 1) == NEVA_STATUS_WOULD_BLOCK;
    NevaServiceResult drained = sys_service_call(
        master, PTY_MASTER_RPC_READ_OUTPUT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    valid = valid && drained.status == (NevaStatus)NEVA_TTY_BYTE_ENCODE('x')
        && write_payload(slave, PTY_SLAVE_RPC_WRITE,
                         output, 1) == NEVA_STATUS_OK
        && sys_service_call(
               master, PTY_MASTER_RPC_HANGUP,
               0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && expect_byte(slave, NEVA_STATUS_PEER_CLOSED);
    (void)sys_handle_close(slave);
    (void)sys_handle_close(master);
    NevaServiceResult lease_master = sys_service_call(
        controller, TTY_CONTROLLER_RPC_CREATE_PTY,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult lease_slave = lease_master.handle ? sys_service_call(
        lease_master.handle, PTY_MASTER_RPC_OPEN_SLAVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    sys_sleep(NEVA_TTY_MASTER_LEASE_MS + 200U);
    valid = valid && lease_master.status == NEVA_STATUS_OK
        && lease_slave.status == NEVA_STATUS_OK
        && expect_byte(lease_slave.handle, NEVA_STATUS_PEER_CLOSED);
    if (lease_slave.handle) (void)sys_handle_close(lease_slave.handle);
    if (lease_master.handle) (void)sys_handle_close(lease_master.handle);
    return valid ? 0 : -1;
}

void main(void) {
    uint32_t console = startup_handle("console", 0);
    uint32_t controller = startup_handle(
        "tty.control", NEVA_OBJECT_TYPE_TTY_CONTROLLER);
    uint32_t activation = startup_handle(
        "compositor", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!controller || tty_contract_test(controller) < 0) {
        direct_print(console, "C8_TTY_CONTRACT: FAIL\n");
        sys_exit(1);
    }
    direct_print(console,
                 "C8_TTY_CONTRACT: canonical/raw/EOF/window/backpressure/lease/hangup PASS\n");
    NevaServiceResult master_result = controller ? sys_service_call(
        controller, TTY_CONTROLLER_RPC_CREATE_PTY,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    NevaServiceResult slave_result = master_result.handle ? sys_service_call(
        master_result.handle, PTY_MASTER_RPC_OPEN_SLAVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    uint32_t compositor = activation ? compositor_endpoint(activation) : 0;
    if (!console || master_result.status != NEVA_STATUS_OK
        || slave_result.status != NEVA_STATUS_OK || !slave_result.handle) {
        direct_print(console, "C8_GUI_TERMINAL: FAIL PTY bootstrap\n");
        sys_exit(1);
    }
    uint32_t master = master_result.handle;
    uint32_t slave = slave_result.handle;
    (void)sys_service_call(
        master, PTY_MASTER_RPC_SET_WINDOW,
        ((uint64_t)TERM_ROWS << 32) | TERM_COLS,
        0, 0, 0, NEVA_DEADLINE_INFINITE);
    static const uint8_t banner[] = "Neva PTY terminal\n";
    if (write_payload(slave, PTY_SLAVE_RPC_WRITE,
                      banner, sizeof(banner) - 1U) != NEVA_STATUS_OK
        || !drain_master(master)) {
        direct_print(console, "C8_GUI_TERMINAL: FAIL PTY data path\n");
        sys_exit(1);
    }
    memset(g_grid, ' ', sizeof(g_grid));
    if (write_payload(slave, PTY_SLAVE_RPC_WRITE,
                      banner, sizeof(banner) - 1U) != NEVA_STATUS_OK) {
        sys_exit(1);
    }
    (void)drain_master(master);
    uint32_t surface = compositor
        ? deco_create_surface(
              compositor, TERM_WIDTH, TERM_HEIGHT, &g_pixels) : 0;
    if (!surface || !g_pixels) {
        (void)sys_service_call(
            master, PTY_MASTER_RPC_HANGUP,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        direct_print(console, "C8_GUI_TERMINAL: headless PTY PASS\n");
        sys_exit(0);
    }
    render();
    if (deco_commit(compositor, 0, 0, TERM_WIDTH, TERM_HEIGHT) < 0) {
        direct_print(console, "C8_GUI_TERMINAL: FAIL commit\n");
        sys_exit(1);
    }
    direct_print(console, "C8_GUI_TERMINAL: rendered PTY PASS\n");
    for (;;) {
        uint64_t key = deco_get_keyboard(compositor);
        if ((uint16_t)(key >> 48) == 1U && (uint32_t)key == 1U) {
            char byte = keycode_to_ascii((uint16_t)(key >> 32));
            if (byte) {
                (void)write_payload(
                    master, PTY_MASTER_RPC_WRITE_INPUT,
                    (const uint8_t*)&byte, 1);
            }
        }
        if (drain_master(master)) {
            render();
            (void)deco_commit(compositor, 0, 0, TERM_WIDTH, TERM_HEIGHT);
        }
        (void)sys_service_call(
            master, PTY_MASTER_RPC_HEARTBEAT,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        sys_sleep(16);
    }
}
