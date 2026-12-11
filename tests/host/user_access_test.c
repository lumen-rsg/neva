#include "block.h"
#include "physical_access.h"
#include "block_user_access.h"
#include "mmu.h"
#include "thread.h"
#include "user_access.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_PAGE_0 0x0000000000010000ULL
#define TEST_PAGE_1 (TEST_PAGE_0 + MMU_PAGE_SIZE)
#define TEST_PAGE_2 (TEST_PAGE_1 + MMU_PAGE_SIZE)

static uint8_t g_page_0[MMU_PAGE_SIZE];
static uint8_t g_page_1[MMU_PAGE_SIZE];
static uint8_t g_page_2[MMU_PAGE_SIZE];
static int g_page_1_writable = 1;
static int g_page_2_mapped = 1;
static int g_block_calls;
static int g_block_caller_cleared;
static int g_block_uses_bounce;
static uintptr_t g_block_original_buffer;
static uint8_t g_block_write_first;
static uint8_t g_block_write_last;

int fault_access_load_u8(const uint8_t* source, uint8_t* value) {
    if (!source || !value) return -1;
    *value = *source;
    return 0;
}

int fault_access_store_u8(uint8_t* destination, uint8_t value) {
    if (!destination) return -1;
    *destination = value;
    return 0;
}

int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    if (!destination || !source) return -1;
    memcpy(destination, source, size);
    return 0;
}

void* kmalloc(size_t size) {
    return malloc(size);
}

void kfree(void* ptr) {
    free(ptr);
}

static uint64_t mock_block_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;
    g_block_calls++;
    g_block_caller_cleared = msg->caller == NULL;
    g_block_uses_bounce = (uintptr_t)msg->arg1 != g_block_original_buffer;

    size_t byte_count = (size_t)msg->arg2 * BLOCK_SIZE;
    uint8_t* buffer = (uint8_t*)(uintptr_t)msg->arg1;
    if (msg->method == BLOCK_RPC_READ) {
        for (size_t i = 0; i < byte_count; i++) {
            buffer[i] = (uint8_t)(0x40U + (i & 0x3FU));
        }
    } else if (msg->method == BLOCK_RPC_WRITE && byte_count > 0) {
        g_block_write_first = buffer[0];
        g_block_write_last = buffer[byte_count - 1];
    }
    return msg->arg2;
}

int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr) {
    if (!as || !out_paddr) return -1;

    uintptr_t page = vaddr & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    uintptr_t offset = vaddr & (MMU_PAGE_SIZE - 1);
    if (page == TEST_PAGE_0) {
        *out_paddr = (uintptr_t)&g_page_0[offset] - 0x10000000UL;
        return 0;
    }
    if (page == TEST_PAGE_1) {
        if (write_access && !g_page_1_writable) return -1;
        *out_paddr = (uintptr_t)&g_page_1[offset] - 0x10000000UL;
        return 0;
    }
    if (page == TEST_PAGE_2 && g_page_2_mapped) {
        *out_paddr = (uintptr_t)&g_page_2[offset] - 0x10000000UL;
        return 0;
    }
    return -1;
}

NevaStatus vm_user_range_prepare(AddressSpace* as, uintptr_t address,
                                 size_t size, int write_access) {
    if (!as) return NEVA_STATUS_INVALID_ARGUMENT;
    size_t checked = 0;
    while (checked < size) {
        uintptr_t current = address + checked;
        if (current < address) return NEVA_STATUS_FAULT;
        uintptr_t translated = 0;
        if (mmu_translate_user(as, current, write_access, &translated) < 0) {
            return NEVA_STATUS_FAULT;
        }
        size_t remaining = MMU_PAGE_SIZE
            - (current & (MMU_PAGE_SIZE - 1));
        checked += remaining < size - checked ? remaining : size - checked;
    }
    return NEVA_STATUS_OK;
}

