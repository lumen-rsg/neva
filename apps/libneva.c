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

void neva_print(const char* s) {
    sys_rpc(1, 2, (uint64_t)s, 0);
}

void neva_println(const char* s) {
    neva_print(s);
    neva_putc('\n');
}

void neva_putc(char c) {
    sys_rpc(1, 1, (uint64_t)c, 0);
}

char neva_getc(void) {
    return (char)sys_rpc(1, 3, 0, 0);
}

// Read a line with echo and backspace support. Returns length (0 = empty).
int neva_readline(char* buf, int max) {
    int pos = 0;
    while (pos < max - 1) {
        char c = neva_getc();
        if (c == 0) {
            sys_yield();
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
    sys_exit();
}
