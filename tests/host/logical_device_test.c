#include "device_abi.h"
#include "logical_device.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_hardware_id_encoding(void) {
    const NevaHardwareBus buses[] = {
        NEVA_BUS_UNKNOWN,
        NEVA_BUS_PLATFORM,
        NEVA_BUS_VIRTIO_MMIO,
        NEVA_BUS_PCI,
        NEVA_BUS_USB,
        NEVA_BUS_VIRTUAL,
    };
    const uint32_t codes[] = {0U, 1U, 0x001234U, 0x00FFFFFFU};

    for (size_t b = 0; b < sizeof(buses) / sizeof(buses[0]); b++) {
        for (size_t c = 0; c < sizeof(codes) / sizeof(codes[0]); c++) {
            uint32_t id = NEVA_HARDWARE_ID(buses[b], codes[c]);
            assert(NEVA_HARDWARE_BUS(id) == (uint32_t)buses[b]);
            assert(NEVA_HARDWARE_CODE(id) == codes[c]);
        }
    }

    // Values wider than 8-bit bus / 24-bit code truncate cleanly without bleed.
    uint32_t masked = NEVA_HARDWARE_ID(0x102U, 0x12345678U);
    assert(NEVA_HARDWARE_BUS(masked) == 0x02U);
    assert(NEVA_HARDWARE_CODE(masked) == 0x345678U);
}

static void test_well_known_hardware_ids(void) {
    const uint32_t ids[] = {
        NEVA_HW_ID_VIRTIO_NET,
        NEVA_HW_ID_VIRTIO_BLK,
        NEVA_HW_ID_VIRTIO_GPU,
        NEVA_HW_ID_VIRTIO_INPUT,
        NEVA_HW_ID_VIRTIO_SND,
        NEVA_HW_ID_VIRTIO_GPU_PCI,
        NEVA_HW_ID_VIRTIO_SND_PCI,
        NEVA_HW_ID_RK3588_SDMMC,
        NEVA_HW_ID_RK3588_USB,
        NEVA_HW_ID_RAM_DISK,
    };

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        for (size_t j = i + 1U; j < sizeof(ids) / sizeof(ids[0]); j++) {
            assert(ids[i] != ids[j]);
        }
    }

    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_NET) == NEVA_BUS_VIRTIO_MMIO);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_NET) == 1U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_BLK) == NEVA_BUS_VIRTIO_MMIO);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_BLK) == 2U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_GPU) == NEVA_BUS_VIRTIO_MMIO);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_GPU) == 16U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_INPUT) == NEVA_BUS_VIRTIO_MMIO);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_INPUT) == 18U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_SND) == NEVA_BUS_VIRTIO_MMIO);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_SND) == 25U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_VIRTIO_SND_PCI) == NEVA_BUS_PCI);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_VIRTIO_SND_PCI) == 0x1059U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_RK3588_SDMMC) == NEVA_BUS_PLATFORM);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_RK3588_SDMMC) == 1U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_RK3588_USB) == NEVA_BUS_PLATFORM);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_RK3588_USB) == 2U);
    assert(NEVA_HARDWARE_BUS(NEVA_HW_ID_RAM_DISK) == NEVA_BUS_VIRTUAL);
    assert(NEVA_HARDWARE_CODE(NEVA_HW_ID_RAM_DISK) == 1U);
}

static void assert_disjoint_mask(const uint64_t* bits, size_t count,
                                 uint64_t expected_mask) {
    uint64_t combined = 0;
    for (size_t i = 0; i < count; i++) {
        assert(bits[i] != 0);
        assert((combined & bits[i]) == 0);
        combined |= bits[i];
    }
    assert(combined == expected_mask);
}

