#pragma once

#include <stdint.h>
#include "console.h"

// ============================================================================
// Kernel Debug & Logging Infrastructure
// ============================================================================

// Log levels — lower value = more severe
typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO  = 1,
    LOG_WARN  = 2,
    LOG_ERROR = 3,
} LogLevel;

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
// The kmsg_write function adds its own timestamp prefix, so we only pass
// the level tag + message.
static inline void _log_output(int level, const char* msg) {
    kmsg_write(level, msg);
}

// Internal helper: route log output with a uint64_t value.
// Formats into a stack buffer then sends to kmsg + console.
static inline void _log_output_u(int level, const char* prefix_tag,
                                  const char* msg, uint64_t val) {
    char buf[96];
    int pos = 0;

    // Copy prefix tag (e.g., "[INFO ] ")
    for (int i = 0; prefix_tag[i] && pos < 80; i++)
        buf[pos++] = prefix_tag[i];

    // Copy message
    for (int i = 0; msg[i] && pos < 85; i++)
        buf[pos++] = msg[i];

    // Append decimal value
    pos += fmt_uint_to_buf(&buf[pos], val);

    buf[pos++] = '\n';
    buf[pos] = '\0';

    _log_output(level, buf);
}

// Internal helper: route log output with a hex value.
static inline void _log_output_x(int level, const char* prefix_tag,
                                  const char* msg, uint64_t val) {
    char buf[96];
    int pos = 0;

    for (int i = 0; prefix_tag[i] && pos < 80; i++)
        buf[pos++] = prefix_tag[i];
    for (int i = 0; msg[i] && pos < 85; i++)
        buf[pos++] = msg[i];

    pos += fmt_hex_to_buf(&buf[pos], val);

    buf[pos++] = '\n';
    buf[pos] = '\0';

    _log_output(level, buf);
}

// Internal helper: route log output with a string value.
static inline void _log_output_s(int level, const char* prefix_tag,
                                  const char* msg, const char* val_str) {
    char buf[96];
    int pos = 0;

    for (int i = 0; prefix_tag[i] && pos < 80; i++)
        buf[pos++] = prefix_tag[i];
    for (int i = 0; msg[i] && pos < 85; i++)
        buf[pos++] = msg[i];
    for (int i = 0; val_str[i] && pos < 94; i++)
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
            if (g_console) {                                                \
                console_print(g_console,                                    \
                    "[Kernel] ASSERTION FAILED: " msg "\n");                \
                console_print(g_console, "  at ");                          \
                console_print(g_console, __FILE__);                         \
                console_print(g_console, ":");                              \
                char _la_buf[12];                                           \
                int _la_len = fmt_uint_to_buf(_la_buf,                      \
                    (uint64_t)__LINE__);                                    \
                _la_buf[_la_len] = '\0';                                    \
                console_print(g_console, _la_buf);                          \
                console_print(g_console,                                    \
                    "\n  Expression: " #expr "\n");                          \
            }                                                               \
            while (1) __asm__ volatile("wfe");                              \
        }                                                                   \
    } while (0)

// ============================================================================
// LOG macros — level-filtered, routed through kmsg + console
// ============================================================================

// Simple text-only log (no value)
#define _LOG(level, prefix, msg)                                            \
    do {                                                                    \
        if ((level) >= LOG_LEVEL) {                                         \
            _log_output(level, prefix msg);                                 \
        }                                                                   \
    } while (0)

// Convenience macros for each level
#define LOG_DEBUG0(msg) _LOG(LOG_DEBUG, "[ DBG ] ", msg)
#define LOG_INFO0(msg)  _LOG(LOG_INFO,  "[ INF ] ", msg)
#define LOG_WARN0(msg)  _LOG(LOG_WARN,  "[ WRN ] ", msg)
#define LOG_ERROR0(msg) _LOG(LOG_ERROR, "[ ERR ] ", msg)

// Extended logging with a string value
#define LOG_DEBUG_S(msg, val_str)                                           \
    do { if (LOG_DEBUG >= LOG_LEVEL) {                                      \
        _log_output_s(LOG_DEBUG, "[ DBG ] ", msg, val_str);                 \
    }} while (0)

#define LOG_INFO_S(msg, val_str)                                            \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_s(LOG_INFO, "[ INF ] ", msg, val_str);                  \
    }} while (0)

#define LOG_WARN_S(msg, val_str)                                            \
    do { if (LOG_WARN >= LOG_LEVEL) {                                       \
        _log_output_s(LOG_WARN, "[ WRN ] ", msg, val_str);                  \
    }} while (0)

#define LOG_ERROR_S(msg, val_str)                                           \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_s(LOG_ERROR, "[ ERR ] ", msg, val_str);                 \
    }} while (0)

// Extended logging with a uint64_t value
#define LOG_DEBUG_U(msg, val)                                               \
    do { if (LOG_DEBUG >= LOG_LEVEL) {                                      \
        _log_output_u(LOG_DEBUG, "[ DBG ] ", msg, (uint64_t)(val));         \
    }} while (0)

#define LOG_INFO_U(msg, val)                                                \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_u(LOG_INFO, "[ INF ] ", msg, (uint64_t)(val));          \
    }} while (0)

#define LOG_WARN_U(msg, val)                                                \
    do { if (LOG_WARN >= LOG_LEVEL) {                                       \
        _log_output_u(LOG_WARN, "[ WRN ] ", msg, (uint64_t)(val));          \
    }} while (0)

#define LOG_ERROR_U(msg, val)                                               \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_u(LOG_ERROR, "[ ERR ] ", msg, (uint64_t)(val));         \
    }} while (0)

// Extended logging with a hex value
#define LOG_ERROR_X(msg, val)                                               \
    do { if (LOG_ERROR >= LOG_LEVEL) {                                      \
        _log_output_x(LOG_ERROR, "[ ERR ] ", msg, (uint64_t)(val));         \
    }} while (0)

#define LOG_INFO_X(msg, val)                                                \
    do { if (LOG_INFO >= LOG_LEVEL) {                                       \
        _log_output_x(LOG_INFO, "[ INF ] ", msg, (uint64_t)(val));          \
    }} while (0)
