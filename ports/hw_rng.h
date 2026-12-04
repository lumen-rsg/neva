#pragma once
#include "device_info.h"
#include <stddef.h>
#include <stdint.h>

int platform_hw_rng_init(const DeviceInfo* info);
size_t platform_hw_rng_read(uint8_t* dst, size_t len);
