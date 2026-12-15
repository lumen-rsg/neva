#pragma once

#include <stdint.h>
#include "console.h"
#include "panic.h"

// ============================================================================
// Kernel Debug & Logging Infrastructure
// ============================================================================

// Log levels — lower value = more severe. KMSG_LEVEL_INFO_TAG selects the
// cyan informational banner tag while passing standard runtime filtering.
typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO  = 1,
    LOG_WARN  = 2,
    LOG_ERROR = 3,
} LogLevel;

#define KMSG_LEVEL_INFO_TAG 0x11

#define LOG_TAG_OK   "[\033[1;32m  OK  \033[0m]  ::  "
#define LOG_TAG_WARN "[\033[1;33m WARN \033[0m]  ::  "
#define LOG_TAG_ERR  "[\033[1;31m ERR! \033[0m]  ::  "
#define LOG_TAG_INFO "[\033[1;36m INFO \033[0m]  ::  "

static inline const char* kmsg_level_tag(int level) {
    if (level == KMSG_LEVEL_INFO_TAG) return LOG_TAG_INFO;
    if (level >= LOG_ERROR) return LOG_TAG_ERR;
    if (level == LOG_WARN) return LOG_TAG_WARN;
    if (level == LOG_DEBUG) return LOG_TAG_INFO;
    return LOG_TAG_OK;
}

// Compile-time log filter. Only messages at or above this level are included.
// Override with -DLOG_LEVEL=N in CFLAGS if desired.
#ifndef LOG_LEVEL
#define LOG_LEVEL LOG_INFO
#endif

// Global kernel console (defined in kmain.c)
extern IConsole* g_console;

// kmsg ring buffer (defined in core/kmsg.c)
// Declared here so LOG macros can call it before kmsg is initialized.
// kmsg_write safely no-ops if kmsg_init hasn't been called yet.
extern void kmsg_write(int level, const char* msg);

// Internal helper: prints a uint64_t as decimal to a buffer.
// Returns number of characters written (no null terminator).
static inline int fmt_uint_to_buf(char* buf, uint64_t val) {
    if (val == 0) {
        buf[0] = '0';
        return 1;
    }
    char tmp[20];
    int tpos = 0;
    while (val > 0) {
        tmp[tpos++] = '0' + (val % 10);
        val /= 10;
    }
    for (int i = tpos - 1; i >= 0; i--) {
        buf[tpos - 1 - i] = tmp[i];
    }
    return tpos;
}

// Internal helper: prints a uint64_t as hex to a buffer.
// Returns number of characters written (no null terminator).
static inline int fmt_hex_to_buf(char* buf, uint64_t val) {
    const char nibbles[] = "0123456789ABCDEF";
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buf[17 - i] = nibbles[val & 0xF];
        val >>= 4;
    }
    return 18;
}

// Internal helper: route log output to both kmsg ring buffer and console.
// The kmsg_write implementation adds the severity tag and timestamp prefix.
static inline void _log_output(int level, const char* msg) {
    kmsg_write(level, msg);
}

// Internal helper: route log output with a decimal uint64_t value.
// Formats into a stack buffer then sends to kmsg + console.
static inline void _log_output_u(int level, const char* msg, uint64_t val) {
    char buf[128];
    int pos = 0;

    for (int i = 0; msg[i] && pos < 105; i++)
        buf[pos++] = msg[i];

    pos += fmt_uint_to_buf(&buf[pos], val);

    buf[pos++] = '\n';
    buf[pos] = '\0';

    _log_output(level, buf);
}

// Internal helper: route log output with a hex value.
static inline void _log_output_x(int level, const char* msg, uint64_t val) {
    char buf[128];
    int pos = 0;

    for (int i = 0; msg[i] && pos < 105; i++)
        buf[pos++] = msg[i];

    pos += fmt_hex_to_buf(&buf[pos], val);

    buf[pos++] = '\n';
    buf[pos] = '\0';

    _log_output(level, buf);
}

