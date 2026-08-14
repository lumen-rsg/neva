#pragma once

#include "mmu.h"

#include <stddef.h>
#include <stdint.h>

// Populate stack, trampolines, and argv in a fresh address space. The caller
// owns the address space and tears it down if construction fails.
int process_setup_user_address_space(AddressSpace* as, const char* argv_buf,
                                     size_t argv_len, int* out_argc);
int process_setup_user_address_space_vector(AddressSpace* as,
                                            const uint8_t* argument_bytes,
                                            size_t argument_length,
                                            uint16_t argument_count,
                                            int* out_argc);
// Reconstruct immutable startup-capability metadata across fork/exec. A
// sandboxed process requires this page; legacy processes may have none.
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

// Read a complete executable image from the registered kernel VFS objects.
uint64_t vfs_open_executable(const char* name, void** out_buf, uint32_t* out_size);
