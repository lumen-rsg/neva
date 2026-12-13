#include "high_boot.h"

#define PAGE_SIZE 4096UL
#define TABLE_COUNT 96U
#define ADDRESS_MASK 0x0000FFFFFFFFF000ULL
#define AP_RO (1ULL << 7)
#define PXN (1ULL << 53)
#define UXN (1ULL << 54)

// Every byte belongs to the Image footprint reserved by the bootloader.
static _Alignas(PAGE_SIZE) uint64_t g_tables[TABLE_COUNT][512];
static size_t g_table_count;
static int g_enabled;
static uint64_t g_highest_address;

void high_boot_reset(void) {
    if (g_enabled) return;
    for (size_t i = 0; i < TABLE_COUNT; i++) {
        for (size_t j = 0; j < 512; j++) g_tables[i][j] = 0;
    }
    g_table_count = 3;
    g_highest_address = 0;
}

static uint64_t* leaf(size_t root, uintptr_t address, int create, int target) {
    uint64_t* table = g_tables[root];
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

static int map(size_t root, uintptr_t start, uintptr_t physical, size_t length, BootMapKind kind) {
    if (g_enabled || !g_table_count || !length || (start & (PAGE_SIZE - 1))
        || (length & (PAGE_SIZE - 1)) || start >= (1ULL << 48)
        || length > (1ULL << 48) - start || kind < BOOT_MAP_RX || kind > BOOT_MAP_DEVICE
        || (physical & (PAGE_SIZE - 1)) || physical >= KERNEL_DIRECT_LIMIT
        || length > KERNEL_DIRECT_LIMIT - physical) return -1;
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
        uintptr_t pa = physical + address - start;
        uint64_t descriptor = pa | flags;
        if (kind == BOOT_MAP_RW && !(address & ((1UL << 21) - 1))
            && !(pa & ((1UL << 21) - 1))
            && start + length - address >= (1UL << 21)) {
            entry = leaf(root, address, 1, 21);
            if (!entry) return -1;
            if (!*entry || (*entry & 3U) == 1U) {
                step = 1UL << 21;
                descriptor &= ~2ULL;
            } else entry = NULL;
        }
        if (!entry) entry = leaf(root, address, 1, 12);
        if (!entry || (*entry && *entry != descriptor)) return -1;
        *entry = descriptor;
        if (pa + step - 1 > g_highest_address) g_highest_address = pa + step - 1;
        address += step;
    }
    return 0;
}

int high_boot_map(uintptr_t address, uintptr_t physical, size_t length, BootMapKind kind) {
    if (address < KERNEL_DIRECT_BASE || length > UINTPTR_MAX - address) return -1;
    return map(1, address & 0x0000ffffffffffffUL, physical, length, kind);
}

int high_boot_identity(uintptr_t physical, size_t length, BootMapKind kind) {
    return map(0, physical, physical, length, kind);
}

uintptr_t high_boot_empty_root(void) { return (uintptr_t)g_tables[2]; }
size_t high_boot_table_count(void) { return g_table_count; }

int high_boot_seal(void) {
    if (g_enabled || g_table_count < 3) return -1;
    g_enabled = 1;
    return 0;
}

// Used only during physical construction and by the host table tests.
uint64_t high_boot_descriptor(uintptr_t address) {
    size_t root = address >= KERNEL_DIRECT_BASE ? 1 : 0;
    if (!g_table_count || (root == 0 && address >= (1UL << 48))) return 0;
    address &= 0x0000ffffffffffffUL;
    uint64_t* entry = leaf(root, address, 0, 21);
    if (entry && (*entry & 3U) == 1U) return *entry;
    entry = leaf(root, address, 0, 12);
    return entry ? *entry : 0;
}

int high_boot_enable(void) {
#ifdef NEVA_HOST_TEST
    return -1;
#else
    uint64_t features, sctlr;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(features));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (!g_enabled || g_table_count < 3 || (sctlr & 1U) || ((features >> 28) & 15U) == 15U) return -1;
    uint64_t ips = features & 15U;
    if (ips > 5) ips = 5;
    const unsigned int pa_bits[] = {32, 36, 40, 42, 44, 48};
    if (g_highest_address >> pa_bits[ips]) return -1;
    // Both roots: 48 VA bits, 4 KiB granule, WB inner-shareable table walks.
    uint64_t tcr = 16U | (1U << 8) | (1U << 10) | (3U << 12)
        | (16U << 16) | (1UL << 24) | (1UL << 26) | (3UL << 28)
        | (2UL << 30) | (ips << 32);
    __asm__ volatile(
        "dsb sy\nmsr mair_el1, %0\nmsr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\nmsr ttbr1_el1, %3\nisb\n"
        "tlbi vmalle1\ndsb sy\nisb\n"
        : : "r"(0xffUL), "r"(tcr), "r"((uintptr_t)g_tables[0]),
            "r"((uintptr_t)g_tables[1]) : "memory");
    sctlr |= 1ULL | (1ULL << 2) | (1ULL << 12) | (1ULL << 14) | (1ULL << 15)
        | (1ULL << 19) | (1ULL << 26);
    __asm__ volatile("ic iallu\ndsb sy\nisb\nmsr sctlr_el1, %0\nisb"
                     : : "r"(sctlr) : "memory");
    return 0;
#endif
}
