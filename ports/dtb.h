#pragma once
#include <stdint.h>
#include <stddef.h>

#define DTB_MAX_CPUS 16

typedef enum {
    DTB_CPU_ENABLE_NONE = 0,
    DTB_CPU_ENABLE_PSCI = 1,
    DTB_CPU_ENABLE_UNSUPPORTED = 2,
} DtbCpuEnableMethod;

typedef struct {
    // Informational root identity; strings are truncated and always terminated.
    char model[96];
    char primary_compatible[128];
    char stdout_path[128];
    char bootargs[256];
    uintptr_t uart_base;
    uintptr_t rtc_base;
    uintptr_t gicd_base;
    uintptr_t gicr_base;
    // Root-bus GICv3 resources validated by compatible and 2/2 reg cells.
    size_t gicd_size;
    size_t gicr_size;
    uint32_t timer_intid;
    uintptr_t virtio_mmio_base;
    uint32_t  virtio_mmio_count;
    uint32_t  virtio_spi_base;
    uintptr_t ram_base;
    size_t    ram_size;
    // SMP fields
    uint32_t  dtb_size;                   // Validated FDT totalsize
    uint32_t  boot_cpuid_phys;            // FDT-selected boot CPU affinity
    uint32_t  cpu_count;                  // Enabled, validated CPU nodes
    uint64_t  cpu_mpidr[DTB_MAX_CPUS];    // Complete MPIDR affinity values
    uint32_t  cpu_enable_method[DTB_MAX_CPUS];
    uint32_t  psci_conduit;               // PsciConduit value
    // PCIe ECAM host bridge (QEMU virt)
    uint64_t  pcie_ecam_base;
    size_t    pcie_ecam_size;
    uint64_t  pcie_mmio32_base;
    uint64_t  pcie_mmio32_size;
    uint64_t  pcie_mmio64_base;
    uint64_t  pcie_mmio64_size;
    uint32_t  pcie_intx_spi[4];
    uint8_t   has_pcie;
    // Optional ARM SMMUv3 IOMMU (arm,smmu-v3)
    uintptr_t smmu_base;
    size_t    smmu_size;
    uint8_t   has_smmu;
} DtbInfo;

// Parse the Flattened Device Tree at dtb_base.
// Returns 0 on success, -1 on invalid DTB.
int dtb_parse(uintptr_t dtb_base, DtbInfo* info);

// Length-aware entry point for bootloaders and host fuzz harnesses that know
// the mapped input extent.
int dtb_parse_sized(uintptr_t dtb_base, size_t available, DtbInfo* info);

// Allocation discovery includes all RAM tuples, FDT memreserve and enabled
// static /reserved-memory children. Unsupported dynamic reservations fail closed.
#include "boot_memory.h"
int dtb_parse_memory(uintptr_t base, size_t available, DtbInfo* info, BootMemoryMap* map);
