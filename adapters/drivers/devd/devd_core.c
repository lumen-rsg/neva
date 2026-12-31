#include "devd_core.h"
#include "display_service.h"
#include "input_service.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#endif

#ifndef NEVA_HW_ID_VIRTIO_NET_PCI
#define NEVA_HW_ID_VIRTIO_NET_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1041U)
#endif
#ifndef NEVA_HW_ID_VIRTIO_INPUT_PCI
#define NEVA_HW_ID_VIRTIO_INPUT_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1052U)
#endif

#define NET_METHODS_MASK \
    ((1U << (NET_DRIVER_RPC_QUERY - 1U)) \
     | (1U << (NET_DRIVER_RPC_OPEN_RING - 1U)) \
     | (1U << (NET_DRIVER_RPC_KICK - 1U)) \
     | (1U << (NET_DRIVER_RPC_CLOSE - 1U)))

#define BLOCK_METHODS_MASK \
    ((1U << (BLOCK_VOLUME_RPC_QUERY - 1U)) \
     | (1U << (BLOCK_VOLUME_RPC_OPEN_QUEUE - 1U)) \
     | (1U << (BLOCK_VOLUME_RPC_FLUSH - 1U)) \
     | (1U << (BLOCK_VOLUME_RPC_DISCARD - 1U)) \
     | (1U << (BLOCK_VOLUME_RPC_QUEUE_STATS - 1U)))

#define DISPLAY_METHODS_MASK NEVA_DISPLAY_METHODS_MASK

#define INPUT_METHODS_MASK \
    ((1U << (INPUT_DRIVER_RPC_QUERY - 1U)) \
     | (1U << (INPUT_DRIVER_RPC_DUP_EVENT - 1U)) \
     | (1U << (INPUT_DRIVER_RPC_READ_EVENTS - 1U)))

static const NevaDriverMatchRule g_hw_rules[] = {
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_NET,
        .device_class = NEVA_DEVICE_NETWORK,
        .interface_id = NEVA_NET_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_NET_CAPS_MASK,
        .method_rights = NET_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-virtio-net",
        .name_prefix = "net",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_NET_PCI,
        .device_class = NEVA_DEVICE_NETWORK,
        .interface_id = NEVA_NET_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_NET_CAPS_MASK,
        .method_rights = NET_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-virtio-net",
        .name_prefix = "net",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_BLK,
        .device_class = NEVA_DEVICE_BLOCK,
        .interface_id = NEVA_BLOCK_VOLUME_INTERFACE_ID,
        .capabilities = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
            | NEVA_BLOCK_CAP_FLUSH | NEVA_BLOCK_CAP_QUEUE_RING,
        .method_rights = BLOCK_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-virtio-blk",
        .name_prefix = "blk",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_GPU,
        .device_class = NEVA_DEVICE_DISPLAY,
        .interface_id = NEVA_DISPLAY_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_DISPLAY_CAPS_MASK,
        .method_rights = DISPLAY_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-virtio-gpu",
        .name_prefix = "disp",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_GPU_PCI,
        .device_class = NEVA_DEVICE_DISPLAY,
        .interface_id = NEVA_DISPLAY_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_DISPLAY_CAPS_MASK,
        .method_rights = DISPLAY_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-virtio-gpu",
        .name_prefix = "disp",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_INPUT,
        .device_class = NEVA_DEVICE_INPUT,
        .interface_id = NEVA_INPUT_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_INPUT_CAPS_MASK,
        .method_rights = INPUT_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = 16U,
        .driver_artifact = "drv-virtio-input",
        .name_prefix = "input",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_INPUT_PCI,
        .device_class = NEVA_DEVICE_INPUT,
        .interface_id = NEVA_INPUT_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_INPUT_CAPS_MASK,
        .method_rights = INPUT_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = 16U,
        .driver_artifact = "drv-virtio-input",
        .name_prefix = "input",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_SND,
        .device_class = NEVA_DEVICE_AUDIO,
        .interface_id = NEVA_AUDIO_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_AUDIO_CAPS_MASK,
        .method_rights = NEVA_AUDIO_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = 16U,
        .driver_artifact = "drv-virtio-snd",
        .name_prefix = "audio",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_VIRTIO_SND_PCI,
        .device_class = NEVA_DEVICE_AUDIO,
        .interface_id = NEVA_AUDIO_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_AUDIO_CAPS_MASK,
        .method_rights = NEVA_AUDIO_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = 16U,
        .driver_artifact = "drv-virtio-snd",
        .name_prefix = "audio",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_RK3588_SDMMC,
        .device_class = NEVA_DEVICE_BLOCK,
        .interface_id = NEVA_BLOCK_VOLUME_INTERFACE_ID,
        .capabilities = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
            | NEVA_BLOCK_CAP_QUEUE_RING,
        .method_rights = BLOCK_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
        .driver_artifact = "drv-dw-sd",
        .name_prefix = "blk",
    },
    {
        .vendor_id = NEVA_MATCH_ANY_VENDOR,
        .hardware_id = NEVA_HW_ID_RK3588_USB,
        .device_class = NEVA_DEVICE_USB,
        .interface_id = NEVA_INPUT_DRIVER_INTERFACE_ID,
        .capabilities = NEVA_INPUT_CAPS_MASK,
        .method_rights = INPUT_METHODS_MASK,
        .queue_limit = NEVA_SERVICE_QUEUE_MAX,
        .inflight_limit = 16U,
        .driver_artifact = "drv-rk3588-usb",
        .name_prefix = "usb",
    },
};

