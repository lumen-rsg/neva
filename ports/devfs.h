#pragma once

#include "vfs.h"
#include <stdint.h>

// Device filesystem — mirrors nameserver entries as file-like objects.
// open("/dev/console") -> ns_lookup("console") -> returns the handle.

// Device type tags (informational, for listing)
#define DEVFS_TYPE_CHAR   0
#define DEVFS_TYPE_BLOCK  1
#define DEVFS_TYPE_NET    2
#define DEVFS_TYPE_MISC   3

// Initialize the device filesystem. Returns an IVfs that can be mounted.
IVfs* devfs_init(void);

// Add a device entry. name is the path component under /dev/ (e.g., "console").
// ns_name is the nameserver lookup key (usually the same).
// type is a DEVFS_TYPE_* tag for informational purposes.
// Returns 0 on success, -1 on failure.
int devfs_add(IVfs* devfs, const char* name, const char* ns_name, uint32_t type);
