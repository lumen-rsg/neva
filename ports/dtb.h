#pragma once
#include <stdint.h>
#include <stddef.h>

#define DTB_MAX_CPUS 16

typedef struct {
    uintptr_t uart_base;
    uintptr_t gicd_base;
    uintptr_t gicr_base;
    uintptr_t virtio_mmio_base;
    uint32_t  virtio_mmio_count;
    uint32_t  virtio_spi_base;
    uintptr_t ram_base;
    size_t    ram_size;
    // SMP fields
    uint32_t  cpu_count;                  // Number of CPU nodes found
    uint32_t  cpu_mpidr[DTB_MAX_CPUS];   // MPIDR affinity values
    uint32_t  psci_conduit;               // 0=none, 1=HVC, 2=SMC
} DtbInfo;

// Parse the Flattened Device Tree at dtb_base.
// Returns 0 on success, -1 on invalid DTB.
int dtb_parse(uintptr_t dtb_base, DtbInfo* info);
