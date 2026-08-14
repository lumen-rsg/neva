#pragma once

#include "libneva.h"

int compositor_devices_init(uint32_t catalog, uint32_t* width,
                            uint32_t* height, uint32_t* framebuffer_handle,
                            uint32_t** pixels);
uint32_t compositor_devices_read_input(NevaInputEvent* events,
                                       uint32_t maximum);
int compositor_devices_flush(uint32_t x, uint32_t y,
                             uint32_t width, uint32_t height);
