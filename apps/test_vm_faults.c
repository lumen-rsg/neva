//
// Verify permanent VM reservations and both low/high boundaries fault at EL0.
//

#include "libneva.h"

#define QUIESCE_ROUNDS 128
#define YIELDS_PER_ROUND 32
#define STABLE_ROUNDS 4

typedef enum {
    PROBE_STACK_GUARD = 1,
    PROBE_HEAP_GUARD,
    PROBE_KERNEL_DATA,
    PROBE_RAM_DATA,
    PROBE_MMIO_DATA,
    PROBE_KERNEL_EXEC,
    PROBE_RAM_EXEC,
    PROBE_MMIO_EXEC,
    PROBE_HIGH_IMAGE_DATA,
    PROBE_HIGH_RAM_DATA,
    PROBE_HIGH_MMIO_DATA,
    PROBE_HIGH_IMAGE_EXEC,
    PROBE_HIGH_RAM_EXEC,
    PROBE_HIGH_MMIO_EXEC,
    PROBE_HIGH_IMAGE_WRITE,
    PROBE_HIGH_ALIAS_WRITE,
} FaultProbe;

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static int read_stable_memory_info(uint64_t stable[4]) {
    uint64_t previous[4] = { 0, 0, 0, 0 };
    uint64_t current[4] = { 0, 0, 0, 0 };
    if (read_memory_info(previous) < 0) return -1;

    int stable_rounds = 0;
    for (int round = 0; round < QUIESCE_ROUNDS; round++) {
        for (int i = 0; i < YIELDS_PER_ROUND; i++) sys_yield();
        if (read_memory_info(current) < 0) return -1;
        if (current[0] == previous[0] && current[2] == previous[2]) {
            stable_rounds++;
        } else {
            stable_rounds = 0;
        }
        for (int i = 0; i < 4; i++) previous[i] = current[i];
        if (stable_rounds == STABLE_ROUNDS) {
            for (int i = 0; i < 4; i++) stable[i] = current[i];
            return 0;
        }
    }
    return -1;
}

static void run_fault_probe(FaultProbe probe, uintptr_t heap_guard) {
    uintptr_t address;
    uint32_t value;
    switch (probe) {
        case PROBE_STACK_GUARD:
            address = USER_STACK_GUARD_BASE;
            __asm__ volatile("str wzr, [%0]" : : "r"(address) : "memory");
            break;
        case PROBE_HEAP_GUARD:
            address = heap_guard;
            __asm__ volatile("str wzr, [%0]" : : "r"(address) : "memory");
            break;
        case PROBE_HIGH_IMAGE_DATA:
        case PROBE_HIGH_RAM_DATA:
        case PROBE_HIGH_MMIO_DATA:
            address = probe == PROBE_HIGH_IMAGE_DATA ? 0xffff800000010000UL
                : probe == PROBE_HIGH_RAM_DATA ? 0xffff000044000000UL : 0xffff900009000000UL;
            __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
            break;
        case PROBE_HIGH_IMAGE_EXEC:
        case PROBE_HIGH_RAM_EXEC:
        case PROBE_HIGH_MMIO_EXEC:
            address = probe == PROBE_HIGH_IMAGE_EXEC ? 0xffff800000010000UL
                : probe == PROBE_HIGH_RAM_EXEC ? 0xffff000044000000UL : 0xffff900009000000UL;
            __asm__ volatile("blr %0" : : "r"(address) : "memory", "x30");
            break;
        case PROBE_HIGH_IMAGE_WRITE:
        case PROBE_HIGH_ALIAS_WRITE:
            address = probe == PROBE_HIGH_IMAGE_WRITE ? 0xffff800000010000UL : 0xffff000040010000UL;
            __asm__ volatile("str wzr, [%0]" : : "r"(address) : "memory");
            break;
        case PROBE_KERNEL_DATA:
            address = 0x40000000ULL;
            __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
            break;
        case PROBE_RAM_DATA:
            address = 0x44000000ULL;
            __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
            break;
        case PROBE_MMIO_DATA:
            address = 0x09000000ULL;
            __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
            break;
        case PROBE_KERNEL_EXEC:
            address = 0x40000000ULL;
            __asm__ volatile("blr %0" : : "r"(address) : "memory", "x30");
            break;
        case PROBE_RAM_EXEC:
            address = 0x44000000ULL;
            __asm__ volatile("blr %0" : : "r"(address) : "memory", "x30");
            break;
        case PROBE_MMIO_EXEC:
            address = 0x09000000ULL;
            __asm__ volatile("blr %0" : : "r"(address) : "memory", "x30");
            break;
    }
    (void)value;
    sys_exit(99);
}

