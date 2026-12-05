#ifndef NEVA_APPS_LIBC_INTERNAL_H
#define NEVA_APPS_LIBC_INTERNAL_H

#include "libneva.h"

int neva_tty_read_byte(uint32_t tty);
NevaStatus neva_tty_write_bytes(uint32_t tty, const char* bytes, size_t length);

#endif
