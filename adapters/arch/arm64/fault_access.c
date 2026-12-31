//
// ARM64 recoverable data accesses for userspace boundary copies.
//

#include "cpulocal.h"
#include "fault_access.h"
#include "mmu.h"
#include "user_access.h"

#include <stddef.h>
#include <stdint.h>

extern int g_arm64_pan_enabled;

static inline int arm64_at_user_page_normal(uintptr_t vaddr, int write_access) {
    uint64_t par;
    if (write_access) {
        __asm__ volatile(
            "at s1e0w, %1\n"
            "isb\n"
            "mrs %0, par_el1\n"
            : "=r"(par)
            : "r"(vaddr)
            : "memory");
    } else {
        __asm__ volatile(
            "at s1e0r, %1\n"
            "isb\n"
            "mrs %0, par_el1\n"
            : "=r"(par)
            : "r"(vaddr)
            : "memory");
    }
    // Require translation success (F==0) AND Normal Write-Back RAM (MAIR[1]=0xFF),
    // which excludes Device-nGnRnE (0x00) and Normal-NC (0x44) MMIO/device pages.
    return ((par & 1ULL) == 0ULL) && (((par >> 56) & 0xFFULL) == 0xFFULL);
}

static inline uint64_t arm64_daif_mask_save(void) {
    uint64_t saved_daif;
    __asm__ volatile("mrs %0, daif" : "=r"(saved_daif));
    if ((saved_daif & 0xC0ULL) != 0xC0ULL) {
        __asm__ volatile("msr daifset, #3" ::: "memory");
    }
    return saved_daif;
}

static inline void arm64_daif_restore(uint64_t saved_daif) {
    if ((saved_daif & 0xC0ULL) != 0xC0ULL) {
        __asm__ volatile("msr daif, %0" :: "r"(saved_daif) : "memory");
    }
}

static int arm64_probe_user_range_normal(uintptr_t start, size_t size,
                                         int write_access) {
    uint64_t saved_daif = arm64_daif_mask_save();

    int ok = 1;
    uintptr_t end = start + size;
    uintptr_t page = start & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    for (;;) {
        if (!arm64_at_user_page_normal(page, write_access)) {
            ok = 0;
            break;
        }
        uintptr_t next = page + MMU_PAGE_SIZE;
        if (next >= end || next < page) break;
        page = next;
    }

    arm64_daif_restore(saved_daif);
    return ok;
}