static const NevaDriverMatchRule g_ram_disk_rule = {
    .vendor_id = NEVA_MATCH_ANY_VENDOR,
    .hardware_id = NEVA_HW_ID_RAM_DISK,
    .device_class = NEVA_DEVICE_BLOCK,
    .interface_id = NEVA_BLOCK_VOLUME_INTERFACE_ID,
    .capabilities = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
        | NEVA_BLOCK_CAP_FLUSH | NEVA_BLOCK_CAP_QUEUE_RING,
    .method_rights = BLOCK_METHODS_MASK,
    .queue_limit = NEVA_SERVICE_QUEUE_MAX,
    .inflight_limit = NEVA_SERVICE_INFLIGHT_MAX,
    .driver_artifact = "drv-ram-blk",
    .name_prefix = "blk",
};

#ifndef NEVA_HOST_TEST
static uint32_t default_handle_dup(void* ctx, uint32_t handle, uint32_t rights) {
    (void)ctx;
    return sys_handle_dup(handle, rights);
}

static void default_handle_close(void* ctx, uint32_t handle) {
    (void)ctx;
    (void)sys_handle_close(handle);
}
#endif

const NevaDriverMatchRule* neva_devd_match_hardware(uint32_t vendor_id,
                                                    uint32_t hardware_id,
                                                    uint32_t device_class) {
    size_t count = sizeof(g_hw_rules) / sizeof(g_hw_rules[0]);
    for (size_t i = 0; i < count; i++) {
        const NevaDriverMatchRule* rule = &g_hw_rules[i];
        if (rule->device_class != device_class) continue;
        if (rule->vendor_id != NEVA_MATCH_ANY_VENDOR
            && rule->vendor_id != vendor_id) {
            continue;
        }
        if (rule->hardware_id != NEVA_MATCH_ANY_HARDWARE
            && rule->hardware_id != hardware_id) {
            continue;
        }
        return rule;
    }
    return NULL;
}

const NevaDriverMatchRule* neva_devd_ram_disk_rule(void) {
    return &g_ram_disk_rule;
}

