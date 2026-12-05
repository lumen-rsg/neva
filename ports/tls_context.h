#pragma once

#include <stdint.h>

void tls_context_save(uint64_t* tls_base);
void tls_context_restore(uint64_t tls_base);
