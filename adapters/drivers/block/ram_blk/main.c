#include "libneva.h"

#include "boot_bundle.h"
#include "ram_blk.h"

static NevaRamBlk g_ram;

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
        neva_log_err("DRV_RAM_BLK: missing image");
        sys_exit(1);
    }
    uint64_t image_size = sys_rpc(image, FILE_RPC_SIZE, 0, 0);
    if (image_size == (uint64_t)-1 || image_size < 512U
        || (image_size % 512U) != 0
        || image_size > NEVA_BOOT_ARTIFACT_MAX_BYTES) {
        neva_log_err("DRV_RAM_BLK: invalid image size");
        sys_exit(1);
    }
    // Reserve lazy demand-zero COW backing space without eagerly copying the
    // BootBundle image; unmodified sectors stream directly from the BootBundle
    // artifact, eliminating both the boot copy stall and up to 16 MiB RAM dup.
    size_t map_bytes = (size_t)((image_size + 4095U) & ~4095ULL);
    uint8_t* backing = (uint8_t*)sys_mmap(
        NULL, map_bytes, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
        NEVA_INVALID_HANDLE, 0);
    if (!backing || backing == NEVA_MAP_FAILED) {
        neva_log_err("DRV_RAM_BLK: mmap failed");
        sys_exit(1);
    }

    if (neva_ram_blk_init_lazy(&g_ram, backing, image,
                               (size_t)image_size, 1ULL) < 0) {
        sys_exit(1);
    }
    neva_log_ok("DRV_RAM_BLK: ready");
    if (neva_block_port_run_service(&g_neva_ram_blk_ops, &g_ram, "blk0") < 0) {
        sys_exit(1);
    }
}
