#include <stdint.h>

uint64_t __udivmoddi4(uint64_t num, uint64_t den, uint64_t* rem) {
    if (den == 0ULL) {
        if (rem) *rem = 0ULL;
        return 0ULL;
    }
    if (num < den) {
        if (rem) *rem = num;
        return 0ULL;
    }
    if (den == 1ULL) {
        if (rem) *rem = 0ULL;
        return num;
    }
    // Fast-path 32-bit operands via native hardware divu (~10 insns vs 2,112).
    if ((num | den) <= 0xFFFFFFFFULL) {
        uint32_t n32 = (uint32_t)num;
        uint32_t d32 = (uint32_t)den;
        uint32_t q32 = n32 / d32;
        if (rem) *rem = (uint64_t)(n32 - q32 * d32);
        return (uint64_t)q32;
    }
    // Skip leading zero quotient bits using hardware clz.
    int shift = __builtin_clzll(den) - __builtin_clzll(num);
    uint64_t shifted_den = den << shift;
    uint64_t quot = 0ULL;
    uint64_t r = num;
    for (int i = shift; i >= 0; i--) {
        if (r >= shifted_den) {
            r -= shifted_den;
            quot |= (1ULL << i);
        }
        shifted_den >>= 1;
    }
    if (rem) *rem = r;
    return quot;
}

uint64_t __udivdi3(uint64_t num, uint64_t den) {
    return __udivmoddi4(num, den, (uint64_t*)0);
}

uint64_t __umoddi3(uint64_t num, uint64_t den) {
    uint64_t rem = 0ULL;
    (void)__udivmoddi4(num, den, &rem);
    return rem;
}

int64_t __divdi3(int64_t num, int64_t den) {
    int neg = 0;
    uint64_t unum = (uint64_t)num;
    uint64_t uden = (uint64_t)den;
    if (num < 0) {
        unum = (uint64_t)(-(num + 1)) + 1ULL;
        neg ^= 1;
    }
    if (den < 0) {
        uden = (uint64_t)(-(den + 1)) + 1ULL;
        neg ^= 1;
    }
    uint64_t q = __udivdi3(unum, uden);
    return neg ? -(int64_t)q : (int64_t)q;
}

int64_t __moddi3(int64_t num, int64_t den) {
    int neg = (num < 0);
    uint64_t unum = (num < 0) ? ((uint64_t)(-(num + 1)) + 1ULL) : (uint64_t)num;
    uint64_t uden = (den < 0) ? ((uint64_t)(-(den + 1)) + 1ULL) : (uint64_t)den;
    uint64_t r = __umoddi3(unum, uden);
    return neg ? -(int64_t)r : (int64_t)r;
}

uint64_t __ashldi3(uint64_t a, int b) {
    if (b == 0) return a;
    uint32_t shift = (uint32_t)b & 63U;
    if (shift >= 32U) {
        return ((uint64_t)((uint32_t)a << (shift - 32U))) << 32;
    }
    uint32_t lo = (uint32_t)a;
    uint32_t hi = (uint32_t)(a >> 32);
    hi = (hi << shift) | (lo >> (32U - shift));
    lo <<= shift;
    return ((uint64_t)hi << 32) | lo;
}

uint64_t __lshrdi3(uint64_t a, int b) {
    if (b == 0) return a;
    uint32_t shift = (uint32_t)b & 63U;
    if (shift >= 32U) {
        return (uint64_t)((uint32_t)(a >> 32) >> (shift - 32U));
    }
    uint32_t lo = (uint32_t)a;
    uint32_t hi = (uint32_t)(a >> 32);
    lo = (lo >> shift) | (hi << (32U - shift));
    hi >>= shift;
    return ((uint64_t)hi << 32) | lo;
}

int64_t __ashrdi3(int64_t a, int b) {
    if (b == 0) return a;
    uint32_t shift = (uint32_t)b & 63U;
    uint32_t lo = (uint32_t)(uint64_t)a;
    int32_t hi = (int32_t)((uint64_t)a >> 32);
    if (shift >= 32U) {
        int32_t r_hi = (hi < 0) ? -1 : 0;
        uint32_t r_lo = (uint32_t)(hi >> (shift - 32U));
        return (int64_t)(((uint64_t)(uint32_t)r_hi << 32) | r_lo);
    }
    lo = (lo >> shift) | ((uint32_t)hi << (32U - shift));
    hi >>= shift;
    return (int64_t)(((uint64_t)(uint32_t)hi << 32) | lo);
}
