//
// Userspace memory marshalling for VFS object RPCs.
//

#pragma once

#include "object.h"
#include <stdint.h>

typedef uint64_t (*VfsTrustedRpc)(NevaObject* self, const NevaMessage* msg);

// Dispatch a VFS RPC after replacing every EL0 pointer with bounded kernel
// storage. Kernel-internal messages pass through unchanged.
uint64_t vfs_dispatch_with_user_copy(NevaObject* self, const NevaMessage* msg,
                                     VfsTrustedRpc trusted_rpc);
