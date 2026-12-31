#include "boot_bundle_runtime.h"

#include "boot_bundle_format.h"
#include "boot_bundle_blob.h"
#include "handle.h"
#include "init_manifest.h"
#include "spinlock.h"
#include "user_access.h"
#include "vfs.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct {
    NevaObject base;
    NevaBootBundleView view;
    uint32_t flags;
} BootBundleObject;

typedef struct {
    IFile interface;
    SpinLock lock;
    BootBundleObject* bundle;
    NevaBootArtifactView artifact;
    size_t offset;
} BootArtifactFile;

static int artifact_name_matches(const NevaBootArtifactView* artifact,
                                 const char* name) {
    size_t index = 0;
    while (index < sizeof(artifact->name) && name[index] != '\0') {
        if (artifact->name[index] != name[index]) return 0;
        index++;
    }
    return index < sizeof(artifact->name) && artifact->name[index] == '\0'
        && name[index] == '\0';
}

static void artifact_destroy(NevaObject* object) {
    BootArtifactFile* file = (BootArtifactFile*)object;
    object_release(&file->bundle->base);
    kfree(file);
}

static uint64_t artifact_rpc(NevaObject* object, const NevaMessage* message) {
    BootArtifactFile* file = (BootArtifactFile*)object;
    if (!message) return (uint64_t)-1;
    if (message->method == FILE_RPC_SIZE) return file->artifact.size;
    if (message->method == FILE_RPC_SEEK) {
        if (message->arg0 > file->artifact.size) return (uint64_t)-1;
        uint64_t flags = spinlock_acquire_irqsave(&file->lock);
        file->offset = (size_t)message->arg0;
        size_t pos = file->offset;
        spinlock_release(&file->lock);
        spinlock_irq_restore(flags);
        return pos;
    }
    if (message->method == FILE_RPC_READ) {
        uint64_t flags = spinlock_acquire_irqsave(&file->lock);
        if (file->offset >= file->artifact.size) {
            spinlock_release(&file->lock);
            spinlock_irq_restore(flags);
            return 0;
        }
        size_t start = file->offset;
        size_t remaining = file->artifact.size - start;
        size_t count = (size_t)message->arg1;
        if (count > FILE_RPC_IO_MAX) count = FILE_RPC_IO_MAX;
        if (count > remaining) count = remaining;
        spinlock_release(&file->lock);
        spinlock_irq_restore(flags);

        if (count == 0) return 0;
        const uint8_t* source = file->artifact.bytes + start;
        if (message->caller) {
            if (!rpc_range_accessible(message, (uintptr_t)message->arg0,
                                      count, 1)
                || copy_to_rpc(message, (uintptr_t)message->arg0,
                               source, count) < 0) {
                return (uint64_t)-1;
            }
        } else {
            uint8_t* target = (uint8_t*)(uintptr_t)message->arg0;
            if (!target) return (uint64_t)-1;
            for (size_t index = 0; index < count; index++) {
                target[index] = source[index];
            }
        }
        flags = spinlock_acquire_irqsave(&file->lock);
        size_t next_offset = start + count;
        if (next_offset > file->artifact.size) next_offset = file->artifact.size;
        file->offset = next_offset;
        spinlock_release(&file->lock);
        spinlock_irq_restore(flags);
        return count;
    }
    return (uint64_t)-1;
}

static const IFileVTable artifact_vtable = {
    .base_vtable = {
        .rpc = artifact_rpc,
        .get_type = NULL,
        .destroy = artifact_destroy,
    },
};

int boot_bundle_executable_view(NevaObject* object, const void** bytes, uint32_t* size) {
    if (!object || !bytes || !size || object->type != NEVA_OBJECT_FILE
        || object->vtable != &artifact_vtable.base_vtable) return -1;
    BootArtifactFile* file = (BootArtifactFile*)object;
    if (file->artifact.kind != NEVA_BOOT_ARTIFACT_EXECUTABLE
        || !file->artifact.size || file->artifact.size > NEVA_BOOT_ARTIFACT_MAX_BYTES) return -1;
    *bytes = file->artifact.bytes;
    *size = (uint32_t)file->artifact.size;
    return 0;
}

