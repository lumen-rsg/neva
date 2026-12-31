#include "arch_sha256.h"

#include <stddef.h>
#include <stdint.h>

#ifndef NEVA_ARM64_SHA2_CE
#define NEVA_ARM64_SHA2_CE 1
#endif

#if !NEVA_ARM64_SHA2_CE

size_t arch_sha256_transform_blocks(uint32_t state[8],
                                    const uint8_t* blocks,
                                    size_t block_count) {
    (void)state;
    (void)blocks;
    (void)block_count;
    return 0U;
}

#else

extern void arm64_sha256_ce_blocks(uint32_t state[8],
                                   const uint8_t* blocks,
                                   size_t block_count,
                                   const uint32_t k[64],
                                   uint64_t preserve_fp);

// Bound IRQ-off critical sections if ever invoked after interrupts are enabled
// (256 blocks = 16 KiB per chunk). Pre-scheduler callers already run with IRQs
// masked and process all blocks in a single save/restore pass.
#define ARM64_SHA256_IRQ_CHUNK_BLOCKS 256U

static const _Alignas(16) uint32_t g_arm64_sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static inline uint64_t read_id_aa64isar0_el1(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(val));
    return val;
}

static inline int arm64_has_sha256_ce(void) {
    // ID_AA64ISAR0_EL1.SHA2 [15:12]: >= 1 indicates FEAT_SHA256.
    return ((read_id_aa64isar0_el1() >> 12U) & 0xFULL) >= 1ULL;
}

static inline uint64_t read_cpacr_el1(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(val));
    return val;
}

static inline void write_cpacr_el1(uint64_t val) {
    __asm__ volatile("msr cpacr_el1, %0\nisb" :: "r"(val) : "memory");
}

static inline uint64_t irq_mask_save(void) {
    uint64_t daif;
    __asm__ volatile(
        "mrs %0, daif\n"
        "tbnz %0, #7, 1f\n"
        "msr daifset, #2\n"
        "1:\n"
        : "=&r"(daif)
        :
        : "memory");
    return daif;
}

static inline void irq_mask_restore(uint64_t daif) {
    if ((daif & (1ULL << 7U)) == 0ULL) {
        __asm__ volatile("msr daifclr, #2" ::: "memory");
    }
}

size_t arch_sha256_transform_blocks(uint32_t state[8],
                                    const uint8_t* blocks,
                                    size_t block_count) {
    if (!state || !blocks || block_count == 0U) return 0U;
    if (!arm64_has_sha256_ce()) return 0U;

    size_t processed = 0U;
    while (processed < block_count) {
        uint64_t daif = irq_mask_save();
        // Re-check after masking IRQs so migration onto a core lacking
        // FEAT_SHA256 cleanly hands off remaining blocks to portable C.
        if (!arm64_has_sha256_ce()) {
            irq_mask_restore(daif);
            return processed;
        }

        size_t remaining = block_count - processed;
        size_t chunk = ((daif & (1ULL << 7U)) != 0ULL
                        || remaining <= ARM64_SHA256_IRQ_CHUNK_BLOCKS)
            ? remaining
            : ARM64_SHA256_IRQ_CHUNK_BLOCKS;

        uint64_t cpacr = read_cpacr_el1();
        uint64_t fpen = (cpacr >> 20U) & 3ULL;
        int fpen_changed = (fpen != 3ULL);
        // Save/restore vector regs when FP/SIMD was already accessible at EL1
        // (FPEN == 0b01 or 0b11, preserving zeros at boot and live FP state at
        // runtime); zero-wipe before restoring CPACR_EL1 when FP was disabled.
        uint64_t preserve_fp = (fpen == 1ULL || fpen == 3ULL) ? 1ULL : 0ULL;
        if (fpen_changed) {
            write_cpacr_el1(cpacr | (3ULL << 20U));
        }

        arm64_sha256_ce_blocks(state, blocks + processed * 64U, chunk,
                               g_arm64_sha256_k, preserve_fp);

        if (fpen_changed) {
            write_cpacr_el1(cpacr);
        }
        irq_mask_restore(daif);

        processed += chunk;
    }

    return processed;
}

#endif // NEVA_ARM64_SHA2_CE
