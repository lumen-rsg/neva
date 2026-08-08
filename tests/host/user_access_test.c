#include "mmu.h"
#include "thread.h"
#include "user_access.h"

#include <stdint.h>
#include <stdio.h>

#define TEST_PAGE_0 0x0000000000010000ULL
#define TEST_PAGE_1 (TEST_PAGE_0 + MMU_PAGE_SIZE)
#define TEST_PAGE_2 (TEST_PAGE_1 + MMU_PAGE_SIZE)

static uint8_t g_page_0[MMU_PAGE_SIZE];
static uint8_t g_page_1[MMU_PAGE_SIZE];
static uint8_t g_page_2[MMU_PAGE_SIZE];
static int g_page_1_writable = 1;
static int g_page_2_mapped = 1;

int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr) {
    if (!as || !out_paddr) return -1;

    uintptr_t page = vaddr & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    uintptr_t offset = vaddr & (MMU_PAGE_SIZE - 1);
    if (page == TEST_PAGE_0) {
        *out_paddr = (uintptr_t)&g_page_0[offset];
        return 0;
    }
    if (page == TEST_PAGE_1) {
        if (write_access && !g_page_1_writable) return -1;
        *out_paddr = (uintptr_t)&g_page_1[offset];
        return 0;
    }
    if (page == TEST_PAGE_2 && g_page_2_mapped) {
        *out_paddr = (uintptr_t)&g_page_2[offset];
        return 0;
    }
    return -1;
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

int main(void) {
    AddressSpace as = { 0 };
    int failed = 0;

    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) {
        g_page_0[i] = (uint8_t)(i & 0xFF);
        g_page_1[i] = (uint8_t)((i + 17) & 0xFF);
        g_page_2[i] = 0xA5;
    }

    uint8_t copied[32] = { 0 };
    failed += expect(copy_from_user(&as, copied, TEST_PAGE_1 - 8, sizeof(copied)) == 0,
                     "cross-page read succeeds");
    for (size_t i = 0; i < 8; i++) {
        failed += expect(copied[i] == g_page_0[MMU_PAGE_SIZE - 8 + i],
                         "cross-page read first page content");
    }
    for (size_t i = 8; i < sizeof(copied); i++) {
        failed += expect(copied[i] == g_page_1[i - 8],
                         "cross-page read second page content");
    }

    uint8_t source[32];
    for (size_t i = 0; i < sizeof(source); i++) source[i] = (uint8_t)(0x80 + i);
    failed += expect(copy_to_user(&as, TEST_PAGE_1 - 8, source, sizeof(source)) == 0,
                     "cross-page write succeeds");
    for (size_t i = 0; i < 8; i++) {
        failed += expect(g_page_0[MMU_PAGE_SIZE - 8 + i] == source[i],
                         "cross-page write first page content");
    }
    for (size_t i = 8; i < sizeof(source); i++) {
        failed += expect(g_page_1[i - 8] == source[i],
                         "cross-page write second page content");
    }

    g_page_1_writable = 0;
    failed += expect(user_range_accessible(&as, TEST_PAGE_1 - 1, 2, 0) == 1,
                     "read-only range permits reads");
    failed += expect(user_range_accessible(&as, TEST_PAGE_1 - 1, 2, 1) == 0,
                     "read-only range rejects write validation");
    g_page_0[MMU_PAGE_SIZE - 1] = 0x33;
    failed += expect(copy_to_user(&as, TEST_PAGE_1 - 1, source, 2) == -1,
                     "read-only second page rejects write");
    failed += expect(g_page_0[MMU_PAGE_SIZE - 1] == 0x33,
                     "rejected write does not modify first page");
    g_page_1_writable = 1;

    g_page_2_mapped = 0;
    g_page_1[MMU_PAGE_SIZE - 1] = 0x44;
    failed += expect(copy_to_user(&as, TEST_PAGE_2 - 1, source, 2) == -1,
                     "unmapped second page rejects write");
    failed += expect(g_page_1[MMU_PAGE_SIZE - 1] == 0x44,
                     "unmapped range does not partially write");
    g_page_2_mapped = 1;

    failed += expect(copy_from_user(&as, copied, UINTPTR_MAX - 3, 8) == -1,
                     "overflowing range rejected");
    failed += expect(copy_from_user(&as, copied, MMU_KERNEL_VA_BASE, 1) == -1,
                     "kernel range rejected");

    g_page_0[MMU_PAGE_SIZE - 2] = 'o';
    g_page_0[MMU_PAGE_SIZE - 1] = 'k';
    g_page_1[0] = '\0';
    char string[8];
    failed += expect(copy_string_from_user(&as, string, sizeof(string), TEST_PAGE_1 - 2) == 2,
                     "cross-page string succeeds");
    failed += expect(string[0] == 'o' && string[1] == 'k' && string[2] == '\0',
                     "cross-page string content");

    for (size_t i = 0; i < sizeof(string); i++) g_page_1[i] = 'x';
    failed += expect(copy_string_from_user(&as, string, sizeof(string), TEST_PAGE_1) == -1,
                     "unterminated string rejected");
    failed += expect(string[sizeof(string) - 1] == '\0',
                     "rejected string remains terminated");

    g_page_2_mapped = 0;
    g_page_1[MMU_PAGE_SIZE - 1] = 'z';
    failed += expect(copy_string_from_user(&as, string, sizeof(string), TEST_PAGE_2 - 1) == -1,
                     "string crossing into unmapped page rejected");
    failed += expect(string[0] == 'z' && string[1] == '\0',
                     "partially copied invalid string remains terminated");

    NevaThread caller = { .address_space = &as };
    NevaMessage user_rpc = { .caller = &caller };
    NevaMessage kernel_rpc = { .caller = NULL };
    g_page_2_mapped = 1;
    g_page_1[0] = 'r';
    g_page_1[1] = 'p';
    g_page_1[2] = 'c';
    g_page_1[3] = '\0';
    failed += expect(copy_string_from_rpc(&user_rpc, string, sizeof(string),
                                          TEST_PAGE_1) == 3,
                     "RPC caller context copies user string");
    failed += expect(string[0] == 'r' && string[1] == 'p' && string[2] == 'c',
                     "RPC user string content");

    const char kernel_string[] = "kernel";
    failed += expect(copy_string_from_rpc(&kernel_rpc, string, sizeof(string),
                                          (uintptr_t)kernel_string) == 6,
                     "kernel RPC string uses trusted pointer");

    g_page_1_writable = 0;
    failed += expect(copy_to_rpc(&user_rpc, TEST_PAGE_1, source, sizeof(source)) == -1,
                     "RPC output rejects read-only user range");
    failed += expect(rpc_range_accessible(&user_rpc, TEST_PAGE_1,
                                          sizeof(source), 1) == 0,
                     "RPC range validation rejects read-only output");
    g_page_1_writable = 1;

    if (failed != 0) return 1;
    printf("user_access_test: PASS\n");
    return 0;
}
