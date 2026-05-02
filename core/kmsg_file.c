#include "kmsg.h"
#include "object.h"
#include "handle.h"
#include <stddef.h>
#include <stdint.h>

// Kernel object that exposes the kmsg ring buffer as a readable IFile-like
// object. Each open() creates a new instance with read_offset = 0.

extern void* kmalloc(size_t size);

typedef struct {
    NevaObject base;
    size_t     read_offset;
} KMsgFile;

static uint64_t kmsg_file_rpc(NevaObject* self, const NevaMessage* msg) {
    KMsgFile* f = (KMsgFile*)self;

    switch (msg->method) {
    case 1: { // READ(buf, max_size)
        char* buf = (char*)msg->arg0;
        uint32_t max_size = (uint32_t)msg->arg1;
        if (!buf || max_size == 0) return 0;

        size_t n = kmsg_read(buf, (size_t)max_size, f->read_offset);
        f->read_offset += n;
        return (uint64_t)n;
    }
    case 4: // SIZE — total bytes written
        return (uint64_t)kmsg_total_written();
    }

    return (uint64_t)-1;
}

static void kmsg_file_destroy(NevaObject* self) {
    // KMsgFile is kmalloc'd — free it
    // We can't call kfree here since it may not exist yet.
    // For now, ref counting handles lifecycle; memory is small.
    (void)self;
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

    object_init(&f->base, &kmsg_file_vtable);
    f->read_offset = 0;

    return handle_register(&f->base);
}