static int expect_fault(FaultProbe probe, uintptr_t heap_guard) {
    int64_t child = sys_fork();
    if (child == 0) run_fault_probe(probe, heap_guard);
    return child > 0 && sys_wait((uint32_t)child) == 128 + SIGSEGV ? 0 : -1;
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) {
        neva_println("VM_FAULT_TEST: FAIL warmup");
        sys_exit(1);
    }

    uintptr_t initial_brk = (uintptr_t)sys_sbrk(0);
    uintptr_t heap_guard = initial_brk + USER_DEFAULT_BRK_RESERVE;
    if (initial_brk == UINTPTR_MAX
        || sys_sbrk((intptr_t)USER_DEFAULT_BRK_RESERVE + 1)
            != (void*)UINTPTR_MAX) {
        neva_println("VM_FAULT_TEST: FAIL heap limit");
        sys_exit(1);
    }

    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t after[4] = { 0, 0, 0, 0 };
    if (read_stable_memory_info(before) < 0
        || expect_fault(PROBE_STACK_GUARD, heap_guard) < 0
        || expect_fault(PROBE_HEAP_GUARD, heap_guard) < 0
        || expect_fault(PROBE_KERNEL_DATA, heap_guard) < 0
        || expect_fault(PROBE_RAM_DATA, heap_guard) < 0
        || expect_fault(PROBE_MMIO_DATA, heap_guard) < 0
        || expect_fault(PROBE_KERNEL_EXEC, heap_guard) < 0
        || expect_fault(PROBE_RAM_EXEC, heap_guard) < 0
        || expect_fault(PROBE_MMIO_EXEC, heap_guard) < 0
        || expect_fault(PROBE_HIGH_IMAGE_DATA, heap_guard) < 0
        || expect_fault(PROBE_HIGH_RAM_DATA, heap_guard) < 0
        || expect_fault(PROBE_HIGH_MMIO_DATA, heap_guard) < 0
        || expect_fault(PROBE_HIGH_IMAGE_EXEC, heap_guard) < 0
        || expect_fault(PROBE_HIGH_RAM_EXEC, heap_guard) < 0
        || expect_fault(PROBE_HIGH_MMIO_EXEC, heap_guard) < 0
        || expect_fault(PROBE_HIGH_IMAGE_WRITE, heap_guard) < 0
        || expect_fault(PROBE_HIGH_ALIAS_WRITE, heap_guard) < 0
        || read_stable_memory_info(after) < 0) {
        neva_println("VM_FAULT_TEST: FAIL probe");
        sys_exit(1);
    }

    if (before[0] != after[0] || before[2] != after[2]) {
        neva_print("VM_FAULT_TEST: counts ");
        neva_print_int(before[0]);
        neva_print("/");
        neva_print_int(after[0]);
        neva_print(" ");
        neva_print_int(before[2]);
        neva_print("/");
        neva_print_int(after[2]);
        neva_print("\n");
        neva_println("VM_FAULT_TEST: FAIL accounting");
        sys_exit(1);
    }

    neva_println("VM_HIGH_ISOLATION: PASS");
    neva_println("VM_FAULT_TEST: PASS");
    sys_exit(0);
}
