//
// libneva — User-space C library for Neva OS
//
// Provides string functions, I/O convenience wrappers, and number formatting.
// Compiled into libneva.o and linked alongside crt0.o into every user app.
// Syscall wrappers remain header-only in libneva.h for inlining.
//

#include "libneva.h"

// ============================================================================
// String Functions
// ============================================================================

size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char* s1, const char* s2) {
    while (*s1 && *s1 == *s2) {
        s1++;
        s2++;
    }
    return (unsigned char)*s1 - (unsigned char)*s2;
}

int strncmp(const char* s1, const char* s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i]) return (unsigned char)s1[i] - (unsigned char)s2[i];
        if (s1[i] == '\0') return 0;
    }
    return 0;
}

void* memcpy(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dest;
}

void* memset(void* s, int c, size_t n) {
    unsigned char* p = (unsigned char*)s;
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)c;
    return s;
}

int memcmp(const void* s1, const void* s2, size_t n) {
    const unsigned char* a = (const unsigned char*)s1;
    const unsigned char* b = (const unsigned char*)s2;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    }
    return 0;
}

void* memmove(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dest;
}

// ============================================================================
// I/O Convenience Wrappers
// ============================================================================

static uint32_t neva_console_handle(void) {
    static uint32_t handle;
    if (!handle) {
        NevaStartupHandleV1 record;
        handle = neva_startup_find("console", &record) == NEVA_STATUS_OK
            ? record.handle : 1U;
    }
    return handle;
}

uint32_t neva_tty_handle(void) {
    static uint32_t handle;
    static int resolved;
    if (!resolved) {
        NevaStartupHandleV1 record;
        handle = neva_startup_find("tty", &record) == NEVA_STATUS_OK
                && record.object_type == NEVA_OBJECT_TYPE_PTY_SLAVE
            ? record.handle : NEVA_INVALID_HANDLE;
        resolved = 1;
    }
    return handle;
}

static uint32_t g_neva_tty_event;
static uint32_t g_neva_tty_group;

static uint32_t neva_tty_group(void) {
    if (!g_neva_tty_group) {
        NevaStartupHandleV1 catalog;
        if (neva_startup_find("catalog", &catalog) == NEVA_STATUS_OK) {
            NevaServiceResult result = sys_service_call(
                catalog.handle, SESSION_CONTROL_RPC_DUP_OWN_GROUP,
                0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            if (result.status == NEVA_STATUS_OK) {
                g_neva_tty_group = result.handle;
            }
        }
    }
    return g_neva_tty_group;
}

static uint32_t neva_tty_group_transfer(void) {
    uint32_t group = neva_tty_group();
    return group ? sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER)
        : NEVA_INVALID_HANDLE;
}

static uint32_t neva_tty_event(uint32_t tty) {
    if (!g_neva_tty_event && tty) {
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        if (result.status == NEVA_STATUS_OK) {
            g_neva_tty_event = result.handle;
        }
    }
    return g_neva_tty_event;
}

static NevaStatus neva_tty_wait(uint32_t tty) {
    uint32_t event = neva_tty_event(tty);
    if (!event) return NEVA_STATUS_PEER_CLOSED;
    NevaStatus status = sys_event_wait(event, NEVA_DEADLINE_INFINITE, 0);
    if (status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_CANCELLED) {
        (void)sys_handle_close(event);
        g_neva_tty_event = NEVA_INVALID_HANDLE;
        // The Remote is restart-stable.  Let the caller retry the operation;
        // a subsequent wait duplicates the replacement binding's Event.
        return NEVA_STATUS_OK;
    }
    return status;
}

static int neva_tty_read_byte(uint32_t tty) {
    for (;;) {
        uint32_t group = neva_tty_group_transfer();
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_READ, 0, 0, group, 0,
            NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (result.status > 0) {
            return NEVA_TTY_BYTE_DECODE((uint32_t)result.status);
        }
        if (result.status == 0) return -1;
        if (result.status != NEVA_STATUS_WOULD_BLOCK
            || neva_tty_wait(tty) != NEVA_STATUS_OK) {
            return -2;
        }
    }
}

