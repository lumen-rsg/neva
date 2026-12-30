#include "devd_core.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t last_dup_src;
    uint32_t last_dup_rights;
    uint32_t next_dup_handle;
    uint32_t closed_count;
} FakeMgrEnv;

static uint32_t fake_handle_dup(void* ctx, uint32_t handle, uint32_t rights) {
    FakeMgrEnv* env = (FakeMgrEnv*)ctx;
    env->last_dup_src = handle;
    env->last_dup_rights = rights;
    return env->next_dup_handle++;
}

static void fake_handle_close(void* ctx, uint32_t handle) {
    FakeMgrEnv* env = (FakeMgrEnv*)ctx;
    (void)handle;
    env->closed_count++;
}

static NevaServiceInvocation make_call(uint32_t method, void* arg0,
                                       uint32_t payload_length) {
    return (NevaServiceInvocation){
        .status = NEVA_STATUS_OK,
        .method = method,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = NEVA_DEVICE_MANAGER_INTERFACE_ID,
        .object_id = 1ULL,
        .arg0 = (uint64_t)(uintptr_t)arg0,
        .payload_length = payload_length,
        .caller_pid = 10U,
    };
}

static void test_hardware_matching(void) {
    const NevaDriverMatchRule* net_qemu = neva_devd_match_hardware(
        0x554D4551U, NEVA_HW_ID_VIRTIO_NET, NEVA_DEVICE_NETWORK);
    assert(net_qemu != NULL);
    assert(strcmp(net_qemu->driver_artifact, "drv-virtio-net") == 0);
    assert(net_qemu->interface_id == NEVA_NET_DRIVER_INTERFACE_ID);

    const NevaDriverMatchRule* net_generic = neva_devd_match_hardware(
        0x1AF4U, NEVA_HW_ID_VIRTIO_NET, NEVA_DEVICE_NETWORK);
    assert(net_generic == net_qemu);

    const NevaDriverMatchRule* blk = neva_devd_match_hardware(
        0x554D4551U, NEVA_HW_ID_VIRTIO_BLK, NEVA_DEVICE_BLOCK);
    assert(blk != NULL);
    assert(strcmp(blk->driver_artifact, "drv-virtio-blk") == 0);
    assert(blk->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID);

    const NevaDriverMatchRule* gpu = neva_devd_match_hardware(
        0x554D4551U, NEVA_HW_ID_VIRTIO_GPU, NEVA_DEVICE_DISPLAY);
    assert(gpu != NULL);
    assert(strcmp(gpu->driver_artifact, "drv-virtio-gpu") == 0);
    assert(strcmp(gpu->name_prefix, "disp") == 0);

    const NevaDriverMatchRule* gpu_pci = neva_devd_match_hardware(
        0x1AF4U, NEVA_HW_ID_VIRTIO_GPU_PCI, NEVA_DEVICE_DISPLAY);
    assert(gpu_pci != NULL);
    assert(strcmp(gpu_pci->driver_artifact, "drv-virtio-gpu") == 0);
    assert(strcmp(gpu_pci->name_prefix, "disp") == 0);

    const NevaDriverMatchRule* inp = neva_devd_match_hardware(
        0x554D4551U, NEVA_HW_ID_VIRTIO_INPUT, NEVA_DEVICE_INPUT);
    assert(inp != NULL);
    assert(strcmp(inp->driver_artifact, "drv-virtio-input") == 0);
    assert(strcmp(inp->name_prefix, "input") == 0);

    const NevaDriverMatchRule* snd_mmio = neva_devd_match_hardware(
        0x554D4551U, NEVA_HW_ID_VIRTIO_SND, NEVA_DEVICE_AUDIO);
    assert(snd_mmio != NULL);
    assert(strcmp(snd_mmio->driver_artifact, "drv-virtio-snd") == 0);
    assert(strcmp(snd_mmio->name_prefix, "audio") == 0);
    assert(snd_mmio->interface_id == NEVA_AUDIO_DRIVER_INTERFACE_ID);

    const NevaDriverMatchRule* snd_pci = neva_devd_match_hardware(
        0x1AF4U, NEVA_HW_ID_VIRTIO_SND_PCI, NEVA_DEVICE_AUDIO);
    assert(snd_pci != NULL);
    assert(strcmp(snd_pci->driver_artifact, "drv-virtio-snd") == 0);
    assert(strcmp(snd_pci->name_prefix, "audio") == 0);
    assert(snd_pci->interface_id == NEVA_AUDIO_DRIVER_INTERFACE_ID);

    assert(neva_devd_match_hardware(
               0x554D4551U, NEVA_HW_ID_VIRTIO_NET, NEVA_DEVICE_BLOCK) == NULL);
    assert(neva_devd_match_hardware(
               0x1234U, NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x9999U),
               NEVA_DEVICE_NETWORK) == NULL);

    const NevaDriverMatchRule* rk_sd = neva_devd_match_hardware(
        0x2207U, NEVA_HW_ID_RK3588_SDMMC, NEVA_DEVICE_BLOCK);
    assert(rk_sd != NULL);
    assert(strcmp(rk_sd->driver_artifact, "drv-dw-sd") == 0);
    assert(rk_sd->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID);

    const NevaDriverMatchRule* rk_usb = neva_devd_match_hardware(
        0x2207U, NEVA_HW_ID_RK3588_USB, NEVA_DEVICE_USB);
    assert(rk_usb != NULL);
    assert(strcmp(rk_usb->driver_artifact, "drv-rk3588-usb") == 0);
    assert(strcmp(rk_usb->name_prefix, "usb") == 0);

    const NevaDriverMatchRule* ram = neva_devd_ram_disk_rule();
    assert(ram != NULL);
    assert(strcmp(ram->driver_artifact, "drv-ram-blk") == 0);
    assert(ram->device_class == NEVA_DEVICE_BLOCK);
}