// Caller MUST mask IRQ/FIQ before calling so no interrupt or context switch
// can observe a live user_access_fixup or cleared PAN.
static int arm64_fault_copy_core_masked(void* destination, const void* source,
                                        size_t size, volatile uintptr_t* slot,
                                        int toggle_pan) {
    uintptr_t fixup;
    uintptr_t d = (uintptr_t)destination;
    uintptr_t s = (uintptr_t)source;
    size_t rem = size;
    uint64_t tmp0;
    uint64_t tmp1;
    uint64_t tmp2;
    uint64_t tmp3;
    int result;

    // On Normal WB RAM (SCTLR_EL1.A == 0), aligning dst to 8 bytes lets 64B
    // unrolled ldp/stp run at full speed even when (dst ^ src) & 7 != 0.
    __asm__ volatile(
        "adr %[fixup], 8f\n"
        "str %[fixup], [%[slot]]\n"
        "cbz %w[pan], 1f\n"
        ".inst 0xd500409f\n" // msr pan, #0
        "1:\n"
        "cmp %[rem], #16\n"
        "b.lo 4f\n"
        "ands %[tmp0], %[d], #7\n"
        "b.eq 2f\n"
        "mov %[tmp1], #8\n"
        "sub %[tmp0], %[tmp1], %[tmp0]\n"
        "10:\n"
        "ldrb %w[tmp1], [%[s]], #1\n"
        "strb %w[tmp1], [%[d]], #1\n"
        "sub %[rem], %[rem], #1\n"
        "subs %[tmp0], %[tmp0], #1\n"
        "b.ne 10b\n"
        "2:\n"
        "cmp %[rem], #64\n"
        "b.lo 3f\n"
        "20:\n"
        "ldp %[tmp0], %[tmp1], [%[s], #0]\n"
        "ldp %[tmp2], %[tmp3], [%[s], #16]\n"
        "stp %[tmp0], %[tmp1], [%[d], #0]\n"
        "stp %[tmp2], %[tmp3], [%[d], #16]\n"
        "ldp %[tmp0], %[tmp1], [%[s], #32]\n"
        "ldp %[tmp2], %[tmp3], [%[s], #48]\n"
        "stp %[tmp0], %[tmp1], [%[d], #32]\n"
        "stp %[tmp2], %[tmp3], [%[d], #48]\n"
        "add %[s], %[s], #64\n"
        "add %[d], %[d], #64\n"
        "sub %[rem], %[rem], #64\n"
        "cmp %[rem], #64\n"
        "b.hs 20b\n"
        "3:\n"
        "cmp %[rem], #16\n"
        "b.lo 4f\n"
        "30:\n"
        "ldp %[tmp0], %[tmp1], [%[s]], #16\n"
        "stp %[tmp0], %[tmp1], [%[d]], #16\n"
        "sub %[rem], %[rem], #16\n"
        "cmp %[rem], #16\n"
        "b.hs 30b\n"
        "4:\n"
        "cmp %[rem], #8\n"
        "b.lo 5f\n"
        "ldr %[tmp0], [%[s]], #8\n"
        "str %[tmp0], [%[d]], #8\n"
        "sub %[rem], %[rem], #8\n"
        "5:\n"
        "cmp %[rem], #4\n"
        "b.lo 6f\n"
        "ldr %w[tmp0], [%[s]], #4\n"
        "str %w[tmp0], [%[d]], #4\n"
        "sub %[rem], %[rem], #4\n"
        "6:\n"
        "cbz %[rem], 7f\n"
        "60:\n"
        "ldrb %w[tmp0], [%[s]], #1\n"
        "strb %w[tmp0], [%[d]], #1\n"
        "subs %[rem], %[rem], #1\n"
        "b.ne 60b\n"
        "7:\n"
        "cbz %w[pan], 70f\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "70:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 9f\n"
        "8:\n"
        "cbz %w[pan], 80f\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "80:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "9:\n"
        : [fixup] "=&r"(fixup),
          [d] "+&r"(d), [s] "+&r"(s), [rem] "+&r"(rem),
          [tmp0] "=&r"(tmp0), [tmp1] "=&r"(tmp1),
          [tmp2] "=&r"(tmp2), [tmp3] "=&r"(tmp3),
          [result] "=&r"(result)
        : [slot] "r"(slot), [pan] "r"(toggle_pan)
        : "cc", "memory");

    return result;
}

static int arm64_fault_copy_cstr_core_masked(char* destination,
                                             const uint8_t* source,
                                             size_t max_len, size_t* out_len,
                                             volatile uintptr_t* slot,
                                             int toggle_pan) {
    uintptr_t fixup;
    uintptr_t d = (uintptr_t)destination;
    uintptr_t s = (uintptr_t)source;
    size_t rem = max_len;
    uint64_t word;
    uint64_t tmp0;
    const uint64_t magic01 = 0x0101010101010101ULL;
    const uint64_t magic80 = 0x8080808080808080ULL;
    int result;

    // Align source to 8 bytes before 8-byte SWAR NUL scan so word loads never
    // cross a 4 KiB page boundary into an unmapped page.
    __asm__ volatile(
        "adr %[fixup], 6f\n"
        "str %[fixup], [%[slot]]\n"
        "cbz %w[pan], 1f\n"
        ".inst 0xd500409f\n" // msr pan, #0
        "1:\n"
        "cbz %[rem], 4f\n"
        "tst %[s], #7\n"
        "b.eq 2f\n"
        "ldrb %w[word], [%[s]], #1\n"
        "strb %w[word], [%[d]], #1\n"
        "cbz %w[word], 5f\n"
        "sub %[rem], %[rem], #1\n"
        "b 1b\n"
        "2:\n"
        "cmp %[rem], #8\n"
        "b.lo 3f\n"
        "ldr %[word], [%[s]]\n"
        "sub %[tmp0], %[word], %[m01]\n"
        "bic %[tmp0], %[tmp0], %[word]\n"
        "tst %[tmp0], %[m80]\n"
        "b.ne 3f\n"
        "str %[word], [%[d]], #8\n"
        "add %[s], %[s], #8\n"
        "sub %[rem], %[rem], #8\n"
        "b 2b\n"
        "3:\n"
        "cbz %[rem], 4f\n"
        "ldrb %w[word], [%[s]], #1\n"
        "strb %w[word], [%[d]], #1\n"
        "cbz %w[word], 5f\n"
        "sub %[rem], %[rem], #1\n"
        "b 3b\n"
        "4:\n"
        "cbz %w[pan], 40f\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "40:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n" // max_len copied, no NUL
        "b 7f\n"
        "5:\n"
        "cbz %w[pan], 50f\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "50:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #1\n" // NUL found
        "b 7f\n"
        "6:\n"
        "cbz %w[pan], 60f\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "60:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n" // fault
        "7:\n"
        : [fixup] "=&r"(fixup),
          [d] "+&r"(d), [s] "+&r"(s), [rem] "+&r"(rem),
          [word] "=&r"(word), [tmp0] "=&r"(tmp0), [result] "=&r"(result)
        : [slot] "r"(slot), [pan] "r"(toggle_pan),
          [m01] "r"(magic01), [m80] "r"(magic80)
        : "cc", "memory");

    if (out_len) {
        if (result == 1) {
            // d was post-incremented past the written NUL byte.
            *out_len = (size_t)(d - (uintptr_t)destination - 1U);
        } else if (result == 0) {
            *out_len = max_len;
        } else {
            *out_len = (size_t)(d - (uintptr_t)destination);
        }
    }
    return result;
}

