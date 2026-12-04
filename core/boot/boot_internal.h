#pragma once
#include "console.h"
#include "device_info.h"

extern IConsole* g_console;

void boot_configure_cpu_topology(DeviceInfo* info);
void boot_start_secondaries(const DeviceInfo* info);
void boot_launch_initial_service(const DeviceInfo* info);
