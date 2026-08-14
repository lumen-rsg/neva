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
    uint32_t kmsg;
    uint32_t framebuffer;
    uint32_t input;
    uint32_t net;
    uint32_t devices;
    uint32_t init_domain;
    uint32_t process[INITD_MAX_UNITS];
    uint32_t process_pid[INITD_MAX_UNITS];
    uint32_t domain[INITD_MAX_UNITS];
    uint32_t control_port;
    uint32_t control_remote;
    uint32_t control_binding;
    uint32_t catalog_port[3];
    uint32_t catalog_remote[3];
    uint32_t activation_port[INITD_MAX_UNITS];
    uint32_t activation_remote[INITD_MAX_UNITS];
    uint32_t empty_namespace[INITD_MAX_UNITS];
    uint32_t system_ro_namespace[INITD_MAX_UNITS];
    uint32_t account_ro_namespace[INITD_MAX_UNITS];
    uint32_t block_volume[4];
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
