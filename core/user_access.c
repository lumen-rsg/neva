//
// Safe userspace memory access implementation for Neva Microkernel.
//

#include "physical_access.h"
#include "user_access.h"
#include "fault_access.h"
#include "thread.h"
#include "vm_fault.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
extern void* memcpy(void* dest, const void* src, size_t n);
#endif

static int user_range_valid(uintptr_t address, size_t size) {
    if (size == 0) return 1;
    if (address > MMU_USER_VA_TOP) return 0;

    uintptr_t last = address + size - 1;
    if (last < address || last > MMU_USER_VA_TOP) return 0;
    return 1;
}

static size_t page_chunk_size(uintptr_t address, size_t remaining) {
    size_t page_remaining = MMU_PAGE_SIZE - (address & (MMU_PAGE_SIZE - 1));
    return (remaining < page_remaining) ? remaining : page_remaining;
}

int user_range_accessible(AddressSpace* as, uintptr_t address, size_t size,
                          int write_access) {
    if (!as || !user_range_valid(address, size)) return 0;
    if (vm_user_range_prepare(as, address, size, write_access)
        != NEVA_STATUS_OK) {
        return 0;
    }

    size_t checked = 0;
    while (checked < size) {
        uintptr_t current = address + checked;
        uintptr_t paddr;
        if (mmu_translate_user(as, current, write_access, &paddr) < 0) return 0;
        checked += page_chunk_size(current, size - checked);
    }
    return 1;
}

int copy_from_user(AddressSpace* as, void* kernel_dst, uintptr_t user_src,
                   size_t size) {
    if (size == 0) return 0;
    if (!kernel_dst || !as || !user_range_valid(user_src, size)) return -1;
    if (size <= page_chunk_size(user_src, size)) {
        uintptr_t paddr;
        if (mmu_translate_user(as, user_src, 0, &paddr) == 0) {
            return fault_access_copy(
                kernel_dst, physical_to_kernel(paddr), size) < 0 ? -1 : 0;
        }
    }
    if (vm_user_range_prepare(as, user_src, size, 0) != NEVA_STATUS_OK) {
        return -1;
    }

    uint8_t* dst = (uint8_t*)kernel_dst;
    size_t copied = 0;
    while (copied < size) {
        uintptr_t current = user_src + copied;
        uintptr_t paddr;
        if (mmu_translate_user(as, current, 0, &paddr) < 0) return -1;

        size_t chunk = page_chunk_size(current, size - copied);
        const uint8_t* src = physical_to_kernel(paddr);
        if (fault_access_copy(&dst[copied], src, chunk) < 0) return -1;
        copied += chunk;
    }
    return 0;
}

int copy_to_user(AddressSpace* as, uintptr_t user_dst, const void* kernel_src,
                 size_t size) {
    if (size == 0) return 0;
    if (!kernel_src || !as || !user_range_valid(user_dst, size)) return -1;
    if (size <= page_chunk_size(user_dst, size)) {
        uintptr_t paddr;
        if (mmu_translate_user(as, user_dst, 1, &paddr) == 0) {
            return fault_access_copy(
                physical_to_kernel(paddr), kernel_src, size) < 0 ? -1 : 0;
        }
    }
    if (vm_user_range_prepare(as, user_dst, size, 1) != NEVA_STATUS_OK) {
        return -1;
    }

    const uint8_t* src = (const uint8_t*)kernel_src;
    size_t copied = 0;
    while (copied < size) {
        uintptr_t current = user_dst + copied;
        uintptr_t paddr;
        if (mmu_translate_user(as, current, 1, &paddr) < 0) return -1;

        size_t chunk = page_chunk_size(current, size - copied);
        uint8_t* dst = physical_to_kernel(paddr);
        if (fault_access_copy(dst, &src[copied], chunk) < 0) return -1;
        copied += chunk;
    }
    return 0;
}

int copy_string_from_user(AddressSpace* as, char* kernel_dst, size_t dst_size,
                          uintptr_t user_src) {
    if (!kernel_dst || dst_size == 0) return -1;
    kernel_dst[0] = '\0';
    if (!as || user_src > MMU_USER_VA_TOP) return -1;
    size_t readable = vm_user_accessible_prefix(
        as, user_src, dst_size, 0);
    if (readable == 0
        || vm_user_range_prepare(as, user_src, readable, 0)
            != NEVA_STATUS_OK) {
        return -1;
    }

    size_t copied = 0;
    while (copied < readable) {
        uintptr_t current = user_src + copied;
        if (current < user_src || current > MMU_USER_VA_TOP) {
            kernel_dst[copied] = '\0';
            return -1;
        }

        uintptr_t paddr;
        if (mmu_translate_user(as, current, 0, &paddr) < 0) {
            kernel_dst[copied] = '\0';
            return -1;
        }

        const uint8_t* page_src = physical_to_kernel(paddr);
        size_t chunk = page_chunk_size(current, readable - copied);
        for (size_t i = 0; i < chunk; i++) {
            uint8_t byte;
            if (fault_access_load_u8(&page_src[i], &byte) < 0) {
                kernel_dst[copied + i] = '\0';
                return -1;
            }
            char value = (char)byte;
            kernel_dst[copied + i] = value;
            if (value == '\0') return (int)(copied + i);
        }
        copied += chunk;
    }

    kernel_dst[readable < dst_size ? readable : dst_size - 1] = '\0';
    return -1;
}

int copy_from_rpc(const NevaMessage* msg, void* kernel_dst, uintptr_t source,
                  size_t size) {
    if (!msg || (size > 0 && !kernel_dst)) return -1;
    if (msg->caller) {
        return copy_from_user(msg->caller->address_space, kernel_dst, source, size);
    }

    const uint8_t* src = (const uint8_t*)source;
    if (size > 0 && !src) return -1;
    if (size > 0) memcpy(kernel_dst, src, size);
    return 0;
}

int copy_to_rpc(const NevaMessage* msg, uintptr_t destination,
                const void* kernel_src, size_t size) {
    if (!msg || (size > 0 && !kernel_src)) return -1;
    if (msg->caller) {
        return copy_to_user(msg->caller->address_space, destination, kernel_src, size);
    }

    uint8_t* dst = (uint8_t*)destination;
    const uint8_t* src = (const uint8_t*)kernel_src;
    if (size > 0 && !dst) return -1;
    if (size > 0) memcpy(dst, src, size);
    return 0;
}

int copy_string_from_rpc(const NevaMessage* msg, char* kernel_dst,
                         size_t dst_size, uintptr_t source) {
    if (!msg || !kernel_dst || dst_size == 0) return -1;
    if (msg->caller) {
        return copy_string_from_user(msg->caller->address_space, kernel_dst,
                                     dst_size, source);
    }

    const char* src = (const char*)source;
    kernel_dst[0] = '\0';
    if (!src) return -1;
    for (size_t i = 0; i < dst_size - 1; i++) {
        kernel_dst[i] = src[i];
        if (src[i] == '\0') return (int)i;
    }
    kernel_dst[dst_size - 1] = '\0';
    return -1;
}

int rpc_range_accessible(const NevaMessage* msg, uintptr_t address,
                         size_t size, int write_access) {
    if (!msg) return 0;
    if (msg->caller) {
        return user_range_accessible(msg->caller->address_space, address,
                                     size, write_access);
    }
    if (size == 0) return 1;
    return address != 0 && address + size - 1 >= address;
}
