#include "vm_object.h"

#include <stddef.h>

#include "user_access.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static SpinLock g_vm_object_identity_lock = { 0 };
static uint64_t g_next_vm_object_id = 1;

static void vm_object_destroy(NevaObject* base) {
    kfree(base);
}

void vm_object_get_info(const VmObject* object, NevaVmObjectInfoV1* info) {
    if (!object || !info) return;
    *info = (NevaVmObjectInfoV1){
        .magic = NEVA_VM_OBJECT_INFO_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*info),
        .flags = object->flags,
        .max_prot = object->max_prot,
        .object_id = object->object_id,
        .generation = object->generation,
        .size_bytes = object->size_bytes,
        .resident_pages = object->resident_pages,
        .pager_id = object->pager_id,
    };
}

static uint64_t vm_object_rpc(NevaObject* base, const NevaMessage* message) {
    if (!base || !message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method != VM_OBJECT_RPC_QUERY) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (message->arg1 != sizeof(NevaVmObjectInfoV1) || message->arg2 != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaVmObjectInfoV1 info;
    vm_object_get_info((const VmObject*)base, &info);
    return copy_to_rpc(message, (uintptr_t)message->arg0,
                       &info, sizeof(info)) == 0
        ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
}

static const INevaObjectVTable vm_object_vtable = {
    .destroy = vm_object_destroy,
    .get_type = NULL,
    .rpc = vm_object_rpc,
};

NevaStatus vm_object_validate_anonymous(uint64_t size_bytes,
                                        VmProt max_prot, uint32_t flags) {
    if (size_bytes == 0 || size_bytes > NEVA_VMO_MAX_SIZE
        || (size_bytes & (USER_PAGE_SIZE - 1)) != 0
        || (flags & ~VM_OBJECT_FLAG_RESIZABLE) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t protection = (uint32_t)max_prot;
    if ((protection & ~VM_PROT_MASK) != 0
        || (protection & VM_PROT_READ) == 0
        || (protection & VM_PROT_EXEC) != 0
        || ((protection & VM_PROT_WRITE) != 0
            && (protection & VM_PROT_READ) == 0)) {
        return (protection & VM_PROT_EXEC) != 0
            ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

VmObject* vm_object_create_anonymous(uint64_t size_bytes,
                                     VmProt max_prot, uint32_t flags) {
    if (vm_object_validate_anonymous(size_bytes, max_prot, flags)
        != NEVA_STATUS_OK) {
        return NULL;
    }
    VmObject* object = (VmObject*)kmalloc(sizeof(VmObject));
    if (!object) return NULL;

    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_object_identity_lock);
    uint64_t object_id = g_next_vm_object_id;
    if (g_next_vm_object_id != 0) g_next_vm_object_id++;
    spinlock_release(&g_vm_object_identity_lock);
    spinlock_irq_restore(irq_state);
    if (object_id == 0) {
        kfree(object);
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    object->object_id = object_id;
    object->generation = 1;
    object->size_bytes = size_bytes;
    object->max_prot = max_prot;
    object->flags = VM_OBJECT_FLAG_ANONYMOUS | flags;
    return object;
}
