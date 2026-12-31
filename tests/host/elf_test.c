#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "elf.h"
#include "elf/elf_internal.h"
#include "mmu.h"
#include "pmm.h"

#define IMAGE_SIZE  0x3000U
#define TEST_PAGES  8
#define TEST_MAPPINGS 8

typedef struct {
    uintptr_t vaddr;
    uintptr_t paddr;
    uint64_t flags;
    int active;
} TestMapping;

static _Alignas(Elf64_Ehdr) uint8_t g_image[IMAGE_SIZE];
static _Alignas(MMU_PAGE_SIZE) uint8_t g_pages[TEST_PAGES][MMU_PAGE_SIZE];
static int g_page_used[TEST_PAGES];
static TestMapping g_mappings[TEST_MAPPINGS];
static int g_allocations;
static int g_frees;
static int g_unmaps;
static int g_allocation_limit;
static int g_map_fail_after;
static AddressSpace g_address_space;
static int g_vm_initialized;

IConsole* g_console = NULL;

void kmsg_write(int level, const char* msg) {
    (void)level;
    (void)msg;
}

static void reset_environment(void) {
    if (g_vm_initialized) vm_area_map_destroy(&g_address_space.vm.areas);
    memset(g_page_used, 0, sizeof(g_page_used));
    memset(g_mappings, 0, sizeof(g_mappings));
    g_allocations = 0;
    g_frees = 0;
    g_unmaps = 0;
    g_allocation_limit = TEST_PAGES;
    g_map_fail_after = TEST_MAPPINGS;
    memset(&g_address_space, 0, sizeof(g_address_space));
    vm_area_pool_init();
    vm_address_state_init(&g_address_space.vm);
    g_vm_initialized = 1;
}

uintptr_t pmm_alloc_page(void) {
    if (g_allocations >= g_allocation_limit) return 0;
    for (int i = 0; i < TEST_PAGES; i++) {
        if (!g_page_used[i]) {
            g_page_used[i] = 1;
            g_allocations++;
            memset(g_pages[i], 0xCC, MMU_PAGE_SIZE);
            return (uintptr_t)g_pages[i];
        }
    }
    return 0;
}

uintptr_t pmm_alloc_user_page(void) {
    return pmm_alloc_page();
}

void pmm_free_page(uintptr_t paddr) {
    for (int i = 0; i < TEST_PAGES; i++) {
        if (paddr == (uintptr_t)g_pages[i] && g_page_used[i]) {
            g_page_used[i] = 0;
            g_frees++;
            return;
        }
    }
}

int mmu_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                 uint64_t flags) {
    if (as != &g_address_space) return -1;
    int active_count = 0;
    for (int i = 0; i < TEST_MAPPINGS; i++) {
        if (g_mappings[i].active) {
            active_count++;
            if (g_mappings[i].vaddr == vaddr) return -1;
        }
    }
    if (active_count >= g_map_fail_after) return -1;
    for (int i = 0; i < TEST_MAPPINGS; i++) {
        if (!g_mappings[i].active) {
            g_mappings[i] = (TestMapping){
                .vaddr = vaddr,
                .paddr = paddr,
                .flags = flags,
                .active = 1,
            };
            return 0;
        }
    }
    return -1;
}

uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr) {
    if (as != &g_address_space) return 0;
    for (int i = 0; i < TEST_MAPPINGS; i++) {
        if (g_mappings[i].active && g_mappings[i].vaddr == vaddr) {
            g_mappings[i].active = 0;
            g_unmaps++;
            if ((g_mappings[i].flags & PTE_BACKING_MASK)
                == PTE_BACKING_PRIVATE) {
                pmm_free_page(g_mappings[i].paddr);
            }
            return g_mappings[i].paddr;
        }
    }
    return 0;
}

static int active_mapping_count(void) {
    int count = 0;
    for (int i = 0; i < TEST_MAPPINGS; i++) {
        if (g_mappings[i].active) count++;
    }
    return count;
}

static TestMapping* find_mapping(uintptr_t vaddr) {
    for (int i = 0; i < TEST_MAPPINGS; i++) {
        if (g_mappings[i].active && g_mappings[i].vaddr == vaddr) {
            return &g_mappings[i];
        }
    }
    return NULL;
}

