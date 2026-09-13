#include "boot_pmm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    BootMemoryMap map = {.banks = {{0, 0x10000}, {0x400000000, 0x8000}}, .bank_count = 2};
    assert(!boot_memory_reserve(&map, 0x2800, 0x1000));
    assert(!boot_memory_reserve(&map, 0x3000, 0x1800)); // Overlapping, subpage reservation.
    assert(!boot_memory_reserve(&map, 0x7000, 0x1000));
    BootPmm pmm;
    uint8_t bits[16];
    assert(!boot_pmm_init(&pmm, &map, bits, sizeof(bits)));
    assert(pmm.pages == 19 && pmm.free_pages == 19);
    uintptr_t pages[19];
    for (size_t i = 0; i < 19; i++) {
        pages[i] = boot_pmm_alloc(&pmm);
        assert(pages[i] && pages[i] == boot_pmm_address(&pmm, i));
        assert(pages[i] < 0x2000 || pages[i] >= 0x5000);
        assert(pages[i] != 0x7000);
        for (size_t j = 0; j < i; j++) assert(pages[j] != pages[i]);
    }
    assert(!boot_pmm_alloc(&pmm) && !pmm.free_pages);
    assert(boot_pmm_free(&pmm, 0) < 0 && boot_pmm_free(&pmm, 0x7000) < 0);
    assert(boot_pmm_free(&pmm, pages[0] + 1) < 0 && boot_pmm_free(&pmm, 0x200000000) < 0);
    for (size_t i = 19; i-- > 0;) {
        assert(!boot_pmm_free(&pmm, pages[i]));
        assert(boot_pmm_free(&pmm, pages[i]) < 0);
    }
    assert(pmm.free_pages == pmm.pages);
    for (size_t i = 0; i < 19; i++) assert(boot_pmm_alloc(&pmm) == pages[i]);
    assert(boot_pmm_init(&pmm, &map, bits, 1) < 0 && !pmm.bitmap);
    map.banks[1].base = 0x8000;
    assert(boot_pmm_init(&pmm, &map, bits, sizeof(bits)) < 0);
    map.banks[1] = (BootRamRange){UINT64_MAX - 3, 8};
    assert(boot_pmm_init(&pmm, &map, bits, sizeof(bits)) < 0);
    assert(boot_memory_reserve(&map, UINT64_MAX - 1, 4) < 0);
    // Exact board topology: metadata is packed over pages, never over holes.
    map = (BootMemoryMap){.banks = {{0x200000, 0xefe00000}, {0x100000000, 0x100000000},
        {0x2f0000000, 0x10000000}, {0x400000000, 0x200000000}}, .bank_count = 4};
    uint8_t* large = malloc(524288);
    assert(large && !boot_pmm_init(&pmm, &map, large, 524288));
    assert(pmm.pages == 4193792);
    for (size_t i = 0; i < pmm.pages; i++) assert(boot_pmm_alloc(&pmm) == boot_pmm_address(&pmm, i));
    assert(!boot_pmm_alloc(&pmm));
    for (size_t i = pmm.pages; i-- > 0;) assert(!boot_pmm_free(&pmm, boot_pmm_address(&pmm, i)));
    assert(pmm.free_pages == pmm.pages);
    free(large);
    puts("boot_pmm_test: PASS (holes, reservations, exhaustion, frees, full 16 GiB topology)");
}