static void test_capability_bitmasks(void) {
    const uint64_t net_bits[] = {
        NEVA_NET_CAP_PACKET_RING,
        NEVA_NET_CAP_LINK_STATE,
        NEVA_NET_CAP_MAC_ADDRESS,
    };
    const uint64_t block_bits[] = {
        NEVA_BLOCK_CAP_READ,
        NEVA_BLOCK_CAP_WRITE,
        NEVA_BLOCK_CAP_FLUSH,
        NEVA_BLOCK_CAP_DISCARD,
        NEVA_BLOCK_CAP_QUEUE_RING,
    };
    const uint64_t display_bits[] = {
        NEVA_DISPLAY_CAP_FRAMEBUFFER,
        NEVA_DISPLAY_CAP_MODESET,
        NEVA_DISPLAY_CAP_PAGE_FLIP,
        NEVA_DISPLAY_CAP_CURSOR,
    };
    const uint64_t input_bits[] = {
        NEVA_INPUT_CAP_KEY,
        NEVA_INPUT_CAP_POINTER_REL,
        NEVA_INPUT_CAP_POINTER_ABS,
        NEVA_INPUT_CAP_WHEEL,
    };
    const uint64_t gpu_bits[] = {
        NEVA_GPU_CAP_VIRGL_3D,
        NEVA_GPU_CAP_VENUS,
        NEVA_GPU_CAP_VIDEO,
    };
    const uint64_t audio_bits[] = {
        NEVA_AUDIO_CAP_PLAYBACK,
        NEVA_AUDIO_CAP_CAPTURE,
        NEVA_AUDIO_CAP_PCM_RING,
        NEVA_AUDIO_CAP_VOLUME,
    };

    assert_disjoint_mask(net_bits, sizeof(net_bits) / sizeof(net_bits[0]),
                         NEVA_NET_CAPS_MASK);
    assert_disjoint_mask(block_bits,
                         sizeof(block_bits) / sizeof(block_bits[0]),
                         NEVA_BLOCK_CAPS_MASK);
    assert_disjoint_mask(display_bits,
                         sizeof(display_bits) / sizeof(display_bits[0]),
                         NEVA_DISPLAY_CAPS_MASK);
    assert_disjoint_mask(input_bits,
                         sizeof(input_bits) / sizeof(input_bits[0]),
                         NEVA_INPUT_CAPS_MASK);
    assert_disjoint_mask(gpu_bits,
                         sizeof(gpu_bits) / sizeof(gpu_bits[0]),
                         NEVA_GPU_CAPS_MASK);
    assert_disjoint_mask(audio_bits,
                         sizeof(audio_bits) / sizeof(audio_bits[0]),
                         NEVA_AUDIO_CAPS_MASK);
}

static void test_logical_device_structs(void) {
    NevaDeviceManagerInfoV1 info = {
        .magic = NEVA_DEVMGR_INFO_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .generation = 2,
        .device_count = 3,
        .maximum_devices = NEVA_LOGICAL_DEVICE_MAX,
        .flags = 0,
    };
    assert(info.magic == NEVA_DEVMGR_INFO_MAGIC);
    assert(info.reserved0 == 0);
    assert(info.reserved1 == 0);

    NevaDeviceManagerListV1 list = {
        .magic = NEVA_DEVMGR_LIST_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(list),
        .expected_generation = 2,
        .filter_class = NEVA_DEVICE_NETWORK,
        .required_capabilities = NEVA_NET_CAP_PACKET_RING,
        .start_index = 0,
        .entry_capacity = 4,
        .entry_count = 1,
    };
    assert(list.filter_class == NEVA_DEVICE_NETWORK);
    assert(list.required_capabilities == NEVA_NET_CAP_PACKET_RING);
    assert(list.reserved0 == 0);
    assert(list.reserved1 == 0);

    NevaLogicalDeviceEntryV1 entry = {0};
    memcpy(entry.name, "net0", 5);
    entry.logical_id = 0x1001ULL;
    entry.interface_id = NEVA_LOGICAL_DEVICE_INTERFACE_ID;
    entry.capabilities = NEVA_NET_CAPS_MASK;
    entry.device_class = NEVA_DEVICE_NETWORK;
    entry.state = NEVA_LDEV_STATE_ONLINE;
    entry.generation = 2;
    assert(strcmp(entry.name, "net0") == 0);
    assert(entry.logical_id == 0x1001ULL);
    assert(entry.reserved == 0);

    NevaDeviceManagerOpenV1 open_req = {
        .magic = NEVA_DEVMGR_OPEN_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(open_req),
        .expected_logical_id = 0x1001ULL,
        .expected_generation = 2,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
    };
    assert(open_req.expected_logical_id == 0x1001ULL);
    assert(open_req.reserved0 == 0);
    assert(open_req.reserved1 == 0);

    NevaLogicalDeviceInfoV1 ldev = {
        .magic = NEVA_LOGICAL_DEVICE_INFO_MAGIC,
        .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
        .size = sizeof(ldev),
        .logical_id = 0x1001ULL,
        .interface_id = NEVA_LOGICAL_DEVICE_INTERFACE_ID,
        .capabilities = NEVA_NET_CAPS_MASK,
        .device_class = NEVA_DEVICE_NETWORK,
        .state = NEVA_LDEV_STATE_ONLINE,
        .generation = 2,
    };
    memcpy(ldev.name, "net0", 5);
    assert(ldev.magic == NEVA_LOGICAL_DEVICE_INFO_MAGIC);
    assert(strcmp(ldev.name, "net0") == 0);
    assert(ldev.reserved == 0);
}

int main(void) {
    test_hardware_id_encoding();
    test_well_known_hardware_ids();
    test_capability_bitmasks();
    test_logical_device_structs();
    printf("logical-device host test PASS\n");
    return 0;
}
