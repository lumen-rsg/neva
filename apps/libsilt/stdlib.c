//
// libsilt — stdlib functions
//

#include "libsilt.h"
#include "../libneva.h"

void exit(int code) {
    sys_exit(code);
}

void abort(void) {
    sys_exit(134);  // SIGABRT convention
}

int atoi(const char* s) {
    return (int)strtol(s, NULL, 10);
}

long strtol(const char* s, char** endptr, int base) {
    const char* p = s;
    long result = 0;
    int negative = 0;

    // Skip whitespace
    while (*p == ' ' || *p == '\t' || *p == '\n' ||
           *p == '\r' || *p == '\f' || *p == '\v')
        p++;

    // Optional sign
    if (*p == '-') { negative = 1; p++; }
    else if (*p == '+') { p++; }

    // Determine base from prefix if base == 0
    if (base == 0) {
        if (*p == '0') {
            if (p[1] == 'x' || p[1] == 'X') {
                base = 16;
                p += 2;
            } else {
                base = 8;
                p++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && *p == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }

    if (base < 2 || base > 36) {
        if (endptr) *endptr = (char*)s;
        return 0;
    }

    while (*p) {
        int digit;
        if (*p >= '0' && *p <= '9') digit = *p - '0';
        else if (*p >= 'a' && *p <= 'z') digit = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') digit = *p - 'A' + 10;
        else break;

        if (digit >= base) break;
        result = result * base + digit;
        p++;
    }

    if (negative) result = -result;
    if (endptr) *endptr = (char*)p;
    return result;
}

unsigned long strtoul(const char* s, char** endptr, int base) {
    const char* p = s;
    unsigned long result = 0;
    int negative = 0;

    // Skip whitespace
    while (*p == ' ' || *p == '\t' || *p == '\n' ||
           *p == '\r' || *p == '\f' || *p == '\v')
        p++;

    // Optional sign
    if (*p == '-') { negative = 1; p++; }
    else if (*p == '+') { p++; }

    // Determine base from prefix if base == 0
    if (base == 0) {
        if (*p == '0') {
            if (p[1] == 'x' || p[1] == 'X') {
                base = 16;
                p += 2;
            } else {
                base = 8;
                p++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && *p == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }

    if (base < 2 || base > 36) {
        if (endptr) *endptr = (char*)s;
        return 0;
    }

    while (*p) {
        int digit;
        if (*p >= '0' && *p <= '9') digit = *p - '0';
        else if (*p >= 'a' && *p <= 'z') digit = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') digit = *p - 'A' + 10;
        else break;

        if (digit >= base) break;
        result = result * (unsigned long)base + (unsigned long)digit;
        p++;
    }

    if (negative) result = (unsigned long)(-(long)result);
    if (endptr) *endptr = (char*)p;
    return result;
}