static uint64_t bundle_open(BootBundleObject* bundle,
                            const NevaMessage* message, uint32_t kind) {
    if (!message->caller || message->arg1 == 0
        || message->arg1 > NEVA_BOOTSTRAP_NAME_MAX) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    char name[NEVA_BOOTSTRAP_NAME_MAX + 1U];
    size_t length = (size_t)message->arg1;
    if (copy_from_rpc(message, name, (uintptr_t)message->arg0, length) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    name[length] = '\0';
    NevaBootArtifactView artifact;
    NevaStatus status = boot_bundle_find(&bundle->view, name, length, &artifact);
    if (status != NEVA_STATUS_OK) return (uint64_t)(int64_t)status;
    if (artifact.kind != kind) {
        return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
    }

    BootArtifactFile* file = (BootArtifactFile*)kmalloc(sizeof(*file));
    if (!file) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    object_init_typed(&file->interface.base,
                      (const INevaObjectVTable*)&artifact_vtable,
                      NEVA_OBJECT_FILE);
    file->bundle = (BootBundleObject*)object_acquire(&bundle->base);
    file->artifact = artifact;
    file->offset = 0;
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC;
    if (kind == NEVA_BOOT_ARTIFACT_EXECUTABLE) {
        rights |= HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_TRANSFER;
    } else if (kind == NEVA_BOOT_ARTIFACT_DATA) {
        rights |= HANDLE_RIGHT_TRANSFER;
    }
    neva_handle_t handle = process_handle_register(
        message->caller, &file->interface.base, rights);
    if (handle == NEVA_INVALID_HANDLE) {
        artifact_destroy(&file->interface.base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t bundle_rpc(NevaObject* object, const NevaMessage* message) {
    BootBundleObject* bundle = (BootBundleObject*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == BOOT_BUNDLE_RPC_OPEN_EXECUTABLE) {
        return bundle_open(bundle, message, NEVA_BOOT_ARTIFACT_EXECUTABLE);
    }
    if (message->method == BOOT_BUNDLE_RPC_OPEN_MANIFEST) {
        return bundle_open(bundle, message, NEVA_BOOT_ARTIFACT_MANIFEST);
    }
    if (message->method == BOOT_BUNDLE_RPC_OPEN_DATA) {
        return bundle_open(bundle, message, NEVA_BOOT_ARTIFACT_DATA);
    }
    if (message->method == BOOT_BUNDLE_RPC_VERIFY) {
        if (message->arg1 != sizeof(NevaBootBundleInfoV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaBootBundleInfoV1 info = {
            .magic = NEVA_BOOT_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .flags = bundle->flags,
            .artifact_count = bundle->view.artifact_count,
            .bundle_id = bundle->view.bundle_id,
            .rollback_index = bundle->view.rollback_index,
        };
        for (size_t index = 0; index < sizeof(info.sha256); index++) {
            info.sha256[index] = bundle->view.descriptor_sha256[index];
        }
        return copy_to_rpc(message, (uintptr_t)message->arg0,
                           &info, sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == BOOT_BUNDLE_RPC_LIST) {
        if (message->arg1 > NEVA_BOOT_ARTIFACT_MAX) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (message->arg1 < bundle->view.artifact_count) {
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        size_t bytes = bundle->view.artifact_count * sizeof(NevaBootArtifactV1);
        if (bytes == 0) return 0;
        NevaBootArtifactV1* records = (NevaBootArtifactV1*)kmalloc(bytes);
        if (!records) {
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        for (uint32_t index = 0; index < bundle->view.artifact_count; index++) {
            NevaBootArtifactView artifact;
            if (boot_bundle_artifact_at(&bundle->view, index, &artifact)
                != NEVA_STATUS_OK) {
                kfree(records);
                return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
            }
            records[index] = (NevaBootArtifactV1){
                .byte_size = artifact.size,
                .kind = artifact.kind,
                .flags = artifact.flags,
            };
            for (size_t offset = 0; offset < sizeof(records[index].name); offset++) {
                records[index].name[offset] = artifact.name[offset];
                records[index].sha256[offset] = artifact.sha256[offset];
            }
        }
        int copied = copy_to_rpc(message, (uintptr_t)message->arg0,
                                 records, bytes);
        kfree(records);
        return copied < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT
            : bundle->view.artifact_count;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable bundle_vtable = {
    .rpc = bundle_rpc,
    .get_type = NULL,
    .destroy = NULL,
};

static int bundle_profile_valid(const NevaBootBundleView* view) {
    static const struct {
        const char* name;
        size_t name_length;
        uint32_t kind;
        uint32_t flags;
    } profile[] = {
        { "init", 4, NEVA_BOOT_ARTIFACT_EXECUTABLE,
          NEVA_BOOT_ARTIFACT_FLAG_REQUIRED | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY },
        { "manifest.base", 13, NEVA_BOOT_ARTIFACT_MANIFEST,
          NEVA_BOOT_ARTIFACT_FLAG_REQUIRED | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY },
        { "rescue", 6, NEVA_BOOT_ARTIFACT_EXECUTABLE,
          NEVA_BOOT_ARTIFACT_FLAG_RECOVERY },
#if NEVA_USB_SERVICE
        { "usbcheck", 8, NEVA_BOOT_ARTIFACT_EXECUTABLE,
          NEVA_BOOT_ARTIFACT_FLAG_REQUIRED | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY },
#endif
    };
    for (size_t index = 0; index < sizeof(profile) / sizeof(profile[0]); index++) {
        NevaBootArtifactView artifact;
        if (boot_bundle_find(view, profile[index].name,
                             profile[index].name_length, &artifact)
                != NEVA_STATUS_OK
            || artifact.kind != profile[index].kind
            || artifact.flags != profile[index].flags) {
            return 0;
        }
    }

    NevaBootArtifactView manifest_artifact;
    if (boot_bundle_find(view, "manifest.base", 13, &manifest_artifact)
            != NEVA_STATUS_OK) {
        return 0;
    }
    InitManifest* manifest = (InitManifest*)kmalloc(sizeof(*manifest));
    if (!manifest) return 0;
    if (init_manifest_parse(manifest_artifact.bytes, manifest_artifact.size,
                            manifest) != INIT_STATUS_OK) {
        kfree(manifest);
        return 0;
    }
    int valid = 1;
    for (uint16_t index = 0; index < manifest->unit_count; index++) {
        const InitUnit* unit = &manifest->units[index];
        if (unit->kind != INIT_UNIT_SERVICE) continue;
        const char* name = init_manifest_string(manifest, unit->executable);
        NevaBootArtifactView executable;
        if (!name || boot_bundle_find(view, name, unit->executable.length,
                                      &executable) != NEVA_STATUS_OK
            || executable.kind != NEVA_BOOT_ARTIFACT_EXECUTABLE
            || executable.flags != (NEVA_BOOT_ARTIFACT_FLAG_REQUIRED
                                     | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY)) {
            valid = 0;
            break;
        }
    }
    kfree(manifest);
    return valid;
}

static SpinLock g_boot_bundle_rollback_lock = { 0 };
static uint64_t g_boot_bundle_rollback_floor = 0;

uint64_t boot_bundle_rollback_floor(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_boot_bundle_rollback_lock);
    uint64_t floor = g_boot_bundle_rollback_floor;
    spinlock_release(&g_boot_bundle_rollback_lock);
    spinlock_irq_restore(flags);
    return floor;
}

NevaObject* boot_bundle_init_embedded(void) {
    BootBundleObject* bundle = (BootBundleObject*)kmalloc(sizeof(*bundle));
    if (!bundle) return NULL;
    NevaBootBundleView view = { 0 };
    if (boot_bundle_validate(neva_boot_bundle_blob, neva_boot_bundle_blob_len,
                             NEVA_BOOT_TRUST_EMBEDDED,
                             0, NULL, NULL, &view) != NEVA_STATUS_OK
        || !bundle_profile_valid(&view)) {
        kfree(bundle);
        return NULL;
    }
    object_init_typed(&bundle->base, &bundle_vtable,
                      NEVA_OBJECT_BOOT_BUNDLE);
    bundle->view = view;
    bundle->flags = 0;
    object_acquire(&bundle->base); // Kernel-image lifetime ownership.
    return &bundle->base;
}

__attribute__((used))
NevaObject* boot_bundle_init_external(const void* bytes, size_t size,
                                      const NevaBootKeyStore* key_store,
                                      uint64_t minimum_rollback_index) {
    if (!bytes || size == 0 || !key_store || !key_store->keys
        || key_store->key_count == 0) {
        return NULL;
    }

    uint64_t floor = boot_bundle_rollback_floor();
    uint64_t effective_floor = minimum_rollback_index > floor
        ? minimum_rollback_index : floor;

    BootBundleObject* bundle = (BootBundleObject*)kmalloc(sizeof(*bundle));
    if (!bundle) return NULL;
    NevaBootBundleView view = { 0 };
    NevaStatus status = boot_bundle_validate(
        bytes, size, NEVA_BOOT_TRUST_EXTERNAL, effective_floor,
        boot_bundle_verify_ed25519, (void*)key_store, &view);
    if (status != NEVA_STATUS_OK || !bundle_profile_valid(&view)) {
        kfree(bundle);
        return NULL;
    }

    // Enforce monotonic anti-rollback commit atomically against concurrent callers.
    uint64_t irq_flags = spinlock_acquire_irqsave(&g_boot_bundle_rollback_lock);
    if (view.rollback_index < g_boot_bundle_rollback_floor) {
        spinlock_release(&g_boot_bundle_rollback_lock);
        spinlock_irq_restore(irq_flags);
        kfree(bundle);
        return NULL;
    }
    if (view.rollback_index > g_boot_bundle_rollback_floor) {
        g_boot_bundle_rollback_floor = view.rollback_index;
    }
    spinlock_release(&g_boot_bundle_rollback_lock);
    spinlock_irq_restore(irq_flags);

    object_init_typed(&bundle->base, &bundle_vtable,
                      NEVA_OBJECT_BOOT_BUNDLE);
    bundle->view = view;
    bundle->flags = NEVA_BOOT_BUNDLE_FLAG_EXTERNAL;
    object_acquire(&bundle->base);
    return &bundle->base;
}

int boot_bundle_kernel_artifact(NevaObject* object, const char* name,
                                uint32_t expected_kind,
                                const uint8_t** bytes, size_t* size) {
    if (!object || object->type != NEVA_OBJECT_BOOT_BUNDLE || !name
        || !bytes || !size) {
        return -1;
    }
    BootBundleObject* bundle = (BootBundleObject*)object;
    size_t length = 0;
    while (name[length] != '\0' && length <= NEVA_BOOTSTRAP_NAME_MAX) length++;
    NevaBootArtifactView artifact;
    if (length == 0 || length > NEVA_BOOTSTRAP_NAME_MAX
        || boot_bundle_find(&bundle->view, name, length, &artifact)
               != NEVA_STATUS_OK
        || artifact.kind != expected_kind
        || !artifact_name_matches(&artifact, name)) {
        return -1;
    }
    *bytes = artifact.bytes;
    *size = artifact.size;
    return 0;
}

int boot_bundle_corruption_self_test(void) {
    uint8_t* copy = (uint8_t*)kmalloc(neva_boot_bundle_blob_len);
    if (!copy) return -1;
    for (size_t index = 0; index < neva_boot_bundle_blob_len; index++) {
        copy[index] = neva_boot_bundle_blob[index];
    }
    uint64_t payload_offset = 0;
    for (uint32_t index = 0; index < 8; index++) {
        payload_offset |= (uint64_t)copy[40U + index] << (index * 8U);
    }
    if (payload_offset >= neva_boot_bundle_blob_len) {
        kfree(copy);
        return -1;
    }
    copy[payload_offset] ^= 0x80U;
    NevaBootBundleView view = { 0 };
    NevaStatus status = boot_bundle_validate(
        copy, neva_boot_bundle_blob_len, NEVA_BOOT_TRUST_EMBEDDED,
        0, NULL, NULL, &view);
    kfree(copy);
    return status == NEVA_STATUS_IO && view.bytes == NULL
            && view.artifact_count == 0
        ? 0 : -1;
}
