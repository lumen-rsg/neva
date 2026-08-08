//
// Architecture fault-containment primitives for userspace boundary copies.
//

#pragma once

#include <stdint.h>

// Access one already-translated byte while an architecture exception fixup is
// armed. Returns 0 on success or -1 when the access raises a data abort.
int fault_access_load_u8(const uint8_t* source, uint8_t* value);
int fault_access_store_u8(uint8_t* destination, uint8_t value);
