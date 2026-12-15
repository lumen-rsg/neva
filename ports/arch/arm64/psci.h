#pragma once

#include <stdint.h>

typedef enum {
    PSCI_CONDUIT_NONE = 0,
    PSCI_CONDUIT_HVC = 1,
    PSCI_CONDUIT_SMC = 2,
} PsciConduit;

#define PSCI_SUCCESS 0
#define PSCI_ALREADY_ON (-4)
#define PSCI_ON_PENDING (-5)

int64_t psci_cpu_on(PsciConduit conduit, uint64_t target_mpidr,
                    uintptr_t entry_point, uint64_t context_id);

// Successful SYSTEM_RESET does not return. No implicit filesystem/device flush.
int64_t psci_system_reset(PsciConduit conduit);

// Successful SYSTEM_OFF does not return. No implicit filesystem/device flush.
int64_t psci_system_off(PsciConduit conduit);
