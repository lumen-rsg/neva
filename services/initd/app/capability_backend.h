#pragma once

#include "initd/supervisor.h"

#include <stdint.h>

typedef struct {
    uint32_t factory;
    uint32_t bundle;
    uint32_t console;
    uint32_t system;
    uint32_t vfs;
    uint32_t credential;
    uint32_t init_domain;
    uint32_t process[INITD_MAX_UNITS];
    uint32_t domain[INITD_MAX_UNITS];
    uint32_t control_port[INITD_MAX_UNITS];
    uint32_t control_remote[INITD_MAX_UNITS];
    uint32_t control_binding[INITD_MAX_UNITS];
    uint32_t rescue_process;
    uint32_t rescue_domain;
    uint32_t virtual_cookie;
} InitCapabilityBackend;

InitStatus initd_capability_backend_init(InitCapabilityBackend* context,
                                         const InitManifest* manifest);
InitBackend initd_capability_backend(InitCapabilityBackend* context);
void initd_capability_poll_controls(InitCapabilityBackend* context,
                                    InitSupervisor* supervisor,
                                    uint64_t now_ms);
void initd_capability_poll_processes(InitCapabilityBackend* context,
                                     InitSupervisor* supervisor,
                                     uint64_t now_ms);