static void test_devmgr_registry_and_rpc(void) {
    FakeMgrEnv env = {.next_dup_handle = 500U};
    NevaDevMgrRuntime runtime = {
        .handle_dup = fake_handle_dup,
        .handle_close = fake_handle_close,
        .ctx = &env,
    };
    NevaDevMgr mgr;
    neva_devmgr_init(&mgr, &runtime);

    uint64_t net_id = 0;
    uint64_t blk0_id = 0;
    uint64_t blk1_id = 0;
    uint64_t gpu0_id = 0;
    assert((NEVA_DISPLAY_METHODS_MASK & NEVA_GPU_METHODS_MASK) == 0U);
    assert(neva_devmgr_register(&mgr, "net", NEVA_DEVICE_NETWORK,
                                NEVA_NET_DRIVER_INTERFACE_ID,
                                NEVA_NET_CAPS_MASK, 101U, &net_id) == 0);
    assert(neva_devmgr_register(&mgr, "blk", NEVA_DEVICE_BLOCK,
                                NEVA_BLOCK_VOLUME_INTERFACE_ID,
                                NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
                                    | NEVA_BLOCK_CAP_QUEUE_RING,
                                102U, &blk0_id) == 0);
    assert(neva_devmgr_register(&mgr, "blk", NEVA_DEVICE_BLOCK,
                                NEVA_BLOCK_VOLUME_INTERFACE_ID,
                                NEVA_BLOCK_CAPS_MASK, 103U, &blk1_id) == 0);
    assert(neva_devmgr_register(&mgr, "gpu", NEVA_DEVICE_GPU,
                                NEVA_DISPLAY_DRIVER_INTERFACE_ID,
                                NEVA_GPU_CAP_VIRGL_3D, 104U, &gpu0_id) == 0);
    assert(net_id != blk0_id && blk0_id != blk1_id && blk1_id != gpu0_id);

    uint32_t reply_handle = NEVA_INVALID_HANDLE;

    // 1. Query count and generation.
    NevaDeviceManagerInfoV1 info = {0};
    NevaServiceInvocation q_call = make_call(
        DEVMGR_RPC_QUERY, &info, sizeof(info));
    assert(neva_devmgr_serve_call(&mgr, &q_call, &reply_handle)
           == NEVA_STATUS_OK);
    assert(info.magic == NEVA_DEVMGR_INFO_MAGIC);
    assert(info.device_count == 4U);
    assert(info.generation == 5U);

    // 2. List all devices.
    struct {
        NevaDeviceManagerListV1 header;
        NevaLogicalDeviceEntryV1 entries[4];
    } list_all = {
        .header = {
            .magic = NEVA_DEVMGR_LIST_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceManagerListV1),
            .expected_generation = info.generation,
            .filter_class = NEVA_DEVICE_OTHER,
            .entry_capacity = 4,
        },
    };
    NevaServiceInvocation l_all = make_call(
        DEVMGR_RPC_LIST, &list_all, sizeof(list_all));
    assert(neva_devmgr_serve_call(&mgr, &l_all, &reply_handle)
           == NEVA_STATUS_OK);
    assert(list_all.header.entry_count == 4U);
    assert(strcmp(list_all.entries[0].name, "net0") == 0);
    assert(strcmp(list_all.entries[1].name, "blk0") == 0);
    assert(strcmp(list_all.entries[2].name, "blk1") == 0);
    assert(strcmp(list_all.entries[3].name, "gpu0") == 0);

    // 3. Filter by class & capability bitmask.
    list_all.header.filter_class = NEVA_DEVICE_BLOCK;
    list_all.header.required_capabilities = NEVA_BLOCK_CAP_FLUSH;
    assert(neva_devmgr_serve_call(&mgr, &l_all, &reply_handle)
           == NEVA_STATUS_OK);
    assert(list_all.header.entry_count == 1U);
    assert(strcmp(list_all.entries[0].name, "blk1") == 0);
    assert(list_all.entries[0].logical_id == blk1_id);

    // 4. Insufficient capacity reports required count.
    list_all.header.filter_class = NEVA_DEVICE_OTHER;
    list_all.header.required_capabilities = 0;
    list_all.header.entry_capacity = 1;
    assert(neva_devmgr_serve_call(&mgr, &l_all, &reply_handle)
           == NEVA_STATUS_LIMIT_REACHED);
    assert(list_all.header.entry_count == 4U);

    // 5. Stale generation rejected.
    list_all.header.entry_capacity = 4;
    list_all.header.expected_generation = 999U;
    assert(neva_devmgr_serve_call(&mgr, &l_all, &reply_handle)
           == NEVA_STATUS_STALE);

    // 6. Open logical device duplicates handle with TRANSFER right.
    NevaDeviceManagerOpenV1 open_req = {
        .magic = NEVA_DEVMGR_OPEN_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(open_req),
        .expected_logical_id = net_id,
        .expected_generation = info.generation,
        .requested_rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT,
    };
    NevaServiceInvocation o_call = make_call(
        DEVMGR_RPC_OPEN, &open_req, sizeof(open_req));
    assert(neva_devmgr_serve_call(&mgr, &o_call, &reply_handle)
           == NEVA_STATUS_OK);
    assert(reply_handle == 500U);
    assert(env.last_dup_src == 101U);
    assert((env.last_dup_rights & HANDLE_RIGHT_TRANSFER) != 0);

    // 7. Reject unknown logical_id, stale generation, and admin rights.
    open_req.expected_logical_id = 9999ULL;
    assert(neva_devmgr_serve_call(&mgr, &o_call, &reply_handle)
           == NEVA_STATUS_NOT_FOUND);

    open_req.expected_logical_id = net_id;
    open_req.expected_generation = 1U;
    assert(neva_devmgr_serve_call(&mgr, &o_call, &reply_handle)
           == NEVA_STATUS_STALE);

    open_req.expected_generation = info.generation;
    open_req.requested_rights = HANDLE_RIGHT_ADMIN;
    assert(neva_devmgr_serve_call(&mgr, &o_call, &reply_handle)
           == NEVA_STATUS_INVALID_ARGUMENT);

    // 8. State transitions (resetting -> online -> offline) bump generation.
    uint32_t prev_gen = mgr.generation;
    assert(neva_devmgr_set_state(&mgr, net_id, NEVA_LDEV_STATE_RESETTING) == 0);
    assert(mgr.generation == prev_gen + 1U);
    assert(neva_devmgr_set_state(&mgr, net_id, NEVA_LDEV_STATE_ONLINE) == 0);
    assert(mgr.generation == prev_gen + 2U);
    assert(neva_devmgr_set_state(&mgr, 9999ULL, NEVA_LDEV_STATE_OFFLINE) == -1);
}

int main(void) {
    test_hardware_matching();
    test_devmgr_registry_and_rpc();
    printf("devd-core host test PASS\n");
    return 0;
}
