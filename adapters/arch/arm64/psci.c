#include "arch/arm64/psci.h"

#define PSCI_0_2_FN64_CPU_ON 0xC4000003ULL
#define PSCI_0_2_SYSTEM_OFF  0x84000008ULL
#define PSCI_0_2_SYSTEM_RESET 0x84000009ULL

static int64_t psci_hvc_call(uint64_t function_id, uint64_t arg0,
                             uint64_t arg1, uint64_t arg2) {
    register uint64_t x0 __asm__("x0") = function_id;
    register uint64_t x1 __asm__("x1") = arg0;
    register uint64_t x2 __asm__("x2") = arg1;
    register uint64_t x3 __asm__("x3") = arg2;
    __asm__ volatile("hvc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return (int64_t)x0;
}

static int64_t psci_smc_call(uint64_t function_id, uint64_t arg0,
                             uint64_t arg1, uint64_t arg2) {
    register uint64_t x0 __asm__("x0") = function_id;
    register uint64_t x1 __asm__("x1") = arg0;
    register uint64_t x2 __asm__("x2") = arg1;
    register uint64_t x3 __asm__("x3") = arg2;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return (int64_t)x0;
}

int64_t psci_cpu_on(PsciConduit conduit, uint64_t target_mpidr,
                    uintptr_t entry_point, uint64_t context_id) {
    if (conduit == PSCI_CONDUIT_HVC) {
        return psci_hvc_call(PSCI_0_2_FN64_CPU_ON, target_mpidr,
                             entry_point, context_id);
    }
    if (conduit == PSCI_CONDUIT_SMC) {
        return psci_smc_call(PSCI_0_2_FN64_CPU_ON, target_mpidr,
                             entry_point, context_id);
    }
    return -1;
}

int64_t psci_system_reset(PsciConduit conduit) {
    if (conduit == PSCI_CONDUIT_HVC) return psci_hvc_call(PSCI_0_2_SYSTEM_RESET, 0, 0, 0);
    if (conduit == PSCI_CONDUIT_SMC) return psci_smc_call(PSCI_0_2_SYSTEM_RESET, 0, 0, 0);
    return -1;
}

int64_t psci_system_off(PsciConduit conduit) {
    if (conduit == PSCI_CONDUIT_HVC) return psci_hvc_call(PSCI_0_2_SYSTEM_OFF, 0, 0, 0);
    if (conduit == PSCI_CONDUIT_SMC) return psci_smc_call(PSCI_0_2_SYSTEM_OFF, 0, 0, 0);
    return -1;
}