size_t vm_user_accessible_prefix(AddressSpace* as, uintptr_t address,
                                 size_t maximum, int write_access) {
    size_t checked = 0;
    while (checked < maximum) {
        uintptr_t translated = 0;
        if (mmu_translate_user(as, address + checked, write_access,
                               &translated) < 0) {
            break;
        }
        checked++;
    }
    return checked;
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

int main(void) {
    physical_access_init(0x10000000UL);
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
    // A terminator in the final destination byte is a valid exact fit.
    char exact[3];
    g_page_0[0] = 'a';
    g_page_0[1] = 'b';
    g_page_0[2] = 0;
    failed += expect(copy_string_from_user(&as, exact, sizeof(exact), TEST_PAGE_0) == 2,
                     "exact-fit string includes final terminator");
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

    NevaObject block = { 0 };
    uintptr_t block_buffer = TEST_PAGE_1 - (BLOCK_SIZE / 2);
    for (size_t i = 0; i < BLOCK_SIZE / 2; i++) {
        g_page_0[MMU_PAGE_SIZE - (BLOCK_SIZE / 2) + i] = (uint8_t)(i & 0xFF);
        g_page_1[i] = (uint8_t)((i + 1) & 0xFF);
    }

    g_block_calls = 0;
    g_block_original_buffer = block_buffer;
    NevaMessage block_write = {
        .method = BLOCK_RPC_WRITE,
        .arg0 = 7,
        .arg1 = block_buffer,
        .arg2 = 1,
        .caller = &caller,
    };
    failed += expect(block_dispatch_with_user_copy(&block, &block_write,
                                                    mock_block_rpc) == 1,
                     "block write RPC succeeds");
    failed += expect(g_block_calls == 1 && g_block_caller_cleared
                          && g_block_uses_bounce,
                     "block write RPC replaces EL0 pointer");
    failed += expect(g_block_write_first == 0 && g_block_write_last == 0,
                     "block write bounce preserves cross-page content");

    for (size_t i = 0; i < BLOCK_SIZE / 2; i++) {
        g_page_0[MMU_PAGE_SIZE - (BLOCK_SIZE / 2) + i] = 0;
        g_page_1[i] = 0;
    }
    g_block_calls = 0;
    NevaMessage block_read = block_write;
    block_read.method = BLOCK_RPC_READ;
    failed += expect(block_dispatch_with_user_copy(&block, &block_read,
                                                    mock_block_rpc) == 1,
                     "block read RPC succeeds");
    failed += expect(g_block_calls == 1 && g_block_caller_cleared
                          && g_block_uses_bounce,
                     "block read RPC replaces EL0 pointer");
    failed += expect(g_page_0[MMU_PAGE_SIZE - (BLOCK_SIZE / 2)] == 0x40
                          && g_page_1[(BLOCK_SIZE / 2) - 1] == 0x7F,
                     "block read bounce copies cross-page output");

    g_page_1_writable = 0;
    g_block_calls = 0;
    block_read.arg1 = TEST_PAGE_1;
    failed += expect(block_dispatch_with_user_copy(&block, &block_read,
                                                    mock_block_rpc) == (uint64_t)-1,
                     "block read rejects read-only output");
    failed += expect(g_block_calls == 0,
                     "invalid block read does not reach device");
    g_page_1_writable = 1;

    g_page_2_mapped = 0;
    g_block_calls = 0;
    block_write.arg1 = TEST_PAGE_2 - (BLOCK_SIZE / 2);
    failed += expect(block_dispatch_with_user_copy(&block, &block_write,
                                                    mock_block_rpc) == (uint64_t)-1,
                     "block write rejects cross-page unmapped input");
    failed += expect(g_block_calls == 0,
                     "invalid block write does not reach device");
    g_page_2_mapped = 1;

    g_block_calls = 0;
    block_write.arg1 = MMU_KERNEL_VA_BASE;
    failed += expect(block_dispatch_with_user_copy(&block, &block_write,
                                                    mock_block_rpc) == (uint64_t)-1,
                     "block write rejects kernel input address");
    failed += expect(g_block_calls == 0,
                     "kernel-address block RPC does not reach device");

    g_block_calls = 0;
    block_write.arg1 = block_buffer;
    block_write.arg2 = BLOCK_RPC_MAX_SECTORS + 1;
    failed += expect(block_dispatch_with_user_copy(&block, &block_write,
                                                    mock_block_rpc) == (uint64_t)-1,
                     "oversized block RPC rejected");
    failed += expect(g_block_calls == 0,
                     "oversized block RPC does not reach device");

    g_block_calls = 0;
    block_write.arg2 = 1;
    block_write.arg0 = (uint64_t)UINT32_MAX + 1;
    failed += expect(block_dispatch_with_user_copy(&block, &block_write,
                                                    mock_block_rpc) == (uint64_t)-1,
                     "wide block sector rejected instead of truncated");
    failed += expect(g_block_calls == 0,
                     "wide block sector does not reach device");

    uint8_t kernel_block[BLOCK_SIZE] = { 0 };
    NevaMessage kernel_block_write = {
        .method = BLOCK_RPC_WRITE,
        .arg0 = 0,
        .arg1 = (uintptr_t)kernel_block,
        .arg2 = 1,
        .caller = NULL,
    };
    g_block_calls = 0;
    g_block_original_buffer = (uintptr_t)kernel_block;
    failed += expect(block_dispatch_with_user_copy(&block, &kernel_block_write,
                                                    mock_block_rpc) == 1,
                     "kernel block RPC remains trusted");
    failed += expect(g_block_calls == 1 && !g_block_uses_bounce,
                     "kernel block RPC pointer passes through");

    if (failed != 0) return 1;
    printf("user_access_test: PASS\n");
    return 0;
}
