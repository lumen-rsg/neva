#pragma once

#include "initd/supervisor.h"

// Transitional adapter for the current PID/path-based syscalls. Production
// cutover replaces this with the Item B B1 capability-native backend.
InitBackend initd_legacy_backend(void);
