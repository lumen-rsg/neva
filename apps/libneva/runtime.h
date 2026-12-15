#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// ============================================================================
// String Functions (implemented in apps/libc/)
// ============================================================================

size_t strlen(const char* s);
int strcmp(const char* s1, const char* s2);
int strncmp(const char* s1, const char* s2, size_t n);
void* memcpy(void* dest, const void* src, size_t n);
void* memset(void* s, int c, size_t n);
int memcmp(const void* s1, const void* s2, size_t n);
void* memmove(void* dest, const void* src, size_t n);

// ============================================================================
// I/O Wrappers (implemented in apps/libc/)
// ============================================================================

void neva_print(const char* s);
void neva_println(const char* s);
void neva_putc(char c);

#define NEVA_LOG_OK   0
#define NEVA_LOG_WARN 1
#define NEVA_LOG_ERR  2
#define NEVA_LOG_INFO 3

void neva_log_emit(int level, const char* msg);
void neva_log_kv(int level, const char* key, const char* val);
void neva_log_u64(int level, const char* prefix, uint64_t val);
void neva_log_ok(const char* msg);
void neva_log_warn(const char* msg);
void neva_log_err(const char* msg);
void neva_log_info(const char* msg);
char neva_getc(void);
int neva_readline(char* buf, int max);
uint32_t neva_tty_handle(void);
NevaStatus neva_tty_set_foreground(uint32_t tty, uint32_t group);

// Extended console operations
void neva_set_cursor(uint32_t row, uint32_t col);
uint64_t neva_get_screen_size(void);
void neva_clear_screen(void);
void neva_clear_line(int mode);
void neva_put_at(char c, uint32_t row, uint32_t col);
void neva_show_cursor(int visible);

// Read line with masked echo (for password input). mask=0 for no echo.
int neva_readline_mask(char* buf, int max, char mask);

// ============================================================================
// String Tokenization (implemented in apps/libc/)
// ============================================================================

int str_split(char* input, char* tokens[], int max_tokens);

// ============================================================================
// Number Formatting (implemented in apps/libc/)
// ============================================================================

void int_to_str_buf(uint64_t val, char* buf, int bufsize);
void neva_print_int(uint64_t val);

// ============================================================================
// SHA-256 and Hex Helpers (implemented in apps/libc/)
// ============================================================================

typedef struct {
    uint32_t state[8];
    uint64_t count;
    uint8_t buffer[64];
} Sha256Ctx;

void sha256_init(Sha256Ctx* ctx);
void sha256_update(Sha256Ctx* ctx, const uint8_t* data, size_t len);
void sha256_final(Sha256Ctx* ctx, uint8_t hash[32]);
void sha256(const uint8_t* data, size_t len, uint8_t hash[32]);

int neva_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                       const uint8_t* salt, size_t salt_len,
                       uint32_t iterations, uint8_t output[32]);
int neva_constant_time_equal(const uint8_t* lhs, const uint8_t* rhs,
                             size_t size);
void neva_secure_clear(void* data, size_t size);

void bytes_to_hex(const uint8_t* data, size_t len, char* out);
int hex_to_bytes(const char* hex, uint8_t* out, size_t out_max);
