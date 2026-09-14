#include "physical_access.h"
#include "kernel_address.h"
#include <stddef.h>

static uintptr_t g_offset;

void physical_access_init(uintptr_t offset) {
    g_offset = offset;
}

void* physical_to_kernel(uintptr_t physical) {
    return physical ? (void*)(physical + g_offset) : NULL;
}

uintptr_t kernel_to_physical(const void* pointer) {
    return pointer ? (uintptr_t)pointer - g_offset : 0;
}

static uintptr_t g_mmio_offset;

void mmio_access_init(uintptr_t offset) {
    g_mmio_offset = offset;
}

void* mmio_to_kernel(uintptr_t physical) {
    return (void*)(physical + g_mmio_offset);
}
