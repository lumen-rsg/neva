//
// libsilt — Extended string functions
//

#include "libsilt.h"
#include "../libneva.h"

char* strchr(const char* s, int c) {
    unsigned char ch = (unsigned char)c;
    while (*s) {
        if ((unsigned char)*s == ch) return (char*)s;
        s++;
    }
    return ch == 0 ? (char*)s : NULL;
}

char* strrchr(const char* s, int c) {
    unsigned char ch = (unsigned char)c;
    const char* last = NULL;
    while (*s) {
        if ((unsigned char)*s == ch) last = s;
        s++;
    }
    return ch == 0 ? (char*)s : (char*)last;
}

char* strcpy(char* dest, const char* src) {
    char* d = dest;
    while ((*d++ = *src++))
        ;
    return dest;
}

char* strncpy(char* dest, const char* src, size_t n) {
    char* d = dest;
    while (n > 0 && *src) {
        *d++ = *src++;
        n--;
    }
    while (n > 0) {
        *d++ = '\0';
        n--;
    }
    return dest;
}

char* strcat(char* dest, const char* src) {
    char* d = dest;
    while (*d) d++;
    while ((*d++ = *src++))
        ;
    return dest;
}

char* strncat(char* dest, const char* src, size_t n) {
    char* d = dest;
    while (*d) d++;
    while (n > 0 && *src) {
        *d++ = *src++;
        n--;
    }
    *d = '\0';
    return dest;
}

char* strdup(const char* s) {
    size_t len = strlen(s) + 1;
    char* dup = (char*)malloc(len);
    if (dup) memcpy(dup, s, len);
    return dup;
}

char* strndup(const char* s, size_t n) {
    const char* end = s;
    size_t len = 0;
    while (len < n && *end) { end++; len++; }
    char* dup = (char*)malloc(len + 1);
    if (dup) {
        memcpy(dup, s, len);
        dup[len] = '\0';
    }
    return dup;
}

size_t strspn(const char* s, const char* accept) {
    const char* p = s;
    while (*p) {
        const char* a = accept;
        while (*a && *a != *p) a++;
        if (!*a) break;
        p++;
    }
    return (size_t)(p - s);
}

size_t strcspn(const char* s, const char* reject) {
    const char* p = s;
    while (*p) {
        const char* r = reject;
        while (*r && *r != *p) r++;
        if (*r) break;
        p++;
    }
    return (size_t)(p - s);
}