int fault_access_load_u8(const uint8_t* source, uint8_t* value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !source || !value) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uintptr_t fixup;
    uint64_t saved_daif;
    uint32_t loaded;
    int result;

    // IRQ and FIQ masking prevents a context switch while the per-CPU fixup is
    // armed. The exception handler redirects a data abort to label 1, where the
    // original interrupt mask is restored before returning an error.
    __asm__ volatile(
        "mrs %[saved_daif], daif\n"
        "msr daifset, #3\n"
        "adr %[fixup], 1f\n"
        "str %[fixup], [%[slot]]\n"
        "ldrb %w[loaded], [%[source]]\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 2f\n"
        "1:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "2:\n"
        "msr daif, %[saved_daif]\n"
        : [saved_daif] "=&r"(saved_daif), [fixup] "=&r"(fixup),
          [loaded] "=&r"(loaded), [result] "=&r"(result)
        : [slot] "r"(slot), [source] "r"(source)
        : "memory"
    );

    if (result == 0) *value = (uint8_t)loaded;
    return result;
}

int fault_access_store_u8(uint8_t* destination, uint8_t value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uintptr_t fixup;
    uint64_t saved_daif;
    uint32_t stored = value;
    int result;

    __asm__ volatile(
        "mrs %[saved_daif], daif\n"
        "msr daifset, #3\n"
        "adr %[fixup], 1f\n"
        "str %[fixup], [%[slot]]\n"
        "strb %w[stored], [%[destination]]\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 2f\n"
        "1:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "2:\n"
        "msr daif, %[saved_daif]\n"
        : [saved_daif] "=&r"(saved_daif), [fixup] "=&r"(fixup),
          [result] "=&r"(result)
        : [slot] "r"(slot), [destination] "r"(destination),
          [stored] "r"(stored)
        : "memory"
    );

    return result;
}

int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination || !source) return -1;
    uint64_t saved_daif = arm64_daif_mask_save();
    int rc = arm64_fault_copy_core_masked(destination, source, size,
                                          &cpu->user_access_fixup, 0);
    arm64_daif_restore(saved_daif);
    return rc;
}

int arch_fault_copy_cstr(char* kernel_dst, const uint8_t* kernel_src,
                         size_t max_len, size_t* out_len) {
    if (max_len == 0) {
        if (out_len) *out_len = 0;
        return 0;
    }
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !kernel_dst || !kernel_src) return -1;
    uint64_t saved_daif = arm64_daif_mask_save();
    int rc = arm64_fault_copy_cstr_core_masked(kernel_dst, kernel_src, max_len,
                                               out_len, &cpu->user_access_fixup,
                                               0);
    arm64_daif_restore(saved_daif);
    return rc;
}

int arch_user_range_accessible(uintptr_t user_addr, size_t size,
                               int write_access) {
    if (size == 0) return 1;
    if (user_addr >= USER_STACK_TOP || size > USER_STACK_TOP - user_addr) {
        return 0;
    }
    return arm64_probe_user_range_normal(user_addr, size, write_access);
}

