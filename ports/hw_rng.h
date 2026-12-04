#pragma once
#include "dtb.h"
#include <stddef.h>
#include <stdint.h>

int platform_hw_rng_init(const DtbInfo* hw);
size_t platform_hw_rng_read(uint8_t* dst, size_t len);