static NevaStatus neva_tty_write_bytes(uint32_t tty, const char* bytes,
                                       size_t length) {
    uint8_t payload[NEVA_TTY_IO_MAX];
    while (length > 0) {
        uint32_t count = length > NEVA_TTY_IO_MAX
            ? NEVA_TTY_IO_MAX : (uint32_t)length;
        memcpy(payload, bytes, count);
        uint32_t group = neva_tty_group_transfer();
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_WRITE, (uint64_t)(uintptr_t)payload,
            0, group, count, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            NevaStatus waited = neva_tty_wait(tty);
            if (waited != NEVA_STATUS_OK) return waited;
            continue;
        }
        if (result.status != NEVA_STATUS_OK) return result.status;
        bytes += count;
        length -= count;
    }
    return NEVA_STATUS_OK;
}

void neva_print(const char* s) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        NevaStatus status = neva_tty_write_bytes(tty, s, strlen(s));
        if (status == NEVA_STATUS_OK) return;
    }
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PRINT, (uint64_t)s, 0);
}

void neva_println(const char* s) {
    neva_print(s);
    neva_putc('\n');
}

void neva_putc(char c) {
    uint32_t tty = neva_tty_handle();
    if (tty && neva_tty_write_bytes(tty, &c, 1) == NEVA_STATUS_OK) return;
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PUTC, (uint64_t)c, 0);
}

char neva_getc(void) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        int result = neva_tty_read_byte(tty);
        return result >= 0 ? (char)result : 0;
    }
    return (char)sys_rpc(neva_console_handle(), CONSOLE_RPC_GETC, 0, 0);
}

NevaStatus neva_tty_set_foreground(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info;
    if (!tty || !group
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t transfer = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER);
    if (!transfer) return NEVA_STATUS_ACCESS_DENIED;
    NevaTtyForegroundV1 request = {
        .magic = NEVA_TTY_CONTROL_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(request),
        .process_group_handle = transfer,
        .expected_group_generation = info.generation,
        .session_id = info.session_id,
    };
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_SET_FOREGROUND,
        (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(transfer);
    return result.status;
}

// ============================================================================
// Extended Console Operations
// ============================================================================

void neva_set_cursor(uint32_t row, uint32_t col) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_SET_CURSOR,
            (uint64_t)row, (uint64_t)col);
}

uint64_t neva_get_screen_size(void) {
    return sys_rpc(neva_console_handle(), CONSOLE_RPC_GET_SIZE, 0, 0);
}

void neva_clear_screen(void) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_CLEAR, 0, 0);
}

void neva_clear_line(int mode) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_CLEAR_LINE, (uint64_t)mode, 0);
}

void neva_put_at(char c, uint32_t row, uint32_t col) {
    uint64_t packed = ((uint64_t)row << 16) | (uint64_t)col;
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PUT_AT,
            (uint64_t)(unsigned char)c, packed);
}

void neva_show_cursor(int visible) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_SHOW_CURSOR,
            (uint64_t)visible, 0);
}

// Read a line with echo and backspace support. Returns length (0 = empty).
int neva_readline(char* buf, int max) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        int pos = 0;
        while (pos < max - 1) {
            int byte = neva_tty_read_byte(tty);
            if (byte == -2) return -1;
            if (byte < 0 || byte == '\n') break;
            buf[pos++] = (char)byte;
        }
        buf[pos] = '\0';
        return pos;
    }
    int pos = 0;
    while (pos < max - 1) {
        char c = neva_getc();
        if (c == 0) {
            sys_sleep(8);
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[pos] = '\0';
            neva_putc('\n');
            return pos;
        }
        if ((c == '\b' || c == 127) && pos > 0) {
            pos--;
            neva_print("\b \b");
        } else if (c >= 32 && c < 127) {
            buf[pos++] = c;
            neva_putc(c);
        }
    }
    buf[pos] = '\0';
    return pos;
}

// ============================================================================
// String Tokenization
// ============================================================================

// Split input on spaces. Null-terminates each token in-place.
// Returns the number of tokens found (0 if input is empty/whitespace).
int str_split(char* input, char* tokens[], int max_tokens) {
    int count = 0;
    while (*input && count < max_tokens) {
        // Skip leading spaces
        while (*input == ' ') input++;
        if (*input == '\0') break;

        tokens[count++] = input;
        // Find end of token
        while (*input && *input != ' ') input++;
        if (*input) *input++ = '\0';
    }
    return count;
}

// ============================================================================
// Number Formatting
// ============================================================================