int arch_user_copy_from(void* kernel_dst, uintptr_t user_src, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !kernel_dst || user_src >= USER_STACK_TOP
        || size > USER_STACK_TOP - user_src) {
        return -1;
    }
    int pan = g_arm64_pan_enabled;
    uint8_t* dst = (uint8_t*)kernel_dst;
    size_t copied = 0;
    while (copied < size) {
        uintptr_t cur = user_src + copied;
        size_t page_rem = MMU_PAGE_SIZE - (cur & (MMU_PAGE_SIZE - 1U));
        size_t chunk = (size - copied < page_rem) ? (size - copied) : page_rem;
        uint64_t saved_daif = arm64_daif_mask_save();
        int rc = arm64_at_user_page_normal(cur, 0)
            ? arm64_fault_copy_core_masked(&dst[copied], (const void*)cur,
                                           chunk, &cpu->user_access_fixup, pan)
            : -1;
        arm64_daif_restore(saved_daif);
        if (rc < 0) return -1;
        copied += chunk;
    }
    return 0;
}

int arch_user_copy_to(uintptr_t user_dst, const void* kernel_src, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !kernel_src || user_dst >= USER_STACK_TOP
        || size > USER_STACK_TOP - user_dst) {
        return -1;
    }
    int pan = g_arm64_pan_enabled;
    size_t first_page_rem = MMU_PAGE_SIZE - (user_dst & (MMU_PAGE_SIZE - 1U));
    if (__builtin_expect(size <= first_page_rem, 1)) {
        uint64_t saved_daif = arm64_daif_mask_save();
        int rc = arm64_at_user_page_normal(user_dst, 1)
            ? arm64_fault_copy_core_masked((void*)user_dst, kernel_src, size,
                                           &cpu->user_access_fixup, pan)
            : -1;
        arm64_daif_restore(saved_daif);
        return rc;
    }
    // Multi-page write: probe every page for EL0 write permission + Normal WB
    // RAM BEFORE writing any bytes so RO/COW/unmapped/device tails never leave
    // partial writes on earlier pages.
    if (!arm64_probe_user_range_normal(user_dst, size, 1)) {
        return -1;
    }
    const uint8_t* src = (const uint8_t*)kernel_src;
    size_t copied = 0;
    while (copied < size) {
        uintptr_t cur = user_dst + copied;
        size_t page_rem = MMU_PAGE_SIZE - (cur & (MMU_PAGE_SIZE - 1U));
        size_t chunk = (size - copied < page_rem) ? (size - copied) : page_rem;
        uint64_t saved_daif = arm64_daif_mask_save();
        int rc = arm64_at_user_page_normal(cur, 1)
            ? arm64_fault_copy_core_masked((void*)cur, &src[copied], chunk,
                                           &cpu->user_access_fixup, pan)
            : -1;
        arm64_daif_restore(saved_daif);
        if (rc < 0) return -1;
        copied += chunk;
    }
    return 0;
}

int arch_user_copy_string(char* kernel_dst, size_t dst_size,
                          uintptr_t user_src) {
    if (!kernel_dst || dst_size == 0) return -2;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || user_src >= USER_STACK_TOP) return -2;

    int pan = g_arm64_pan_enabled;
    size_t max_len = USER_STACK_TOP - user_src;
    if (max_len > dst_size) max_len = dst_size;

    size_t copied = 0;
    while (copied < max_len) {
        uintptr_t cur = user_src + copied;
        size_t page_rem = MMU_PAGE_SIZE - (cur & (MMU_PAGE_SIZE - 1U));
        size_t chunk = (max_len - copied < page_rem)
            ? (max_len - copied) : page_rem;
        size_t got = 0;
        uint64_t saved_daif = arm64_daif_mask_save();
        int rc = arm64_at_user_page_normal(cur, 0)
            ? arm64_fault_copy_cstr_core_masked(
                  &kernel_dst[copied], (const uint8_t*)cur, chunk, &got,
                  &cpu->user_access_fixup, pan)
            : -1;
        arm64_daif_restore(saved_daif);
        if (rc == 1) {
            return (int)(copied + got);
        }
        if (rc < 0) {
            kernel_dst[copied] = '\0';
            return -2;
        }
        copied += chunk;
    }
    if (max_len < dst_size) {
        kernel_dst[max_len] = '\0';
        return -1;
    }
    kernel_dst[dst_size - 1U] = '\0';
    return -1;
}