static void format_logical_name(char out[NEVA_LOGICAL_DEVICE_NAME_MAX],
                                const char* prefix, uint32_t index) {
    memset(out, 0, NEVA_LOGICAL_DEVICE_NAME_MAX);
    size_t len = 0;
    if (prefix) {
        while (prefix[len] != '\0'
               && len + 4U < NEVA_LOGICAL_DEVICE_NAME_MAX) {
            out[len] = prefix[len];
            len++;
        }
    }
    if (index >= 10U) {
        out[len++] = (char)('0' + ((index / 10U) % 10U));
    }
    out[len++] = (char)('0' + (index % 10U));
    out[len] = '\0';
}

void neva_devmgr_init(NevaDevMgr* mgr, const NevaDevMgrRuntime* runtime) {
    if (!mgr) return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->generation = 1U;
    mgr->next_logical_id = 1U;
    if (runtime) {
        mgr->runtime = *runtime;
    } else {
#ifndef NEVA_HOST_TEST
        mgr->runtime = (NevaDevMgrRuntime){
            .handle_dup = default_handle_dup,
            .handle_close = default_handle_close,
            .ctx = NULL,
        };
#endif
    }
}

int neva_devmgr_register(NevaDevMgr* mgr, const char* name_prefix,
                         uint32_t device_class, uint64_t interface_id,
                         uint64_t capabilities, uint32_t remote_handle,
                         uint64_t* out_logical_id) {
    if (!mgr || !name_prefix || !interface_id || !remote_handle) return -1;
    NevaDevMgrSlot* free_slot = NULL;
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (!mgr->slots[i].active) {
            free_slot = &mgr->slots[i];
            break;
        }
    }
    if (!free_slot) return -1;

    uint32_t class_index = device_class & 15U;
    uint32_t unit_index = mgr->class_counters[class_index]++;
    uint64_t logical_id = mgr->next_logical_id++;
    if (mgr->next_logical_id == 0) mgr->next_logical_id = 1U;
    mgr->generation++;
    if (mgr->generation == 0) mgr->generation = 1U;

    free_slot->active = 1U;
    free_slot->remote_handle = remote_handle;
    free_slot->entry = (NevaLogicalDeviceEntryV1){
        .logical_id = logical_id,
        .interface_id = interface_id,
        .capabilities = capabilities,
        .device_class = device_class,
        .state = NEVA_LDEV_STATE_ONLINE,
        .generation = mgr->generation,
        .flags = 0,
    };
    format_logical_name(free_slot->entry.name, name_prefix, unit_index);
    mgr->device_count++;
    if (out_logical_id) *out_logical_id = logical_id;
    return 0;
}

int neva_devmgr_set_state(NevaDevMgr* mgr, uint64_t logical_id,
                          uint32_t state) {
    if (!mgr || logical_id == 0ULL
        || state > NEVA_LDEV_STATE_REMOVED) {
        return -1;
    }
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (!mgr->slots[i].active
            || mgr->slots[i].entry.logical_id != logical_id) {
            continue;
        }
        if (mgr->slots[i].entry.state != state) {
            mgr->generation++;
            if (mgr->generation == 0) mgr->generation = 1U;
            mgr->slots[i].entry.state = state;
            mgr->slots[i].entry.generation = mgr->generation;
        }
        return 0;
    }
    return -1;
}

static int slot_matches_filter(const NevaDevMgrSlot* slot,
                               uint32_t filter_class,
                               uint64_t required_caps) {
    if (!slot || !slot->active) return 0;
    if (filter_class != NEVA_DEVICE_OTHER
        && slot->entry.device_class != filter_class) {
        return 0;
    }
    if ((slot->entry.capabilities & required_caps) != required_caps) {
        return 0;
    }
    return 1;
}

static NevaStatus serve_query(const NevaDevMgr* mgr,
                              const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaDeviceManagerInfoV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaDeviceManagerInfoV1* info =
        (NevaDeviceManagerInfoV1*)(uintptr_t)call->arg0;
    *info = (NevaDeviceManagerInfoV1){
        .magic = NEVA_DEVMGR_INFO_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(*info),
        .generation = mgr->generation,
        .device_count = mgr->device_count,
        .maximum_devices = NEVA_LOGICAL_DEVICE_MAX,
    };
    return NEVA_STATUS_OK;
}

