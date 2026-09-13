#include "boot_mmu.h"

#define PAGE_SIZE 4096UL
#define TABLE_COUNT 32U
#define ADDRESS_MASK 0x0000FFFFFFFFF000ULL
#define AP_RO (1ULL << 7)
#define PXN (1ULL << 53)
#define UXN (1ULL << 54)

// Every byte belongs to the Image footprint reserved by the bootloader.
static _Alignas(PAGE_SIZE) uint64_t g_tables[TABLE_COUNT][512];
static size_t g_table_count;
static int g_enabled;
static uint64_t g_highest_address;

void boot_mmu_reset(void) {
    if (g_enabled) return;
    for (size_t i = 0; i < TABLE_COUNT; i++) {
        for (size_t j = 0; j < 512; j++) g_tables[i][j] = 0;
    }
    g_table_count = 1;
    g_highest_address = 0;
}

static uint64_t* leaf(uintptr_t address, int create, int target) {
    uint64_t* table = g_tables[0];
    for (int shift = 39; shift > target; shift -= 9) {
        uint64_t* entry = &table[(address >> shift) & 511U];
        if (!*entry) {
            if (!create || g_table_count == TABLE_COUNT) return NULL;
            *entry = (uintptr_t)g_tables[g_table_count++] | 3U;
        }
        if ((*entry & 3U) != 3U) return NULL;
        table = (uint64_t*)(uintptr_t)(*entry & ADDRESS_MASK);
    }
    return &table[(address >> target) & 511U];
}

int boot_mmu_map(uintptr_t start, size_t length, BootMapKind kind) {
    if (g_enabled || !g_table_count || !length || (start & (PAGE_SIZE - 1))
        || (length & (PAGE_SIZE - 1)) || start >= (1ULL << 48)
        || length > (1ULL << 48) - start || kind > BOOT_MAP_DEVICE) return -1;
    uint64_t flags = 3U | (1U << 10) | UXN;
    if (kind == BOOT_MAP_DEVICE) flags |= (1U << 2) | PXN;
    else flags |= 3U << 8; // Inner-shareable normal write-back memory.
    if (kind == BOOT_MAP_RO || kind == BOOT_MAP_RX) flags |= AP_RO;
    if (kind != BOOT_MAP_RX) flags |= PXN;
    for (uintptr_t address = start; address < start + length;) {
        // Use L2 blocks only for wholly-owned, aligned normal RW ranges.
        // The Image/DTB/guards stay on L3 pages and can never be widened.
        size_t step = PAGE_SIZE;
        uint64_t* entry = NULL;
        uint64_t descriptor = address | flags;
        if (kind == BOOT_MAP_RW && !(address & ((1UL << 21) - 1))
            && start + length - address >= (1UL << 21)) {
            entry = leaf(address, 1, 21);
            if (!entry) return -1;
            if (!*entry || (*entry & 3U) == 1U) {
                step = 1UL << 21;
                descriptor &= ~2ULL;
            } else entry = NULL;
        }
        if (!entry) entry = leaf(address, 1, 12);
        if (!entry || (*entry && *entry != descriptor)) return -1;
        *entry = descriptor;
        if (address + step - 1 > g_highest_address) g_highest_address = address + step - 1;
        address += step;
    }
    return 0;
}

uint64_t boot_mmu_descriptor(uintptr_t address) {
    if (!g_table_count || address >= (1ULL << 48)) return 0;
    uint64_t* block = leaf(address, 0, 21);
    if (block && (*block & 3U) == 1U) return *block;
    uint64_t* entry = leaf(address, 0, 12);
    return entry ? *entry : 0;
}

size_t boot_mmu_table_count(void) {
    return g_table_count;
}

static int enable_local(void) {
#ifdef NEVA_HOST_TEST
    return -1;
#else
    uint64_t features, sctlr;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(features));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    // Require 4 KiB translation granules and a clean MMU-off entry.
    if (!g_table_count || (sctlr & 1U) || ((features >> 28) & 15U) == 15U) return -1;
    uint64_t ips = features & 15U;
    if (ips > 5) ips = 5; // Four-level tables encode at most 48 PA bits.
    const unsigned int pa_bits[] = {32, 36, 40, 42, 44, 48};
    if (g_highest_address >> pa_bits[ips]) return -1;
    uint64_t tcr = 16U | (1U << 8) | (1U << 10) | (3U << 12)
        | (16U << 16) | (1U << 23) | (ips << 32); // TTBR1 walks disabled.
    uint64_t mair = 0xFF; // Attr0=normal WB; Attr1=device nGnRnE.
    // With D-cache disabled, table stores reach PoC before the first table walk.
    // Invalidate the local instruction cache before enabling executable mappings.
    __asm__ volatile(
        "dsb sy\nmsr mair_el1, %0\nmsr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\nmsr ttbr1_el1, xzr\nisb\n"
        "tlbi vmalle1\ndsb sy\nisb\n"
        : : "r"(mair), "r"(tcr), "r"((uintptr_t)g_tables[0]) : "memory");
    sctlr |= 1U | (1U << 2) | (1U << 12) | (1U << 19); // M, C, I, WXN.
    __asm__ volatile("ic iallu\ndsb sy\nisb\nmsr sctlr_el1, %0\nisb"
                     : : "r"(sctlr) : "memory");
    return 0;
#endif
}

int boot_mmu_enable(void) {
    if (g_enabled || enable_local() < 0) return -1;
    g_enabled = 1;
    return 0;
}

int boot_mmu_join(void) {
    if (!g_enabled) return -1;
    return enable_local();
}

const uint64_t* boot_mmu_root(void) {
    return g_enabled ? g_tables[0] : NULL;
}
