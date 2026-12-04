#pragma once
#include "console.h"
#include "dtb.h"

extern IConsole* g_console;

void boot_configure_cpu_topology(DtbInfo* hw, int has_dtb);
void boot_start_secondaries(const DtbInfo* hw);
void boot_launch_initial_service(const DtbInfo* hw);