static void make_valid_image(void) {
    memset(g_image, 0, sizeof(g_image));
    Elf64_Ehdr* hdr = (Elf64_Ehdr*)g_image;
    hdr->e_ident[0] = ELFMAG0;
    hdr->e_ident[1] = ELFMAG1;
    hdr->e_ident[2] = ELFMAG2;
    hdr->e_ident[3] = ELFMAG3;
    hdr->e_ident[4] = ELFCLASS64;
    hdr->e_ident[5] = ELFDATA2LSB;
    hdr->e_ident[EI_VERSION] = EV_CURRENT;
    hdr->e_type = ET_EXEC;
    hdr->e_machine = EM_AARCH64;
    hdr->e_version = EV_CURRENT;
    hdr->e_entry = USER_CODE_BASE;
    hdr->e_phoff = sizeof(*hdr);
    hdr->e_ehsize = sizeof(*hdr);
    hdr->e_phentsize = sizeof(Elf64_Phdr);
    hdr->e_phnum = 2;

    Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + hdr->e_phoff);
    ph[0].p_type = PT_LOAD;
    ph[0].p_flags = PF_R | PF_X;
    ph[0].p_offset = 0x1000;
    ph[0].p_vaddr = USER_CODE_BASE;
    ph[0].p_filesz = 4;
    ph[0].p_memsz = MMU_PAGE_SIZE;
    ph[0].p_align = MMU_PAGE_SIZE;
    ph[1].p_type = PT_LOAD;
    ph[1].p_flags = PF_R | PF_W;
    ph[1].p_offset = 0x2000;
    ph[1].p_vaddr = USER_CODE_BASE + MMU_PAGE_SIZE;
    ph[1].p_filesz = 4;
    ph[1].p_memsz = MMU_PAGE_SIZE;
    ph[1].p_align = MMU_PAGE_SIZE;

    g_image[0x1000] = 0x11;
    g_image[0x1001] = 0x22;
    g_image[0x1002] = 0x33;
    g_image[0x1003] = 0x44;
    g_image[0x2000] = 0xAA;
    g_image[0x2001] = 0xBB;
    g_image[0x2002] = 0xCC;
    g_image[0x2003] = 0xDD;
}

static int expect_rejected(const char* name, size_t image_size,
                           uintptr_t load_bias) {
    ElfLoadResult result = { .entry_point = 0xDEAD, .brk_base = 0xBEEF };
    int rc = elf_load(&g_address_space, g_image, image_size, load_bias, &result);
    if (rc != -1 || g_allocations != 0 || g_frees != 0
        || active_mapping_count() != 0
        || result.entry_point != 0xDEAD || result.brk_base != 0xBEEF) {
        printf("elf_test: rejected case failed: %s\n", name);
        return -1;
    }
    return 0;
}

#define REJECT_CASE(name, mutation)                                         \
    do {                                                                    \
        reset_environment();                                                \
        make_valid_image();                                                 \
        mutation;                                                           \
        if (expect_rejected(name, sizeof(g_image), 0) < 0) return 1;        \
    } while (0)