// Convert uint64_t to decimal string. Writes into caller-provided buffer.
void int_to_str_buf(uint64_t val, char* buf, int bufsize) {
    if (bufsize < 2) return;
    if (val == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return;
    }
    char tmp[20];
    int pos = 0;
    while (val > 0 && pos < 20) {
        tmp[pos++] = '0' + (val % 10);
        val /= 10;
    }
    int len = (pos < bufsize - 1) ? pos : bufsize - 1;
    for (int i = 0; i < len; i++) {
        buf[i] = tmp[len - 1 - i];
    }
    buf[len] = '\0';
}

void neva_print_int(uint64_t val) {
    char buf[21];
    int_to_str_buf(val, buf, sizeof(buf));
    neva_print(buf);
}

// ============================================================================
// Stack Canary Support (required by -fstack-protector-strong)
// ============================================================================

const uintptr_t __stack_chk_guard = 0xDEADBEEFCAFEBABEULL;

[[noreturn]] void __stack_chk_fail(void) {
    neva_print("STACK SMASHING DETECTED!\n");
    sys_exit(1);
}

// ============================================================================
// Read line with masked echo (for password input)
// ============================================================================

int neva_readline_mask(char* buf, int max, char mask) {
    int pos = 0;
    while (pos < max - 1) {
        char c = neva_getc();
        if (c == 0) {
            sys_sleep(8);
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[pos] = '\0';
            neva_putc('\n');
            return pos;
        }
        if ((c == '\b' || c == 127) && pos > 0) {
            pos--;
            neva_print("\b \b");
        } else if (c >= 32 && c < 127) {
            buf[pos++] = c;
            if (mask) neva_putc(mask);
        }
    }
    buf[pos] = '\0';
    return pos;
}

// ============================================================================
// Hex Encoding / Decoding
// ============================================================================

static const char hex_chars[] = "0123456789abcdef";