// Internal helper: route log output with a string value.
static inline void _log_output_s(int level, const char* msg, const char* val_str) {
    char buf[128];
    int pos = 0;

    for (int i = 0; msg[i] && pos < 105; i++)
        buf[pos++] = msg[i];
    for (int i = 0; val_str[i] && pos < 126; i++)
        buf[pos++] = val_str[i];

    buf[pos++] = '\n';
    buf[pos] = '\0';

    _log_output(level, buf);
}

// ============================================================================
// KASSERT — kernel assertion with diagnostic output + hang
// ============================================================================
#define KASSERT(expr, msg)                                                  \
    do {                                                                    \
        if (!(expr)) {                                                      \
            panic_assert(#expr, __FILE__, (uint32_t)__LINE__, msg);         \
        }                                                                   \
    } while (0)

// ============================================================================
// LOG macros — level-filtered, routed through kmsg + console
// ============================================================================

// Simple text-only log (no value)
#define _LOG(level, msg)                                                    \
    do {                                                                    \
        if ((level) >= LOG_LEVEL) {                                         \
            _log_output(level, msg);                                        \
        }                                                                   \
    } while (0)

// Convenience macros for each level
#define LOG_DEBUG0(msg)  _LOG(LOG_DEBUG, msg)
#define LOG_INFO0(msg)   _LOG(LOG_INFO,  msg)
#define LOG_WARN0(msg)   _LOG(LOG_WARN,  msg)
#define LOG_ERROR0(msg)  _LOG(LOG_ERROR, msg)
#define LOG_NOTICE0(msg) _LOG(KMSG_LEVEL_INFO_TAG, msg)

// Extended logging with a string value
#define LOG_DEBUG_S(msg, val_str)                                           \
    do { if (LOG_DEBUG >= LOG_LEVEL) {                                      \
        _log_output_s(LOG_DEBUG, msg, val_str);                             \
    }} while (0)

#define LOG_INFO_S(msg, val_str)                                            \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_s(LOG_INFO, msg, val_str);                              \
    }} while (0)

#define LOG_WARN_S(msg, val_str)                                            \
    do { if (LOG_WARN >= LOG_LEVEL) {                                       \
        _log_output_s(LOG_WARN, msg, val_str);                              \
    }} while (0)

#define LOG_ERROR_S(msg, val_str)                                           \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_s(LOG_ERROR, msg, val_str);                             \
    }} while (0)

#define LOG_NOTICE_S(msg, val_str)                                          \
    do { if (KMSG_LEVEL_INFO_TAG >= LOG_LEVEL) {                            \
        _log_output_s(KMSG_LEVEL_INFO_TAG, msg, val_str);                   \
    }} while (0)

// Extended logging with a uint64_t value
#define LOG_DEBUG_U(msg, val)                                               \
    do { if (LOG_DEBUG >= LOG_LEVEL) {                                      \
        _log_output_u(LOG_DEBUG, msg, (uint64_t)(val));                     \
    }} while (0)

#define LOG_INFO_U(msg, val)                                                \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_u(LOG_INFO, msg, (uint64_t)(val));                      \
    }} while (0)

#define LOG_WARN_U(msg, val)                                                \
    do { if (LOG_WARN >= LOG_LEVEL) {                                       \
        _log_output_u(LOG_WARN, msg, (uint64_t)(val));                      \
    }} while (0)

#define LOG_ERROR_U(msg, val)                                               \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_u(LOG_ERROR, msg, (uint64_t)(val));                     \
    }} while (0)

#define LOG_NOTICE_U(msg, val)                                              \
    do { if (KMSG_LEVEL_INFO_TAG >= LOG_LEVEL) {                            \
        _log_output_u(KMSG_LEVEL_INFO_TAG, msg, (uint64_t)(val));           \
    }} while (0)

// Extended logging with a hex value
#define LOG_ERROR_X(msg, val)                                               \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_x(LOG_ERROR, msg, (uint64_t)(val));                     \
    }} while (0)

#define LOG_INFO_X(msg, val)                                                \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_x(LOG_INFO, msg, (uint64_t)(val));                      \
    }} while (0)

#define LOG_NOTICE_X(msg, val)                                              \
    do { if (KMSG_LEVEL_INFO_TAG >= LOG_LEVEL) {                            \
        _log_output_x(KMSG_LEVEL_INFO_TAG, msg, (uint64_t)(val));           \
    }} while (0)
