#pragma once

#include "object.h"

#include <stdint.h>

struct NevaThread;

// Kernel bootstrap authority. It is delegated only to the immutable authd
// image started directly by the kernel.
NevaObject* credential_authority(void);

// Mint and apply a one-shot credential transition token.
NevaObject* credential_mint(uint32_t target_pid, uint16_t uid, uint16_t gid);
int credential_apply(struct NevaThread* caller, NevaObject* token);
