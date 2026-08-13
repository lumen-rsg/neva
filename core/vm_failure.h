#pragma once

#include <stdint.h>

typedef enum {
    VM_FAILURE_METADATA = 1,
    VM_FAILURE_DATA_PAGE,
    VM_FAILURE_PAGE_TABLE,
    VM_FAILURE_FRAME_REFERENCE,
    VM_FAILURE_RESOURCE,
} VmFailureKind;

#define SYSTEM_RPC_VM_FAILURE_ARM   0xF100U
#define SYSTEM_RPC_VM_FAILURE_STATE 0xF101U
#define SYSTEM_RPC_VM_PAGE_STATE    0xF102U

#ifdef NEVA_VM_FAILURE_TEST
int vm_failure_test_arm(uint32_t pid, VmFailureKind kind,
                        uint32_t fail_on_match);
uint32_t vm_failure_test_remaining(uint32_t pid);
int vm_failure_test_should_fail(VmFailureKind kind);
#else
static inline int vm_failure_test_should_fail(VmFailureKind kind) {
    (void)kind;
    return 0;
}
#endif
