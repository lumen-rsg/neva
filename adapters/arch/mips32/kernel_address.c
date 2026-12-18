#include "kernel_address.h"

extern char __image_phys_base[];

uintptr_t kernel_image_to_physical(const void* image_pointer) {
    return (uintptr_t)image_pointer - KERNEL_IMAGE_BASE
        + (uintptr_t)__image_phys_base;
}
