#include "kernel_address.h"

// The full-kernel QEMU linker fixes its physical Image base. Board boot binding
// will supply its own load contract; this is not an arbitrary pointer converter.
uintptr_t kernel_image_to_physical(const void* image_pointer) {
    return (uintptr_t)image_pointer - KERNEL_IMAGE_BASE + 0x40000000UL;
}
