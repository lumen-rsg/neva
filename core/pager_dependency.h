#pragma once

#include <stdint.h>

#include "neva_abi.h"

struct NevaThread;

// Registers one active pager-service dependency owned by the blocking thread.
// BAD_STATE means the edge would close a recursion cycle.
NevaStatus pager_dependency_admit(struct NevaThread* owner,
                                  uint64_t source_pager_id,
                                  uint64_t target_pager_id);
void pager_dependency_release(struct NevaThread* owner);
