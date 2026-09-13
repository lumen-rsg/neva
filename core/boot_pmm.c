#include "boot_pmm.h"

int boot_memory_reserve(BootMemoryMap* map, uint64_t base, uint64_t size) {
    if (!map || !size || size > UINT64_MAX - base || map->reserved_count >= BOOT_RAM_RESERVATIONS) return -1;
    map->reserved[map->reserved_count++] = (BootRamRange){base, size};
    return 0;
}

static int append(BootPmm* pmm, uint64_t start, uint64_t end) {
    if (start > UINT64_MAX - (BOOT_PAGE_SIZE - 1)) return -1;
    start = (start + BOOT_PAGE_SIZE - 1) & ~(BOOT_PAGE_SIZE - 1);
    end &= ~(BOOT_PAGE_SIZE - 1);
    if (end <= start) return 0;
    if (pmm->count == BOOT_RAM_EXTENTS || (end - start) / BOOT_PAGE_SIZE > SIZE_MAX - pmm->pages) return -1;
    pmm->usable[pmm->count++] = (BootRamRange){start, end - start};
    pmm->pages += (end - start) / BOOT_PAGE_SIZE;
    return 0;
}

int boot_pmm_init(BootPmm* pmm, const BootMemoryMap* map, uint8_t* bitmap, size_t bytes) {
    if (!pmm) return -1;
    *pmm = (BootPmm){0};
    if (!map || !bitmap || !bytes || !map->bank_count || map->bank_count > BOOT_RAM_BANKS
        || map->reserved_count > BOOT_RAM_RESERVATIONS) return -1;
    for (size_t i = 0; i < map->reserved_count; i++) {
        BootRamRange r = map->reserved[i];
        if (!r.size || r.size > UINT64_MAX - r.base) goto fail;
    }
    for (size_t i = 0; i < map->bank_count; i++) {
        BootRamRange bank = map->banks[i];
        if (!bank.size || bank.size > UINT64_MAX - bank.base) goto fail;
        uint64_t end = bank.base + bank.size;
        for (size_t j = 0; j < i; j++) {
            BootRamRange other = map->banks[j];
            if (bank.base < other.base + other.size && other.base < end) goto fail;
        }
        // Subtract the union of reservations without ordering assumptions.
        // Page zero is never allocatable (zero is the allocation failure token).
        uint64_t cursor = bank.base < BOOT_PAGE_SIZE ? BOOT_PAGE_SIZE : bank.base;
        while (cursor < end) {
            uint64_t next = end, skip = cursor;
            for (size_t j = 0; j < map->reserved_count; j++) {
                BootRamRange r = map->reserved[j];
                if (r.base <= cursor && r.base + r.size > skip) skip = r.base + r.size;
                if (r.base > cursor && r.base < next) next = r.base;
            }
            if (skip > cursor) { cursor = skip; continue; }
            if (append(pmm, cursor, next) < 0) goto fail;
            cursor = next;
        }
    }
    if (!pmm->pages || (pmm->pages - 1) / 8 >= bytes) goto fail;
    for (size_t i = 0; i < (pmm->pages + 7) / 8; i++) bitmap[i] = 0;
    pmm->bitmap = bitmap;
    pmm->free_pages = pmm->pages;
    return 0;
fail:
    *pmm = (BootPmm){0};
    return -1;
}

uintptr_t boot_pmm_address(const BootPmm* pmm, size_t index) {
    if (!pmm || index >= pmm->pages) return 0;
    for (size_t i = 0; i < pmm->count; i++) {
        size_t pages = pmm->usable[i].size / BOOT_PAGE_SIZE;
        if (index < pages) return pmm->usable[i].base + index * BOOT_PAGE_SIZE;
        index -= pages;
    }
    return 0;
}

uintptr_t boot_pmm_alloc(BootPmm* pmm) {
    if (!pmm || !pmm->bitmap || !pmm->free_pages) return 0;
    for (size_t scanned = 0; scanned < pmm->pages; scanned++) {
        size_t index = pmm->cursor;
        pmm->cursor = (index + 1 == pmm->pages) ? 0 : index + 1;
        uint8_t mask = (uint8_t)(1U << (index & 7));
        if (!(pmm->bitmap[index / 8] & mask)) {
            pmm->bitmap[index / 8] |= mask;
            pmm->free_pages--;
            return boot_pmm_address(pmm, index);
        }
    }
    return 0;
}

int boot_pmm_free(BootPmm* pmm, uintptr_t address) {
    if (!pmm || !pmm->bitmap || (address & (BOOT_PAGE_SIZE - 1))) return -1;
    size_t index = 0;
    for (size_t i = 0; i < pmm->count; i++) {
        BootRamRange r = pmm->usable[i];
        if (address >= r.base && address - r.base < r.size) {
            index += (address - r.base) / BOOT_PAGE_SIZE;
            uint8_t mask = (uint8_t)(1U << (index & 7));
            if (!(pmm->bitmap[index / 8] & mask)) return -1;
            pmm->bitmap[index / 8] &= (uint8_t)~mask;
            pmm->free_pages++;
            pmm->cursor = index;
            return 0;
        }
        index += r.size / BOOT_PAGE_SIZE;
    }
    return -1;
}