static int validate_real_elf_file(const char* path, int expect_two_page_text_only) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        printf("elf_test: unable to open fixture: %s\n", path);
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }
    long raw_size = ftell(file);
    if (raw_size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        printf("elf_test: invalid fixture size: %s\n", path);
        return -1;
    }
    size_t file_size = (size_t)raw_size;
    uint8_t* buffer = (uint8_t*)malloc(file_size);
    if (!buffer) {
        fclose(file);
        return -1;
    }
    if (fread(buffer, 1, file_size, file) != file_size) {
        free(buffer);
        fclose(file);
        printf("elf_test: short read on fixture: %s\n", path);
        return -1;
    }
    fclose(file);

    ElfNative_Ehdr hdr = { 0 };
    ElfLoadResult validated = { 0 };
    if (elf_validate_image(buffer, file_size, file_size, 0, &hdr,
                           &validated) != 0) {
        printf("elf_test: elf_validate_image rejected %s\n", path);
        free(buffer);
        return -1;
    }

    int load_count = 0;
    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        ElfNative_Phdr ph;
        if (elf_read_program_header(buffer, file_size, &hdr, i, &ph) < 0) {
            free(buffer);
            return -1;
        }
        if (ph.p_type != PT_LOAD) continue;
        if (ph.p_memsz == 0) {
            printf("elf_test: empty PT_LOAD in %s (index=%u)\n", path, i);
            free(buffer);
            return -1;
        }
        if ((ph.p_flags & PF_R) == 0
            || (ph.p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) {
            printf("elf_test: W^X violation in %s (flags=0x%x)\n",
                   path, ph.p_flags);
            free(buffer);
            return -1;
        }
        if (ph.p_align > 1
            && ((ph.p_align & (ph.p_align - 1)) != 0
                || ((ph.p_vaddr - ph.p_offset) & (ph.p_align - 1)) != 0)) {
            printf("elf_test: misaligned PT_LOAD in %s\n", path);
            free(buffer);
            return -1;
        }
        if (expect_two_page_text_only) {
            if (ph.p_flags != (PF_R | PF_X)
                || ph.p_offset != MMU_PAGE_SIZE
                || ph.p_vaddr != USER_CODE_BASE) {
                printf("elf_test: unexpected text-only segment layout in %s\n",
                       path);
                free(buffer);
                return -1;
            }
        }
        load_count++;
    }

    if (expect_two_page_text_only) {
        if (load_count != 1
            || file_size <= MMU_PAGE_SIZE
            || file_size > 2U * MMU_PAGE_SIZE) {
            printf("elf_test: fixture %s violated bounded 2-page text-only "
                   "contract (loads=%d size=%zu)\n",
                   path, load_count, file_size);
            free(buffer);
            return -1;
        }
        reset_environment();
        ElfLoadResult loaded = { 0 };
        if (elf_load(&g_address_space, buffer, file_size, 0, &loaded) != 0
            || loaded.entry_point != USER_CODE_BASE
            || loaded.brk_base != USER_CODE_BASE + MMU_PAGE_SIZE
            || active_mapping_count() != 1
            || g_address_space.vm.areas.area_count != 2) {
            printf("elf_test: elf_load failed for text-only fixture %s\n", path);
            free(buffer);
            return -1;
        }
        TestMapping* text = find_mapping(USER_CODE_BASE);
        if (!text || text->flags != PTE_USER_PRIVATE_RX) {
            printf("elf_test: text-only fixture %s wrong mapping flags\n", path);
            free(buffer);
            return -1;
        }
    }

    free(buffer);
    return 0;
}

