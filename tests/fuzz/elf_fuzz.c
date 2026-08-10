#include "debug.h"
#include "elf.h"
#include "mmu.h"
#include "pmm.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define FUZZ_IMAGE_SIZE 0x3000U
#define FUZZ_PAGES 16U

static _Alignas(MMU_PAGE_SIZE) uint8_t g_pages[FUZZ_PAGES][MMU_PAGE_SIZE];
static size_t g_allocated;
static uintptr_t g_mapped_va[FUZZ_PAGES];
static uintptr_t g_mapped_pa[FUZZ_PAGES];
static size_t g_mapping_count;

IConsole* g_console;

void kmsg_write(int level, const char* message) {
    (void)level;
    (void)message;
}

uintptr_t pmm_alloc_page(void) {
    if (g_allocated >= FUZZ_PAGES) return 0;
    memset(g_pages[g_allocated], 0, MMU_PAGE_SIZE);
    return (uintptr_t)g_pages[g_allocated++];
}

uintptr_t pmm_alloc_user_page(void) {
    return pmm_alloc_page();
}

void pmm_free_page(uintptr_t address) {
    (void)address;
}

int mmu_map_page(AddressSpace* address_space, uintptr_t virtual_address,
                 uintptr_t physical_address, uint64_t flags) {
    (void)address_space;
    (void)flags;
    if (g_mapping_count >= FUZZ_PAGES) return -1;
    for (size_t i = 0; i < g_mapping_count; i++) {
        if (g_mapped_va[i] == virtual_address) return -1;
    }
    g_mapped_va[g_mapping_count] = virtual_address;
    g_mapped_pa[g_mapping_count] = physical_address;
    g_mapping_count++;
    return 0;
}

uintptr_t mmu_unmap_page(AddressSpace* address_space, uintptr_t virtual_address) {
    (void)address_space;
    for (size_t i = 0; i < g_mapping_count; i++) {
        if (g_mapped_va[i] != virtual_address) continue;
        uintptr_t physical = g_mapped_pa[i];
        g_mapping_count--;
        g_mapped_va[i] = g_mapped_va[g_mapping_count];
        g_mapped_pa[i] = g_mapped_pa[g_mapping_count];
        return physical;
    }
    return 0;
}

static void make_seed(uint8_t* image) {
    memset(image, 0, FUZZ_IMAGE_SIZE);
    Elf64_Ehdr header = {0};
    header.e_ident[0] = ELFMAG0;
    header.e_ident[1] = ELFMAG1;
    header.e_ident[2] = ELFMAG2;
    header.e_ident[3] = ELFMAG3;
    header.e_ident[4] = ELFCLASS64;
    header.e_ident[5] = ELFDATA2LSB;
    header.e_ident[EI_VERSION] = EV_CURRENT;
    header.e_type = ET_EXEC;
    header.e_machine = EM_AARCH64;
    header.e_version = EV_CURRENT;
    header.e_entry = USER_CODE_BASE;
    header.e_phoff = sizeof(header);
    header.e_ehsize = sizeof(header);
    header.e_phentsize = sizeof(Elf64_Phdr);
    header.e_phnum = 2;
    memcpy(image, &header, sizeof(header));

    Elf64_Phdr segments[2] = {0};
    segments[0].p_type = PT_LOAD;
    segments[0].p_flags = PF_R | PF_X;
    segments[0].p_offset = 0x1000;
    segments[0].p_vaddr = USER_CODE_BASE;
    segments[0].p_filesz = 4;
    segments[0].p_memsz = MMU_PAGE_SIZE;
    segments[0].p_align = MMU_PAGE_SIZE;
    segments[1].p_type = PT_LOAD;
    segments[1].p_flags = PF_R | PF_W;
    segments[1].p_offset = 0x2000;
    segments[1].p_vaddr = USER_CODE_BASE + MMU_PAGE_SIZE;
    segments[1].p_filesz = 4;
    segments[1].p_memsz = MMU_PAGE_SIZE;
    segments[1].p_align = MMU_PAGE_SIZE;
    memcpy(image + sizeof(header), segments, sizeof(segments));
}

static void exercise(const uint8_t* data, size_t size) {
    AddressSpace address_space = {0};
    ElfLoadResult result = {0};
    g_allocated = 0;
    g_mapping_count = 0;
    vm_area_pool_init();
    vm_address_state_init(&address_space.vm);
    (void)elf_load(&address_space, data, size, 0, &result);
    vm_area_map_destroy(&address_space.vm.areas);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(data, size);
    uint8_t seed[FUZZ_IMAGE_SIZE];
    make_seed(seed);
    for (size_t i = 0; i < size; i++) {
        size_t position = (i * 131U + data[i]) % sizeof(seed);
        seed[position] ^= data[i];
    }
    exercise(seed, sizeof(seed));
    return 0;
}
