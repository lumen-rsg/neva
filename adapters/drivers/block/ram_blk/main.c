#include "libneva.h"

#include "boot_bundle.h"
#include "ram_blk.h"

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static uint32_t open_image_handle(void) {
    uint32_t direct = startup_handle("image", NEVA_OBJECT_TYPE_FILE);
    if (direct != NEVA_INVALID_HANDLE) return direct;

    uint32_t bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    if (!bundle) return NEVA_INVALID_HANDLE;

    const char artifact_name[] = "rootfs.img";
    int64_t handle = (int64_t)sys_rpc(
        bundle, BOOT_BUNDLE_RPC_OPEN_DATA,
        (uint64_t)(uintptr_t)artifact_name, sizeof(artifact_name) - 1U);
    return handle > 0 && handle <= UINT32_MAX ? (uint32_t)handle
                                              : NEVA_INVALID_HANDLE;
}

void main(void) {
    uint32_t image = open_image_handle();
    if (!image) {
        neva_println("DRV_RAM_BLK: missing image");
        sys_exit(1);
    }
    uint64_t image_size = sys_rpc(image, FILE_RPC_SIZE, 0, 0);
    if (image_size == (uint64_t)-1 || image_size < 512U
        || (image_size % 512U) != 0
        || image_size > NEVA_BOOT_ARTIFACT_MAX_BYTES) {
        neva_println("DRV_RAM_BLK: invalid image size");
        sys_exit(1);
    }
    size_t map_bytes = (size_t)((image_size + 4095U) & ~4095ULL);
    uint8_t* backing = (uint8_t*)sys_mmap(
        NULL, map_bytes, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
        NEVA_INVALID_HANDLE, 0);
    if (!backing || backing == NEVA_MAP_FAILED) {
        neva_println("DRV_RAM_BLK: mmap failed");
        sys_exit(1);
    }

    static uint8_t chunk_buf[FILE_RPC_IO_MAX];
    size_t offset = 0;
    while (offset < (size_t)image_size) {
        size_t chunk = (size_t)image_size - offset;
        if (chunk > sizeof(chunk_buf)) chunk = sizeof(chunk_buf);
        uint64_t got = sys_rpc(
            image, FILE_RPC_READ,
            (uint64_t)(uintptr_t)chunk_buf, chunk);
        if (got == (uint64_t)-1 || got == 0 || got > chunk) {
            neva_println("DRV_RAM_BLK: image read failed");
            sys_exit(1);
        }
        memcpy(backing + offset, chunk_buf, (size_t)got);
        offset += (size_t)got;
    }
    (void)sys_handle_close(image);

    NevaRamBlk ram;
    if (neva_ram_blk_init(&ram, backing, (size_t)image_size, 1ULL) < 0) {
        sys_exit(1);
    }
    neva_println("DRV_RAM_BLK: ready");
    if (neva_block_port_run_service(&g_neva_ram_blk_ops, &ram, "blk0") < 0) {
        sys_exit(1);
    }
}
