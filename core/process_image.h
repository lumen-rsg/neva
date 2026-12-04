#pragma once

#include "mmu.h"
#include "vm.h"

#include <stddef.h>
#include <stdint.h>

// Publish a VMA reservation into an address space under its VM lock.
int process_publish_area(AddressSpace* as, const VmAreaSpec* spec);

// Populate stack, trampolines, and argv in a fresh address space. The caller
// owns the address space and tears it down if construction fails.
int process_setup_user_address_space(AddressSpace* as, const char* argv_buf,
                                     size_t argv_len, int* out_argc);
int process_setup_user_address_space_vector(AddressSpace* as,
                                            const uint8_t* argument_bytes,
                                            size_t argument_length,
                                            uint16_t argument_count,
                                            int* out_argc);
// Copy an opaque, read-only OS-personality handoff page into a replacement
// image. Neva validates only the bounded memory contract; Silt owns its format.
int process_copy_exec_info(AddressSpace* destination, AddressSpace* source,
                           uintptr_t user_source, size_t length);
// Reconstruct immutable startup-capability metadata across fork/exec.
int process_copy_startup_info(AddressSpace* destination,
                              AddressSpace* source,
                              uint32_t process_id,
                              int required);

struct NevaThread;
NevaStatus process_construct_capability(const void* image, size_t image_size,
                                        const uint8_t* argument_bytes,
                                        size_t argument_length,
                                        uint16_t argument_count,
                                        struct NevaThread* creator,
                                        struct NevaThread** output);
NevaStatus process_publish_capability(struct NevaThread* thread,
                                      int start_suspended);
void process_destroy_unpublished(struct NevaThread* thread);
