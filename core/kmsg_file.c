#include "kmsg.h"
#include "object.h"
#include "vfs.h"
#include "handle.h"
#include "user_access.h"
#include <stddef.h>
#include <stdint.h>

// Kernel object that exposes the kmsg ring buffer as a readable IFile-like
// object. Each open() creates a new instance with read_offset = 0.

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

typedef struct {
    NevaObject base;
    size_t     read_offset;
} KMsgFile;

static uint64_t kmsg_file_rpc(NevaObject* self, const NevaMessage* msg) {
    KMsgFile* f = (KMsgFile*)self;

    switch (msg->method) {
    case FILE_RPC_READ: {
        uint32_t max_size = (uint32_t)msg->arg1;
        if (max_size == 0) return 0;

        // Keep read_offset aligned with the live ring window after wraparound
        // so consecutive reads never stall re-reading the same oldest slice.
        size_t total = kmsg_total_written();
        if (total > 16384U) {
            size_t oldest = total - 16384U;
            if (f->read_offset < oldest) f->read_offset = oldest;
        }

        if (msg->caller) {
            if (max_size > FILE_RPC_IO_MAX) max_size = FILE_RPC_IO_MAX;
            if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, max_size, 1)) {
                return (uint64_t)-1;
            }
            char stack_buf[512];
            char* heap_buf = NULL;
            char* data = stack_buf;
            if (max_size > sizeof(stack_buf)) {
                heap_buf = (char*)kmalloc((size_t)max_size);
                if (!heap_buf) return (uint64_t)-1;
                data = heap_buf;
            }
            size_t n = kmsg_read(data, (size_t)max_size, f->read_offset);
            int copy_rc = copy_to_rpc(msg, (uintptr_t)msg->arg0, data, n);
            if (heap_buf) kfree(heap_buf);
            if (copy_rc < 0) return (uint64_t)-1;
            f->read_offset += n;
            return (uint64_t)n;
        }

        char* buf = (char*)msg->arg0;
        if (!buf) return 0;
        size_t n = kmsg_read(buf, (size_t)max_size, f->read_offset);
        f->read_offset += n;
        return (uint64_t)n;
    }
    case FILE_RPC_SIZE:
        return (uint64_t)kmsg_total_written();
    }

    return (uint64_t)-1;
}

static void kmsg_file_destroy(NevaObject* self) {
    kfree(self);
}

static const INevaObjectVTable kmsg_file_vtable = {
    .rpc      = kmsg_file_rpc,
    .get_type = NULL,
    .destroy  = kmsg_file_destroy,
};

// Create a new KMsgFile object and register it in the global handle table.
// Returns the handle ID, or 0 on failure.
uint32_t kmsg_file_open(void) {
    KMsgFile* f = (KMsgFile*)kmalloc(sizeof(KMsgFile));
    if (!f) return 0;

    object_init_typed(&f->base, &kmsg_file_vtable, NEVA_OBJECT_FILE);
    f->read_offset = 0;

    return handle_register_owned(&f->base);
}
