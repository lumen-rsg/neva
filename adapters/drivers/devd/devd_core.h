#pragma once

#include "audio_service.h"
#include "block_service.h"
#include "device_abi.h"
#include "device_service.h"
#include "display_service.h"
#include "logical_device.h"
#include "service.h"

#define NEVA_AUDIO_METHODS_MASK \
    ((1U << (AUDIO_DRIVER_RPC_QUERY - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_CONFIGURE - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_OPEN_RING - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_DUP_EVENT - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_CONTROL - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_KICK - 1U)) \
     | (1U << (AUDIO_DRIVER_RPC_VOLUME - 1U)))

#define NEVA_DISPLAY_METHODS_MASK \
    ((1U << (DISPLAY_DRIVER_RPC_QUERY - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_OPEN_FB - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_FLUSH - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_DUP_EVENT - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_MODESET - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_PAGE_FLIP - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_OPEN_CURSOR - 1U)) \
     | (1U << (DISPLAY_DRIVER_RPC_CURSOR_UPDATE - 1U)))

#define NEVA_GPU_METHODS_MASK \
    ((1U << (GPU_DRIVER_RPC_QUERY - 1U)) \
     | (1U << (GPU_DRIVER_RPC_GET_CAPSET - 1U)) \
     | (1U << (GPU_DRIVER_RPC_CTX_CREATE - 1U)) \
     | (1U << (GPU_DRIVER_RPC_CTX_DESTROY - 1U)) \
     | (1U << (GPU_DRIVER_RPC_RESOURCE_CREATE_3D - 1U)) \
     | (1U << (GPU_DRIVER_RPC_RESOURCE_UNREF - 1U)) \
     | (1U << (GPU_DRIVER_RPC_RESOURCE_INFO - 1U)) \
     | (1U << (GPU_DRIVER_RPC_TRANSFER_TO_HOST_3D - 1U)) \
     | (1U << (GPU_DRIVER_RPC_TRANSFER_FROM_HOST_3D - 1U)) \
     | (1U << (GPU_DRIVER_RPC_SUBMIT_3D - 1U)) \
     | (1U << (GPU_DRIVER_RPC_WAIT - 1U)) \
     | (1U << (GPU_DRIVER_RPC_RESOURCE_CREATE_BLOB - 1U)))

#include <stddef.h>
#include <stdint.h>

#ifdef NEVA_HOST_TEST
typedef struct {
    NevaStatus status;
    uint64_t invocation;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t payload_length;
    uint32_t handle;
    uint32_t second_handle;
    uint32_t caller_pid;
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
} NevaServiceInvocation;
#else
#include "libneva.h"
#endif

typedef struct {
    uint32_t vendor_id;
    uint32_t hardware_id;
    uint32_t device_class;
    uint64_t interface_id;
    uint64_t capabilities;
    uint32_t method_rights;
    uint16_t queue_limit;
    uint16_t inflight_limit;
    const char* driver_artifact;
    const char* name_prefix;
} NevaDriverMatchRule;

typedef struct {
    uint32_t (*handle_dup)(void* ctx, uint32_t handle, uint32_t rights);
    void (*handle_close)(void* ctx, uint32_t handle);
    void* ctx;
} NevaDevMgrRuntime;

typedef struct {
    uint8_t active;
    NevaLogicalDeviceEntryV1 entry;
    uint32_t remote_handle;
} NevaDevMgrSlot;

typedef struct {
    NevaDevMgrRuntime runtime;
    uint32_t generation;
    uint16_t device_count;
    uint64_t next_logical_id;
    uint32_t class_counters[16];
    NevaDevMgrSlot slots[NEVA_LOGICAL_DEVICE_MAX];
} NevaDevMgr;

const NevaDriverMatchRule* neva_devd_match_hardware(uint32_t vendor_id,
                                                    uint32_t hardware_id,
                                                    uint32_t device_class);
const NevaDriverMatchRule* neva_devd_ram_disk_rule(void);

void neva_devmgr_init(NevaDevMgr* mgr, const NevaDevMgrRuntime* runtime);
int neva_devmgr_register(NevaDevMgr* mgr, const char* name_prefix,
                         uint32_t device_class, uint64_t interface_id,
                         uint64_t capabilities, uint32_t remote_handle,
                         uint64_t* out_logical_id);
int neva_devmgr_set_state(NevaDevMgr* mgr, uint64_t logical_id,
                          uint32_t state);
NevaStatus neva_devmgr_serve_call(NevaDevMgr* mgr,
                                  const NevaServiceInvocation* call,
                                  uint32_t* reply_handle);
