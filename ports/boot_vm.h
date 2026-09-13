#pragma once
#include <stdint.h>

typedef int (*BootVmFaultProbe)(uintptr_t address, int kind);

// Diagnostic-only harness for the production ASID/translation boundary.
// Prepare and finish run on the primary with workers idle; run executes once
// per online CPU concurrently. A failure is fatal and retains owned storage.
int boot_vm_prepare(uint32_t cpus);
int boot_vm_run(uint32_t cpu, BootVmFaultProbe probe);
int boot_vm_finish(void);
uint32_t boot_vm_rounds(void);
uint32_t boot_vm_reused_tags(void);
uint32_t boot_vm_retire_reused_tags(void);
