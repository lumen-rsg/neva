#pragma once
#include "object.h"
#include "handle.h"

// Initialize the name registry (called once at boot)
void ns_init(void);

// Register a service name → object mapping.
// owner_pid = 0 for kernel-registered services.
// Returns 0 on success, -1 on failure (duplicate, table full).
int ns_register(const char* name, NevaObject* obj, uint32_t rights, uint32_t owner_pid);

// Look up a service by name.
// Writes the default rights into *rights_out.
// Returns the object pointer, or NULL if not found.
// A successful lookup returns a pinned object reference.
NevaObject* ns_lookup(const char* name, uint32_t* rights_out);

// Remove all registrations owned by a terminating process.
void ns_unregister_owner(uint32_t owner_pid);
