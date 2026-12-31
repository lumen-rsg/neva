//
// apps/libc/string.c — String, memory, and tokenization helpers
//

#include "libneva.h"

typedef uint64_t __attribute__((__may_alias__)) U64Alias;
typedef uint32_t __attribute__((__may_alias__)) U32Alias;

#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
#define SWAR_WORD_BYTES 4U
typedef U32Alias SwarWord;
#define SWAR_ONES  0x01010101U
#define SWAR_HIGHS 0x80808080U
#else
#define SWAR_WORD_BYTES 8U
typedef U64Alias SwarWord;
#define SWAR_ONES  0x0101010101010101ULL
#define SWAR_HIGHS 0x8080808080808080ULL
#endif

static inline int swar_has_zero(SwarWord word) {
    return ((word - SWAR_ONES) & ~word & SWAR_HIGHS) != 0;
}

size_t strlen(const char* s) {
    const char* p = s;
    while (((uintptr_t)p & (SWAR_WORD_BYTES - 1U)) != 0U) {
        if (*p == '\0') return (size_t)(p - s);
        p++;
    }
    const SwarWord* w = (const SwarWord*)(uintptr_t)p;
    while (!swar_has_zero(*w)) {
        w++;
    }
    p = (const char*)w;
    while (*p != '\0') p++;
    return (size_t)(p - s);
}

int strcmp(const char* s1, const char* s2) {
    if ((((uintptr_t)s1 ^ (uintptr_t)s2) & (SWAR_WORD_BYTES - 1U)) == 0U) {
        while (((uintptr_t)s1 & (SWAR_WORD_BYTES - 1U)) != 0U) {
            unsigned char c1 = (unsigned char)*s1;
            unsigned char c2 = (unsigned char)*s2;
            if (c1 != c2 || c1 == 0U) return (int)c1 - (int)c2;
            s1++;
            s2++;
        }
        const SwarWord* w1 = (const SwarWord*)(uintptr_t)s1;
        const SwarWord* w2 = (const SwarWord*)(uintptr_t)s2;
        for (;;) {
            SwarWord v1 = *w1;
            SwarWord v2 = *w2;
            if (v1 != v2 || swar_has_zero(v1)) break;
            w1++;
            w2++;
        }
        s1 = (const char*)w1;
        s2 = (const char*)w2;
    }
    while (*s1 && *s1 == *s2) {
        s1++;
        s2++;
    }
    return (unsigned char)*s1 - (unsigned char)*s2;
}

int strncmp(const char* s1, const char* s2, size_t n) {
    if (n == 0U) return 0;
    if (n >= SWAR_WORD_BYTES
        && ((((uintptr_t)s1 ^ (uintptr_t)s2) & (SWAR_WORD_BYTES - 1U)) == 0U)) {
        while (n > 0U && (((uintptr_t)s1 & (SWAR_WORD_BYTES - 1U)) != 0U)) {
            unsigned char c1 = (unsigned char)*s1;
            unsigned char c2 = (unsigned char)*s2;
            if (c1 != c2) return (int)c1 - (int)c2;
            if (c1 == 0U) return 0;
            s1++;
            s2++;
            n--;
        }
        const SwarWord* w1 = (const SwarWord*)(uintptr_t)s1;
        const SwarWord* w2 = (const SwarWord*)(uintptr_t)s2;
        while (n >= SWAR_WORD_BYTES) {
            SwarWord v1 = *w1;
            SwarWord v2 = *w2;
            if (v1 != v2 || swar_has_zero(v1)) break;
            w1++;
            w2++;
            n -= SWAR_WORD_BYTES;
        }
        s1 = (const char*)w1;
        s2 = (const char*)w2;
    }
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i]) return (unsigned char)s1[i] - (unsigned char)s2[i];
        if (s1[i] == '\0') return 0;
    }
    return 0;
}

void* memcpy(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    if (n >= 16U) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            n--;
        }
        U64Alias* dw = (U64Alias*)(uintptr_t)d;
        unsigned misalignment = (unsigned)((uintptr_t)s & 7U);
        if (misalignment == 0U) {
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
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        else if (n >= 8U) {
            // Aligned shift-and-merge word copy: safe on strict-alignment
            // targets and never reads past the aligned word of the last byte.
            unsigned shift = misalignment * 8U;
            unsigned rshift = 64U - shift;
            const U64Alias* sw = (const U64Alias*)((uintptr_t)s & ~(uintptr_t)7U);
            uint64_t prev = *sw++;
            while (n >= 32U) {
                uint64_t w0 = sw[0];
                uint64_t w1 = sw[1];
                uint64_t w2 = sw[2];
                uint64_t w3 = sw[3];
                dw[0] = (prev >> shift) | (w0 << rshift);
                dw[1] = (w0 >> shift) | (w1 << rshift);
                dw[2] = (w1 >> shift) | (w2 << rshift);
                dw[3] = (w2 >> shift) | (w3 << rshift);
                prev = w3;
                dw += 4;
                sw += 4;
                n -= 32U;
            }
            while (n >= 8U) {
                uint64_t cur = *sw++;
                *dw++ = (prev >> shift) | (cur << rshift);
                prev = cur;
                n -= 8U;
            }
            d = (unsigned char*)dw;
            s = (const unsigned char*)sw - (8U - misalignment);
        }
#endif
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
        while (n >= 64U) {
            w[0] = word;
            w[1] = word;
            w[2] = word;
            w[3] = word;
            w[4] = word;
            w[5] = word;
            w[6] = word;
            w[7] = word;
            w += 8;
            n -= 64U;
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
        while (n >= 32U) {
            if (w1[0] != w2[0] || w1[1] != w2[1]
                || w1[2] != w2[2] || w1[3] != w2[3]) {
                break;
            }
            w1 += 4;
            w2 += 4;
            n -= 32U;
        }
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
            while (n >= 32U) {
                dw -= 4;
                sw -= 4;
                dw[3] = sw[3];
                dw[2] = sw[2];
                dw[1] = sw[1];
                dw[0] = sw[0];
                n -= 32U;
            }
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
