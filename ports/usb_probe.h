#pragma once

#include <stdint.h>
#include <stddef.h>

// Diagnostic-only MMIO ranges. No resource or DMA authority is published to EL0.
typedef struct {
    uintptr_t base;
    size_t bytes;
} UsbProbeRange;

const UsbProbeRange* usb_probe_ranges(size_t* count);
void usb_probe_run(void);
void usb_probe_inspect(void);
