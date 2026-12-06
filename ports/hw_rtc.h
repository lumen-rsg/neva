#pragma once

#include <stdint.h>
#include "device_info.h"

int platform_hw_rtc_init(const DeviceInfo* info);
int platform_hw_rtc_read_epoch(uint64_t* epoch_seconds);
