//
// apps/libc/string.c — String, memory, and tokenization helpers
//

#include "libneva.h"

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

typedef uint64_t __attribute__((__may_alias__)) U64Alias;

void* memcpy(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    if (n >= 16U && ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U)) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            n--;
        }
        U64Alias* dw = (U64Alias*)(uintptr_t)d;
        const U64Alias* sw = (const U64Alias*)(uintptr_t)s;
        while (n >= 64U) {
            dw[0] = sw[0];
            dw[1] = sw[1];
            dw[2] = sw[2];
            dw[3] = sw[3];
            dw[4] = sw[4];
            dw[5] = sw[5];
            dw[6] = sw[6];
            dw[7] = sw[7];
            dw += 8;
            sw += 8;
            n -= 64U;
        }
        while (n >= 8U) {
            *dw++ = *sw++;
            n -= 8U;
        }
        d = (unsigned char*)dw;
        s = (const unsigned char*)sw;
    }
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dest;
}

void* memset(void* s, int c, size_t n) {
    unsigned char* p = (unsigned char*)s;
    unsigned char byte = (unsigned char)c;
    if (n >= 16U) {
        while (((uintptr_t)p & 7U) != 0U) {
            *p++ = byte;
            n--;
        }
        uint64_t word = (uint64_t)byte * 0x0101010101010101ULL;
        U64Alias* w = (U64Alias*)(uintptr_t)p;
        while (n >= 32U) {
            w[0] = word;
            w[1] = word;
            w[2] = word;
            w[3] = word;
            w += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *w++ = word;
            n -= 8U;
        }
        p = (unsigned char*)w;
    }
    for (size_t i = 0; i < n; i++) p[i] = byte;
    return s;
}

int memcmp(const void* s1, const void* s2, size_t n) {
    const unsigned char* a = (const unsigned char*)s1;
    const unsigned char* b = (const unsigned char*)s2;
    if (n >= 8U && ((((uintptr_t)a ^ (uintptr_t)b) & 7U) == 0U)) {
        while (((uintptr_t)a & 7U) != 0U) {
            if (*a != *b) return (int)*a - (int)*b;
            a++;
            b++;
            n--;
        }
        const U64Alias* w1 = (const U64Alias*)(uintptr_t)a;
        const U64Alias* w2 = (const U64Alias*)(uintptr_t)b;
        while (n >= 8U) {
            if (*w1 != *w2) break;
            w1++;
            w2++;
            n -= 8U;
        }
        a = (const unsigned char*)w1;
        b = (const unsigned char*)w2;
    }
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    }
    return 0;
}

void* memmove(void* dest, const void* src, size_t n) {
    uintptr_t du = (uintptr_t)dest;
    uintptr_t su = (uintptr_t)src;
    if (du == su || n == 0U) return dest;
    if (du < su) {
        if (su - du >= 8U) return memcpy(dest, src, n);
        unsigned char* d = (unsigned char*)dest;
        const unsigned char* s = (const unsigned char*)src;
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else {
        unsigned char* d = (unsigned char*)dest + n;
        const unsigned char* s = (const unsigned char*)src + n;
        if (du - su >= 8U && n >= 16U
            && ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U)) {
            while (((uintptr_t)d & 7U) != 0U) {
                *--d = *--s;
                n--;
            }
            U64Alias* dw = (U64Alias*)(uintptr_t)d;
            const U64Alias* sw = (const U64Alias*)(uintptr_t)s;
            while (n >= 8U) {
                *--dw = *--sw;
                n -= 8U;
            }
            d = (unsigned char*)dw;
            s = (const unsigned char*)sw;
        }
        while (n > 0U) {
            *--d = *--s;
            n--;
        }
    }
    return dest;
}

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
