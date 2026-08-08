//
// Userspace memory marshalling for block-device RPCs.
//

#pragma once

#include "object.h"
#include <stdint.h>

typedef uint64_t (*BlockTrustedRpc)(NevaObject* self, const NevaMessage* msg);

// Dispatch a block RPC after replacing an EL0 data buffer with bounded kernel
// storage. Kernel-internal messages pass through unchanged.
uint64_t block_dispatch_with_user_copy(NevaObject* self, const NevaMessage* msg,
                                       BlockTrustedRpc trusted_rpc);