static NevaStatus serve_list(const NevaDevMgr* mgr,
                             const NevaServiceInvocation* call) {
    if (call->payload_length < sizeof(NevaDeviceManagerListV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaDeviceManagerListV1* list =
        (NevaDeviceManagerListV1*)(uintptr_t)call->arg0;
    if (list->magic != NEVA_DEVMGR_LIST_MAGIC
        || list->version != NEVA_LOGICAL_DEVICE_ABI_VERSION
        || list->size != sizeof(*list) || list->flags != 0
        || list->reserved0 != 0 || list->reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (list->expected_generation != mgr->generation) {
        return NEVA_STATUS_STALE;
    }

    uint16_t matching_total = 0;
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (slot_matches_filter(&mgr->slots[i], list->filter_class,
                                list->required_capabilities)) {
            matching_total++;
        }
    }
    if (list->start_index > matching_total) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint16_t remaining = (uint16_t)(matching_total - list->start_index);
    uint64_t needed_bytes = sizeof(*list)
        + (uint64_t)remaining * sizeof(NevaLogicalDeviceEntryV1);
    if (remaining > list->entry_capacity
        || call->payload_length < needed_bytes) {
        list->entry_count = remaining;
        return NEVA_STATUS_LIMIT_REACHED;
    }

    NevaLogicalDeviceEntryV1* out_entries =
        (NevaLogicalDeviceEntryV1*)((uint8_t*)list + sizeof(*list));
    uint16_t match_idx = 0;
    uint16_t written = 0;
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (!slot_matches_filter(&mgr->slots[i], list->filter_class,
                                 list->required_capabilities)) {
            continue;
        }
        if (match_idx >= list->start_index) {
            out_entries[written++] = mgr->slots[i].entry;
        }
        match_idx++;
    }
    list->entry_count = written;
    return NEVA_STATUS_OK;
}

static NevaStatus serve_open(NevaDevMgr* mgr,
                             const NevaServiceInvocation* call,
                             uint32_t* reply_handle) {
    if (call->payload_length != sizeof(NevaDeviceManagerOpenV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaDeviceManagerOpenV1* req =
        (const NevaDeviceManagerOpenV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_DEVMGR_OPEN_MAGIC
        || req->version != NEVA_LOGICAL_DEVICE_ABI_VERSION
        || req->size != sizeof(*req) || req->flags != 0
        || req->reserved0 != 0 || req->reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (req->expected_generation != mgr->generation) {
        return NEVA_STATUS_STALE;
    }
    uint32_t allowed = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
    if (req->requested_rights == 0 || (req->requested_rights & ~allowed) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaDevMgrSlot* target = NULL;
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (mgr->slots[i].active
            && mgr->slots[i].entry.logical_id == req->expected_logical_id) {
            target = &mgr->slots[i];
            break;
        }
    }
    if (!target) return NEVA_STATUS_NOT_FOUND;
    if (!mgr->runtime.handle_dup) return NEVA_STATUS_NOT_SUPPORTED;
    uint32_t dup = mgr->runtime.handle_dup(
        mgr->runtime.ctx, target->remote_handle,
        req->requested_rights | HANDLE_RIGHT_TRANSFER);
    if (!dup) return NEVA_STATUS_NO_MEMORY;
    *reply_handle = dup;
    return NEVA_STATUS_OK;
}

NevaStatus neva_devmgr_serve_call(NevaDevMgr* mgr,
                                  const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    if (!mgr || !call || !reply_handle) return NEVA_STATUS_INVALID_ARGUMENT;
    *reply_handle = NEVA_INVALID_HANDLE;
    if (call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || call->interface_id != NEVA_DEVICE_MANAGER_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->method == DEVMGR_RPC_QUERY) return serve_query(mgr, call);
    if (call->method == DEVMGR_RPC_LIST) return serve_list(mgr, call);
    if (call->method == DEVMGR_RPC_OPEN) {
        return serve_open(mgr, call, reply_handle);
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}
