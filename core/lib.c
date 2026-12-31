//
// Created by cv2 on 27.03.2026.
//

#include <stddef.h>
#include <stdint.h>

typedef uint64_t __attribute__((__may_alias__)) U64Alias;

// The compiler implicitly calls this for array initializations like {0}
__attribute__((used)) void* memset(void* s, int c, size_t n) {
    uint8_t* p = (uint8_t*)s;
    uint8_t byte = (uint8_t)c;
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
        p = (uint8_t*)w;
    }
    while (n--) {
        *p++ = byte;
    }
    return s;
}

// The compiler often calls this for struct assignments
__attribute__((used)) void* memcpy(void* dest, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dest;
    const uint8_t* s = (const uint8_t*)src;
    if (n >= 16U && ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U)) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            n--;
        }
        U64Alias* dw = (U64Alias*)(uintptr_t)d;
        const U64Alias* sw = (const U64Alias*)(uintptr_t)s;
        while (n >= 32U) {
            dw[0] = sw[0];
            dw[1] = sw[1];
            dw[2] = sw[2];
            dw[3] = sw[3];
            dw += 4;
            sw += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *dw++ = *sw++;
            n -= 8U;
        }
        d = (uint8_t*)dw;
        s = (const uint8_t*)sw;
    }
    while (n--) {
        *d++ = *s++;
    }
    return dest;
}

// Useful for our upcoming shell and string parsing
__attribute__((used)) int memcmp(const void* s1, const void* s2, size_t n) {
    const uint8_t* p1 = (const uint8_t*)s1;
    const uint8_t* p2 = (const uint8_t*)s2;
    if (n >= 8U && ((((uintptr_t)p1 ^ (uintptr_t)p2) & 7U) == 0U)) {
        while (((uintptr_t)p1 & 7U) != 0U) {
            if (*p1 != *p2) return *p1 - *p2;
            p1++;
            p2++;
            n--;
        }
        const U64Alias* w1 = (const U64Alias*)(uintptr_t)p1;
        const U64Alias* w2 = (const U64Alias*)(uintptr_t)p2;
        while (n >= 8U) {
            if (*w1 != *w2) break;
            w1++;
            w2++;
            n -= 8U;
        }
        p1 = (const uint8_t*)w1;
        p2 = (const uint8_t*)w2;
    }
    while (n--) {
        if (*p1 != *p2) return *p1 - *p2;
        p1++;
        p2++;
    }
    return 0;
}

size_t strlen(const char* s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

int strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(unsigned char*)s1 - *(unsigned char*)s2;
}

int strncmp(const char* s1, const char* s2, size_t n) {
    while (n && *s1 && (*s1 == *s2)) {
        s1++;
        s2++;
        n--;
    }
    if (n == 0) return 0;
    return *(unsigned char*)s1 - *(unsigned char*)s2;
}

// Simple toupper for case-insensitive comparisons
int toupper(int c) {
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 'A';
    }
    return c;
}
