#include "kernel_address.h"

extern char __image_phys_base[];

// Linked Image pointers have a distinct physical load contract.
uintptr_t kernel_image_to_physical(const void* image_pointer) {
    uintptr_t base;
    __asm__ volatile("ldr %0, =__image_phys_base" : "=r"(base));
    return (uintptr_t)image_pointer - KERNEL_IMAGE_BASE + base;
}
