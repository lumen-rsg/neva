#pragma once

#include "arch/fp_state.h"

void fp_context_save(NevaFpState* state);
void fp_context_restore(const NevaFpState* state);