void bytes_to_hex(const uint8_t* data, size_t len, char* out) {
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = hex_chars[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex_chars[data[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

int hex_to_bytes(const char* hex, uint8_t* out, size_t out_max) {
    size_t hlen = strlen(hex);
    if (hlen % 2 != 0) return -1;
    size_t blen = hlen / 2;
    if (blen > out_max) return -1;
    for (size_t i = 0; i < blen; i++) {
        uint8_t hi = 0, lo = 0;
        char ch = hex[i * 2];
        if (ch >= '0' && ch <= '9') hi = ch - '0';
        else if (ch >= 'a' && ch <= 'f') hi = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') hi = ch - 'A' + 10;
        else return -1;
        ch = hex[i * 2 + 1];
        if (ch >= '0' && ch <= '9') lo = ch - '0';
        else if (ch >= 'a' && ch <= 'f') lo = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') lo = ch - 'A' + 10;
        else return -1;
        out[i] = (hi << 4) | lo;
    }
    return (int)blen;
}

// ============================================================================
// SHA-256 Implementation
// ============================================================================

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define SHA256_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define SHA256_CH(x, y, z)  (((x) & (y)) ^ (~(x) & (z)))
#define SHA256_MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define SHA256_SIGMA0(x) (SHA256_ROTR(x, 2) ^ SHA256_ROTR(x, 13) ^ SHA256_ROTR(x, 22))
#define SHA256_SIGMA1(x) (SHA256_ROTR(x, 6) ^ SHA256_ROTR(x, 11) ^ SHA256_ROTR(x, 25))
#define SHA256_sigma0(x) (SHA256_ROTR(x, 7) ^ SHA256_ROTR(x, 18) ^ ((x) >> 3))
#define SHA256_sigma1(x) (SHA256_ROTR(x, 17) ^ SHA256_ROTR(x, 19) ^ ((x) >> 10))

static void sha256_transform(Sha256Ctx* ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24)
             | ((uint32_t)block[i * 4 + 1] << 16)
             | ((uint32_t)block[i * 4 + 2] << 8)
             | (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        w[i] = SHA256_sigma1(w[i - 2]) + w[i - 7] + SHA256_sigma0(w[i - 15]) + w[i - 16];
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + SHA256_SIGMA1(e) + SHA256_CH(e, f, g) + sha256_k[i] + w[i];
        uint32_t t2 = SHA256_SIGMA0(a) + SHA256_MAJ(a, b, c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

void sha256_init(Sha256Ctx* ctx) {
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
    ctx->count = 0;
}

void sha256_update(Sha256Ctx* ctx, const uint8_t* data, size_t len) {
    size_t idx = (size_t)(ctx->count % 64);
    ctx->count += len;

    for (size_t i = 0; i < len; i++) {
        ctx->buffer[idx++] = data[i];
        if (idx == 64) {
            sha256_transform(ctx, ctx->buffer);
            idx = 0;
        }
    }
}

void sha256_final(Sha256Ctx* ctx, uint8_t hash[32]) {
    uint64_t bits = ctx->count * 8;
    size_t idx = (size_t)(ctx->count % 64);

    ctx->buffer[idx++] = 0x80;
    if (idx > 56) {
        while (idx < 64) ctx->buffer[idx++] = 0;
        sha256_transform(ctx, ctx->buffer);
        idx = 0;
    }
    while (idx < 56) ctx->buffer[idx++] = 0;

    // Append length in big-endian
    for (int i = 7; i >= 0; i--) {
        ctx->buffer[56 + (7 - i)] = (uint8_t)(bits >> (i * 8));
    }
    sha256_transform(ctx, ctx->buffer);

    for (int i = 0; i < 8; i++) {
        hash[i * 4]     = (uint8_t)(ctx->state[i] >> 24);
        hash[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        hash[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        hash[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

void sha256(const uint8_t* data, size_t len, uint8_t hash[32]) {
    Sha256Ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, hash);
}

void neva_secure_clear(void* data, size_t size) {
    volatile uint8_t* bytes = (volatile uint8_t*)data;
    while (size-- > 0) *bytes++ = 0;
}

int neva_constant_time_equal(const uint8_t* lhs, const uint8_t* rhs,
                             size_t size) {
    if (!lhs || !rhs) return 0;
    uint8_t difference = 0;
    for (size_t i = 0; i < size; i++) difference |= lhs[i] ^ rhs[i];
    return difference == 0;
}

static void hmac_sha256(const uint8_t* key, size_t key_len,
                        const uint8_t* data, size_t data_len,
                        uint8_t output[32]) {
    uint8_t key_block[64] = { 0 };
    if (key_len > sizeof(key_block)) {
        sha256(key, key_len, key_block);
    } else {
        for (size_t i = 0; i < key_len; i++) key_block[i] = key[i];
    }

    uint8_t inner_pad[64];
    uint8_t outer_pad[64];
    for (size_t i = 0; i < sizeof(key_block); i++) {
        inner_pad[i] = key_block[i] ^ 0x36U;
        outer_pad[i] = key_block[i] ^ 0x5CU;
    }

    uint8_t inner_hash[32];
    Sha256Ctx context;
    sha256_init(&context);
    sha256_update(&context, inner_pad, sizeof(inner_pad));
    sha256_update(&context, data, data_len);
    sha256_final(&context, inner_hash);

    sha256_init(&context);
    sha256_update(&context, outer_pad, sizeof(outer_pad));
    sha256_update(&context, inner_hash, sizeof(inner_hash));
    sha256_final(&context, output);

    neva_secure_clear(&context, sizeof(context));
    neva_secure_clear(key_block, sizeof(key_block));
    neva_secure_clear(inner_pad, sizeof(inner_pad));
    neva_secure_clear(outer_pad, sizeof(outer_pad));
    neva_secure_clear(inner_hash, sizeof(inner_hash));
}

int neva_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                       const uint8_t* salt, size_t salt_len,
                       uint32_t iterations, uint8_t output[32]) {
    if (!password || !salt || !output || salt_len > 32 || iterations == 0) {
        return -1;
    }

    uint8_t block[36];
    for (size_t i = 0; i < salt_len; i++) block[i] = salt[i];
    block[salt_len] = 0;
    block[salt_len + 1] = 0;
    block[salt_len + 2] = 0;
    block[salt_len + 3] = 1;

    uint8_t accumulator[32];
    uint8_t round[32];
    hmac_sha256(password, password_len, block, salt_len + 4, round);
    for (size_t i = 0; i < sizeof(accumulator); i++) {
        accumulator[i] = round[i];
    }
    for (uint32_t iteration = 1; iteration < iterations; iteration++) {
        hmac_sha256(password, password_len, round, sizeof(round), round);
        for (size_t i = 0; i < sizeof(accumulator); i++) {
            accumulator[i] ^= round[i];
        }
    }
    for (size_t i = 0; i < sizeof(accumulator); i++) output[i] = accumulator[i];

    neva_secure_clear(block, sizeof(block));
    neva_secure_clear(accumulator, sizeof(accumulator));
    neva_secure_clear(round, sizeof(round));
    return 0;
}
