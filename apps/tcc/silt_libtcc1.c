// libtcc1 — minimal TCC runtime support library for Silt OS (AArch64)
// Provides compiler helper functions that TCC-generated code may call

// 64-bit division/modulo for 32-bit platforms (not needed on AArch64,
// but TCC references these when the source uses them in certain contexts)

typedef unsigned long uint64_t;
typedef long int64_t;
typedef unsigned int uint32_t;

// __aeabi wrappers — TCC may generate calls to these
// On AArch64 with hardware divide, these just use the instructions

long __divdi3(long a, long b) {
    return a / b;
}

unsigned long __udivdi3(unsigned long a, unsigned long b) {
    return a / b;
}

long __moddi3(long a, long b) {
    return a % b;
}

unsigned long __umoddi3(unsigned long a, unsigned long b) {
    return a % b;
}
