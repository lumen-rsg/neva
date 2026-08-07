//
// Framebuffer Device Interface for Neva Microkernel
//
// Exposes the virtio-GPU framebuffer as a named kernel object ("fb0")
// that the compositor can map into its address space.
//

#pragma once
#include "object.h"
#include <stdint.h>

// Framebuffer device RPC methods
#define FB_RPC_GET_INFO  1   // Reply: arg0 = (width << 32) | height
#define FB_RPC_MAP       2   // Reply: transfers SHM handle wrapping the framebuffer
#define FB_RPC_FLUSH     3   // arg0=x, arg1=y, arg2=(w << 16) | h

// Initialize the framebuffer device and register it in the nameserver.
void fbdev_init(void);
