#pragma once
#include <stddef.h>
#include <stdint.h>

#define DEVICE_INFO_MAX_CPUS 16

typedef struct DeviceInfo {
    int valid;
    uintptr_t ram_base;
    size_t ram_size;
    uint32_t cpu_count;
    uint64_t cpu_ids[DEVICE_INFO_MAX_CPUS];
    uint8_t cpu_startable[DEVICE_INFO_MAX_CPUS];
    uint32_t reset_method;
    int console_uart_quiet;
    const void* platform_handle;
} DeviceInfo;

int platform_boot_discover(uintptr_t boot_arg, DeviceInfo* out_info);
void platform_log_boot_info(const DeviceInfo* info);
int platform_cpu_start(const DeviceInfo* info, uint64_t hw_cpu_id,
                       uintptr_t entry_physical, uint32_t logical_cpu_id);
int64_t platform_system_reset(uint32_t reset_method);
int64_t platform_system_off(uint32_t reset_method);