int main(int argc, char** argv) {
    reset_environment();
    make_valid_image();
    ElfLoadResult result = { 0 };
    if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != 0
        || result.entry_point != USER_CODE_BASE
        || result.brk_base != USER_CODE_BASE + 2 * MMU_PAGE_SIZE
        || active_mapping_count() != 2
        || g_address_space.vm.areas.area_count != 3) {
        puts("elf_test: valid image failed");
        return 1;
    }
    TestMapping* text = find_mapping(USER_CODE_BASE);
    TestMapping* data = find_mapping(USER_CODE_BASE + MMU_PAGE_SIZE);
    const VmArea* text_area = vm_area_find(&g_address_space.vm.areas,
                                           USER_CODE_BASE);
    const VmArea* guard_area = vm_area_find(
        &g_address_space.vm.areas,
        result.brk_base + USER_DEFAULT_BRK_RESERVE);
    if (!text || !data || !text_area || !guard_area
        || text->flags != PTE_USER_PRIVATE_RX
        || data->flags != PTE_USER_PRIVATE_RW
        || text_area->kind != VM_AREA_IMAGE
        || text_area->prot != (VM_PROT_READ | VM_PROT_EXEC)
        || guard_area->kind != VM_AREA_GUARD
        || guard_area->owner_id != VM_OWNER_HEAP_GUARD
        || memcmp((void*)text->paddr, &g_image[0x1000], 4) != 0
        || memcmp((void*)data->paddr, &g_image[0x2000], 4) != 0
        || ((uint8_t*)text->paddr)[4] != 0
        || ((uint8_t*)data->paddr)[4] != 0) {
        puts("elf_test: mapping content or permissions failed");
        return 1;
    }

    reset_environment();
    make_valid_image();
    if (expect_rejected("truncated header", sizeof(Elf64_Ehdr) - 1, 0) < 0) return 1;
    REJECT_CASE("bad magic", ((Elf64_Ehdr*)g_image)->e_ident[0] = 0);
    REJECT_CASE("ident version", ((Elf64_Ehdr*)g_image)->e_ident[EI_VERSION] = 0);
    REJECT_CASE("format version", ((Elf64_Ehdr*)g_image)->e_version = 0);
    REJECT_CASE("file type", ((Elf64_Ehdr*)g_image)->e_type = 1);

    reset_environment();
    make_valid_image();
    if (expect_rejected("ET_EXEC non-zero load bias", sizeof(g_image),
                        MMU_PAGE_SIZE) < 0) return 1;

    REJECT_CASE("machine", ((Elf64_Ehdr*)g_image)->e_machine = 0);
    REJECT_CASE("ELF header size", ((Elf64_Ehdr*)g_image)->e_ehsize = 0);
    REJECT_CASE("program header size", ((Elf64_Ehdr*)g_image)->e_phentsize = 0);
    REJECT_CASE("program header offset", ((Elf64_Ehdr*)g_image)->e_phoff = UINT64_MAX);
    REJECT_CASE("no program headers", ((Elf64_Ehdr*)g_image)->e_phnum = 0);
    REJECT_CASE("too many program headers", ((Elf64_Ehdr*)g_image)->e_phnum = 65);

    REJECT_CASE("filesz exceeds memsz",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_filesz
                    = MMU_PAGE_SIZE + 1);
    REJECT_CASE("segment data bounds",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_offset
                    = UINT64_MAX);
    REJECT_CASE("write executable",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_flags
                    = PF_R | PF_W | PF_X);
    REJECT_CASE("unreadable segment",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_flags = PF_W);
    REJECT_CASE("non-power alignment",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_align = 3);
    REJECT_CASE("incongruent alignment",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_offset = 0x1008);
    REJECT_CASE("address overflow",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_vaddr
                    = UINT64_MAX - 0x7FF);
    REJECT_CASE("below image range",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_vaddr = 0);
    REJECT_CASE("reserved SHM range",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_vaddr
                    = USER_SHM_BASE);
    REJECT_CASE("above image limit",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_vaddr
                    = USER_IMAGE_LIMIT);
    REJECT_CASE("overlapping pages",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_vaddr
                    = USER_CODE_BASE);
    REJECT_CASE("non-executable entry", ((Elf64_Ehdr*)g_image)->e_entry
                    = USER_CODE_BASE + MMU_PAGE_SIZE);
    REJECT_CASE("no load segments",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_type = 0;
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_type = 0);

    reset_environment();
    make_valid_image();
    g_allocation_limit = 1;
    result = (ElfLoadResult){ .entry_point = 0xDEAD, .brk_base = 0xBEEF };
    if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != -1
        || g_allocations != 1 || g_frees != 1 || g_unmaps != 1
        || active_mapping_count() != 0
        || g_address_space.vm.areas.area_count != 0
        || result.entry_point != 0xDEAD || result.brk_base != 0xBEEF) {
        puts("elf_test: allocation rollback failed");
        return 1;
    }

    reset_environment();
    make_valid_image();
    g_map_fail_after = 1;
    result = (ElfLoadResult){ .entry_point = 0xDEAD, .brk_base = 0xBEEF };
    if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != -1
        || g_allocations != 2 || g_frees != 2 || g_unmaps != 1
        || active_mapping_count() != 0
        || g_address_space.vm.areas.area_count != 0
        || result.entry_point != 0xDEAD || result.brk_base != 0xBEEF) {
        puts("elf_test: map rollback failed");
        return 1;
    }

    reset_environment();
    make_valid_image();
    g_mappings[0] = (TestMapping){
        .vaddr = USER_CODE_BASE,
        .paddr = 0x12345000,
        .flags = PTE_USER_PRIVATE_RX,
        .active = 1,
    };
    result = (ElfLoadResult){ .entry_point = 0xDEAD, .brk_base = 0xBEEF };
    if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != -1
        || g_allocations != 1 || g_frees != 1 || g_unmaps != 0
        || active_mapping_count() != 1 || !g_mappings[0].active
        || g_address_space.vm.areas.area_count != 0
        || result.entry_point != 0xDEAD || result.brk_base != 0xBEEF) {
        puts("elf_test: existing mapping preservation failed");
        return 1;
    }

    // ET_DYN with p_vaddr=0 and load_bias=0 defaults to USER_ET_DYN_BASE.
    reset_environment();
    make_valid_image();
    {
        Elf64_Ehdr* dyn_hdr = (Elf64_Ehdr*)g_image;
        dyn_hdr->e_type = ET_DYN;
        dyn_hdr->e_entry = 0;
        Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + dyn_hdr->e_phoff);
        ph[0].p_vaddr = 0;
        ph[1].p_vaddr = MMU_PAGE_SIZE;
        result = (ElfLoadResult){ 0 };
        if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != 0
            || result.load_bias != USER_ET_DYN_BASE
            || result.entry_point != USER_ET_DYN_BASE
            || result.brk_base != USER_ET_DYN_BASE + 2 * MMU_PAGE_SIZE
            || active_mapping_count() != 2) {
            puts("elf_test: ET_DYN default load bias failed");
            return 1;
        }
        TestMapping* dyn_text = find_mapping(USER_ET_DYN_BASE);
        TestMapping* dyn_data = find_mapping(USER_ET_DYN_BASE + MMU_PAGE_SIZE);
        if (!dyn_text || !dyn_data
            || dyn_text->flags != PTE_USER_PRIVATE_RX
            || dyn_data->flags != PTE_USER_PRIVATE_RW) {
            puts("elf_test: ET_DYN W^X flags failed");
            return 1;
        }
    }

    // ET_DYN with explicit page-aligned load_bias and sub-page congruent data.
    reset_environment();
    make_valid_image();
    {
        Elf64_Ehdr* dyn_hdr = (Elf64_Ehdr*)g_image;
        dyn_hdr->e_type = ET_DYN;
        dyn_hdr->e_entry = 0;
        Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + dyn_hdr->e_phoff);
        ph[0].p_vaddr = 0;
        ph[1].p_offset = 0x2100;
        ph[1].p_vaddr = 0x1100;
        ph[1].p_filesz = 4;
        ph[1].p_memsz = 0x200;
        memset(&g_image[0x2000], 0, MMU_PAGE_SIZE);
        g_image[0x2100] = 0x55;
        g_image[0x2101] = 0x66;
        g_image[0x2102] = 0x77;
        g_image[0x2103] = 0x88;
        uintptr_t explicit_bias = 0x01000000ULL;
        result = (ElfLoadResult){ 0 };
        if (elf_load(&g_address_space, g_image, sizeof(g_image),
                     explicit_bias, &result) != 0
            || result.load_bias != explicit_bias
            || result.entry_point != explicit_bias
            || result.brk_base != explicit_bias + 2 * MMU_PAGE_SIZE) {
            puts("elf_test: ET_DYN explicit bias failed");
            return 1;
        }
        TestMapping* dyn_data = find_mapping(explicit_bias + MMU_PAGE_SIZE);
        if (!dyn_data
            || ((uint8_t*)dyn_data->paddr)[0x0FF] != 0
            || ((uint8_t*)dyn_data->paddr)[0x100] != 0x55
            || ((uint8_t*)dyn_data->paddr)[0x103] != 0x88
            || ((uint8_t*)dyn_data->paddr)[0x104] != 0) {
            puts("elf_test: ET_DYN sub-page data copy failed");
            return 1;
        }
    }

    // ET_DYN negative cases: unaligned bias and bias exceeding USER_IMAGE_LIMIT.
    reset_environment();
    make_valid_image();
    ((Elf64_Ehdr*)g_image)->e_type = ET_DYN;
    ((Elf64_Ehdr*)g_image)->e_entry = 0;
    ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[0].p_vaddr = 0;
    ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_vaddr = MMU_PAGE_SIZE;
    if (expect_rejected("ET_DYN unaligned bias", sizeof(g_image),
                        USER_CODE_BASE + 1) < 0) return 1;
    if (expect_rejected("ET_DYN above image limit", sizeof(g_image),
                        USER_IMAGE_LIMIT) < 0) return 1;
    if (expect_rejected("ET_DYN segment crossing image limit", sizeof(g_image),
                        USER_IMAGE_LIMIT - MMU_PAGE_SIZE) < 0) return 1;

    // Widened ET_DYN PIE ASLR window: verify legal biases from USER_CODE_BASE
    // through USER_IMAGE_LIMIT - image_size (all keeping heap guard < USER_SHM_BASE).
    {
        static const uintptr_t wide_biases[] = {
            USER_CODE_BASE,
            0x00100000ULL,
            0x01C34000ULL,
            USER_IMAGE_LIMIT - 2 * MMU_PAGE_SIZE,
        };
        for (size_t bi = 0; bi < sizeof(wide_biases) / sizeof(wide_biases[0]); bi++) {
            reset_environment();
            make_valid_image();
            Elf64_Ehdr* dyn_hdr = (Elf64_Ehdr*)g_image;
            dyn_hdr->e_type = ET_DYN;
            dyn_hdr->e_entry = 0;
            Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + dyn_hdr->e_phoff);
            ph[0].p_vaddr = 0;
            ph[1].p_vaddr = MMU_PAGE_SIZE;
            uintptr_t bias = wide_biases[bi];
            result = (ElfLoadResult){ 0 };
            if (elf_load(&g_address_space, g_image, sizeof(g_image),
                         bias, &result) != 0
                || result.load_bias != bias
                || result.entry_point != bias
                || result.brk_base != bias + 2 * MMU_PAGE_SIZE
                || result.brk_base + USER_DEFAULT_BRK_RESERVE + USER_PAGE_SIZE
                       > USER_SHM_BASE
                || active_mapping_count() != 2) {
                puts("elf_test: widened PIE ASLR load bias failed");
                return 1;
            }
            const VmArea* guard = vm_area_find(
                &g_address_space.vm.areas,
                result.brk_base + USER_DEFAULT_BRK_RESERVE);
            if (!guard || guard->kind != VM_AREA_GUARD
                || guard->owner_id != VM_OWNER_HEAP_GUARD) {
                puts("elf_test: widened PIE ASLR heap guard missing");
                return 1;
            }
        }
    }

    // Single-segment text-only ET_EXEC (zero .data/.bss) loads cleanly with W^X.
    reset_environment();
    make_valid_image();
    {
        Elf64_Ehdr* hdr = (Elf64_Ehdr*)g_image;
        hdr->e_phnum = 1;
        Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + hdr->e_phoff);
        ph[0].p_filesz = 0x64;
        ph[0].p_memsz = 0x64;
        result = (ElfLoadResult){ 0 };
        if (elf_load(&g_address_space, g_image, 2 * MMU_PAGE_SIZE, 0,
                     &result) != 0
            || result.entry_point != USER_CODE_BASE
            || result.brk_base != USER_CODE_BASE + MMU_PAGE_SIZE
            || active_mapping_count() != 1
            || g_address_space.vm.areas.area_count != 2) {
            puts("elf_test: text-only single-segment ET_EXEC failed");
            return 1;
        }
        TestMapping* text_only = find_mapping(USER_CODE_BASE);
        if (!text_only || text_only->flags != PTE_USER_PRIVATE_RX) {
            puts("elf_test: text-only mapping flags failed");
            return 1;
        }
    }

    // EMP-04 regression: misaligned empty PT_LOAD must stay strictly rejected.
    REJECT_CASE("misaligned empty PT_LOAD",
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_offset = 0xb0;
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_vaddr = 0;
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_filesz = 0;
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_memsz = 0;
                ((Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr)))[1].p_align = MMU_PAGE_SIZE);

    // Pure-.bss RW segment (p_filesz == 0, congruent p_offset) stays demand-zero.
    reset_environment();
    make_valid_image();
    {
        Elf64_Phdr* ph = (Elf64_Phdr*)(g_image + sizeof(Elf64_Ehdr));
        ph[1].p_offset = 0x1000;
        ph[1].p_vaddr = USER_CODE_BASE + MMU_PAGE_SIZE;
        ph[1].p_filesz = 0;
        ph[1].p_memsz = 0x18;
        result = (ElfLoadResult){ 0 };
        if (elf_load(&g_address_space, g_image, sizeof(g_image), 0, &result) != 0
            || result.brk_base != USER_CODE_BASE + 2 * MMU_PAGE_SIZE
            || active_mapping_count() != 1
            || g_address_space.vm.areas.area_count != 3) {
            puts("elf_test: pure-.bss RW segment failed");
            return 1;
        }
        const VmArea* bss_area = vm_area_find(
            &g_address_space.vm.areas, USER_CODE_BASE + MMU_PAGE_SIZE);
        if (!bss_area || bss_area->kind != VM_AREA_IMAGE
            || bss_area->prot != (VM_PROT_READ | VM_PROT_WRITE)) {
            puts("elf_test: pure-.bss RW VMA failed");
            return 1;
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--expect-two-page-text-only") == 0) {
            if (i + 1 >= argc) {
                puts("elf_test: missing path after --expect-two-page-text-only");
                return 1;
            }
            if (validate_real_elf_file(argv[++i], 1) < 0) return 1;
        } else {
            if (validate_real_elf_file(argv[i], 0) < 0) return 1;
        }
    }

    puts("elf_test: PASS");
    return 0;
}
