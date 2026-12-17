#include "byte_stream.h"
#include "../ports/byte_stream.h"
#include "event.h"
#include "fault_access.h"
#include "handle.h"
#include "physical_access.h"
#include "spinlock.h"
#include "user_access.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
extern void* memcpy(void* dest, const void* src, size_t n);
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct {
    NevaObject* object;
    uint32_t rights;
    uint64_t tag;
    uint64_t attach_pos;
} ByteStreamHandleItem;

typedef struct {
    SpinLock lock;
    uint32_t head;
    uint32_t count;
    uint64_t read_pos;
    uint64_t write_pos;
    uint32_t handle_head;
    uint32_t handle_count;
    uint32_t staged_count;
    uint8_t reader_alive;
    uint8_t writer_alive;
    NevaEvent* change;
    uint8_t bytes[NEVA_BYTE_STREAM_CAPACITY];
    ByteStreamHandleItem handles[NEVA_BYTE_STREAM_HANDLE_CAP];
} ByteStream;

typedef struct {
    NevaObject base;
    ByteStream* stream;
} ByteStreamEndpoint;

static void stream_unlock(ByteStream* stream, uint64_t flags) {
    spinlock_release(&stream->lock);
    spinlock_irq_restore(flags);
}

static NevaEvent* stream_changed_locked(ByteStream* stream) {
    NevaEvent* event = stream->change;
    stream->change = NULL;
    return event;
}

static void stream_notify(NevaEvent* event) {
    // Never acquire the scheduler lock while holding a stream lock. Completion
    // is persistent and broadcasts, including to waiters admitted after death.
    if (!event) return;
    (void)event_complete(event, NEVA_STATUS_OK);
    object_release(&event->base);
}

static int stream_handle_ready_locked(const ByteStream* stream) {
    if (stream->handle_count == 0) return 0;
    uint64_t pos = stream->handles[stream->handle_head].attach_pos;
    return pos < stream->read_pos
        || (stream->count == 0 && pos == stream->read_pos);
}

static void stream_endpoint_destroy(NevaObject* object) {
    ByteStream* stream = ((ByteStreamEndpoint*)object)->stream;
    NevaObject* drained[NEVA_BYTE_STREAM_HANDLE_CAP];
    uint32_t drained_count = 0;
    uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
    if (object->type == NEVA_OBJECT_BYTE_STREAM_READER) {
        stream->reader_alive = 0;
        uint32_t total = stream->handle_count + stream->staged_count;
        for (uint32_t i = 0; i < total; i++) {
            uint32_t idx = (stream->handle_head + i) % NEVA_BYTE_STREAM_HANDLE_CAP;
            drained[drained_count++] = stream->handles[idx].object;
        }
        stream->handle_head =
            (stream->handle_head + total) % NEVA_BYTE_STREAM_HANDLE_CAP;
        stream->handle_count = 0;
        stream->staged_count = 0;
    } else {
        stream->writer_alive = 0;
        while (stream->staged_count > 0) {
            stream->staged_count--;
            uint32_t idx = (stream->handle_head + stream->handle_count + stream->staged_count)
                % NEVA_BYTE_STREAM_HANDLE_CAP;
            drained[drained_count++] = stream->handles[idx].object;
        }
    }
    int dead = !stream->reader_alive && !stream->writer_alive;
    NevaEvent* event = stream_changed_locked(stream);
    stream_unlock(stream, flags);
    stream_notify(event);
    for (uint32_t i = 0; i < drained_count; i++) {
        object_release(drained[i]);
    }
    // No access to stream after unlocking unless both endpoint lifetimes ended.
    if (dead) kfree(stream);
    kfree(object);
}

static uint64_t stream_rpc(NevaObject* object, const NevaMessage* msg) {
    ByteStream* stream = ((ByteStreamEndpoint*)object)->stream;
    int reader = object->type == NEVA_OBJECT_BYTE_STREAM_READER;
    if (msg->method == BYTE_STREAM_RPC_DUP_CHANGE_EVENT) {
        if (!msg->caller || msg->arg0 || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        if (!stream->change) {
            stream->change = event_create(0, 1);
            if (stream->change) object_acquire(&stream->change->base);
        }
        NevaEvent* event = stream->change;
        if (event) object_acquire(&event->base);
        stream_unlock(stream, flags);
        if (!event) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        neva_handle_t handle = process_handle_register(msg->caller, &event->base, HANDLE_RIGHT_READ);
        object_release(&event->base);
        return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (msg->method == BYTE_STREAM_RPC_QUERY) {
        if (msg->arg0 || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        uint32_t bits = 0;
        if (reader) {
            if (stream->count > 0) bits |= NEVA_BYTE_STREAM_READABLE;
            if (stream_handle_ready_locked(stream)) bits |= NEVA_BYTE_STREAM_HANDLE_READY;
            if (stream->count > 0 && stream->handle_count > 0
                && stream->handles[stream->handle_head].attach_pos == stream->read_pos) {
                bits |= NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY;
            }
            if (!stream->writer_alive) bits |= NEVA_BYTE_STREAM_PEER_CLOSED;
        } else {
            if (!stream->reader_alive) bits |= NEVA_BYTE_STREAM_PEER_CLOSED;
            else if (NEVA_BYTE_STREAM_CAPACITY - stream->count >= NEVA_BYTE_STREAM_IO_MAX) {
                bits |= NEVA_BYTE_STREAM_WRITABLE;
            }
        }
        stream_unlock(stream, flags);
        return (uint64_t)bits;
    }
    if (msg->method == BYTE_STREAM_RPC_READABLE_BYTES) {
        if (!reader) return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        if (msg->arg0 || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        uint32_t count = stream->count;
        stream_unlock(stream, flags);
        return (uint64_t)count;
    }
    if (msg->method == BYTE_STREAM_RPC_SEND_HANDLE
        || msg->method == BYTE_STREAM_RPC_STAGE_HANDLE) {
        if (reader) return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        if (!msg->caller || msg->arg0 == 0 || msg->arg0 > UINT32_MAX || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        int staged = msg->method == BYTE_STREAM_RPC_STAGE_HANDLE;
        uint32_t rights = 0;
        NevaObject* target = process_handle_acquire(
            msg->caller, (neva_handle_t)msg->arg0, HANDLE_RIGHT_TRANSFER,
            &rights);
        if (!target) return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;

        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        NevaStatus status;
        NevaEvent* event = NULL;
        if (!stream->reader_alive) {
            status = NEVA_STATUS_PEER_CLOSED;
        } else if (!staged && stream->staged_count != 0) {
            status = NEVA_STATUS_BUSY;
        } else if (stream->handle_count + stream->staged_count >= NEVA_BYTE_STREAM_HANDLE_CAP) {
            status = NEVA_STATUS_WOULD_BLOCK;
        } else if (staged) {
            uint32_t tail = (stream->handle_head + stream->handle_count + stream->staged_count)
                % NEVA_BYTE_STREAM_HANDLE_CAP;
            stream->handles[tail] = (ByteStreamHandleItem){
                .object = target,
                .rights = rights,
                .tag = msg->arg1,
                .attach_pos = 0,
            };
            stream->staged_count++;
            status = NEVA_STATUS_OK;
        } else {
            uint32_t tail = (stream->handle_head + stream->handle_count)
                % NEVA_BYTE_STREAM_HANDLE_CAP;
            stream->handles[tail] = (ByteStreamHandleItem){
                .object = target,
                .rights = rights,
                .tag = msg->arg1,
                .attach_pos = stream->write_pos,
            };
            stream->handle_count++;
            status = NEVA_STATUS_OK;
            event = stream_changed_locked(stream);
        }
        stream_unlock(stream, flags);
        if (status != NEVA_STATUS_OK) {
            object_release(target);
            return (uint64_t)(int64_t)status;
        }
        stream_notify(event);
        return (uint64_t)(int64_t)NEVA_STATUS_OK;
    }
    if (msg->method == BYTE_STREAM_RPC_DISCARD_STAGED) {
        if (reader) return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        if (msg->arg0 || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* discarded[NEVA_BYTE_STREAM_HANDLE_CAP];
        uint32_t discarded_count = 0;
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        while (stream->staged_count > 0) {
            stream->staged_count--;
            uint32_t idx = (stream->handle_head + stream->handle_count + stream->staged_count)
                % NEVA_BYTE_STREAM_HANDLE_CAP;
            discarded[discarded_count++] = stream->handles[idx].object;
        }
        stream_unlock(stream, flags);
        for (uint32_t i = 0; i < discarded_count; i++) {
            object_release(discarded[i]);
        }
        return (uint64_t)(int64_t)NEVA_STATUS_OK;
    }
    if (msg->method == BYTE_STREAM_RPC_RECV_HANDLE) {
        if (!reader) return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        if (!msg->caller || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        if (!stream_handle_ready_locked(stream)) {
            int64_t empty_status = (stream->writer_alive || stream->count > 0)
                ? NEVA_STATUS_WOULD_BLOCK : 0;
            stream_unlock(stream, flags);
            return (uint64_t)empty_status;
        }
        ByteStreamHandleItem item = stream->handles[stream->handle_head];
        stream->handle_head =
            (stream->handle_head + 1U) % NEVA_BYTE_STREAM_HANDLE_CAP;
        stream->handle_count--;
        NevaEvent* event = stream_changed_locked(stream);
        stream_unlock(stream, flags);
        stream_notify(event);

        neva_handle_t received = process_handle_register(
            msg->caller, item.object, item.rights);
        object_release(item.object);
        if (!received) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        if (msg->arg0 != 0
            && copy_to_rpc(msg, (uintptr_t)msg->arg0, &item.tag,
                           sizeof(item.tag)) != 0) {
            (void)process_handle_release(msg->caller, received);
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        return (uint64_t)received;
    }
    if (msg->method != (reader ? BYTE_STREAM_RPC_READ : BYTE_STREAM_RPC_WRITE)) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (msg->arg1 > NEVA_BYTE_STREAM_IO_MAX || msg->arg2) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t size = (uint32_t)msg->arg1;
    if (!size) return 0;
    uintptr_t io_pages[2] = { 0 };
    size_t first = MMU_PAGE_SIZE - (msg->arg0 & (MMU_PAGE_SIZE - 1));
    if (first > size) first = size;
    // Resolve demand paging and COW BEFORE the stream lock. The current
    // process owns its address space throughout this synchronous RPC.
    if (!rpc_range_accessible(msg, msg->arg0, size, reader ? 1 : 0)) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (msg->caller) {
        int write_access = reader ? 1 : 0;
        if (mmu_translate_user(msg->caller->address_space, msg->arg0,
                               write_access, &io_pages[0]) < 0
            || (first < size && mmu_translate_user(
                    msg->caller->address_space, msg->arg0 + first,
                    write_access, &io_pages[1]) < 0)) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        io_pages[0] = (uintptr_t)physical_to_kernel(io_pages[0]);
        if (first < size) io_pages[1] = (uintptr_t)physical_to_kernel(io_pages[1]);
    } else {
        io_pages[0] = msg->arg0;
        io_pages[1] = msg->arg0 + first;
    }

    uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
    int64_t result;
    NevaEvent* event = NULL;
    if (reader) {
        if (!stream->count) {
            result = stream->writer_alive ? NEVA_STATUS_WOULD_BLOCK : 0;
        } else {
            if (size > stream->count) size = stream->count;
            if (stream->handle_count > 0) {
                uint64_t front_pos = stream->handles[stream->handle_head].attach_pos;
                if (front_pos > stream->read_pos) {
                    uint64_t until_front = front_pos - stream->read_pos;
                    if ((uint64_t)size > until_front) size = (uint32_t)until_front;
                } else {
                    for (uint32_t i = 1; i < stream->handle_count; i++) {
                        uint32_t idx = (stream->handle_head + i) % NEVA_BYTE_STREAM_HANDLE_CAP;
                        uint64_t next_pos = stream->handles[idx].attach_pos;
                        if (next_pos > stream->read_pos) {
                            uint64_t until_next = next_pos - stream->read_pos;
                            if ((uint64_t)size > until_next) size = (uint32_t)until_next;
                            break;
                        }
                    }
                }
            }
            result = size;
            size_t done = 0;
            while (done < size) {
                uint32_t ring_pos = (stream->head + (uint32_t)done)
                    % NEVA_BYTE_STREAM_CAPACITY;
                size_t contig = NEVA_BYTE_STREAM_CAPACITY - ring_pos;
                size_t page_rem = done < first
                    ? (first - done) : (size - done);
                size_t chunk = size - done;
                if (contig < chunk) chunk = contig;
                if (page_rem < chunk) chunk = page_rem;
                uintptr_t destination = done < first
                    ? io_pages[0] + done
                    : io_pages[1] + (done - first);
                if (fault_access_copy((void*)destination,
                                      &stream->bytes[ring_pos], chunk) < 0) {
                    result = NEVA_STATUS_FAULT;
                    break;
                }
                done += chunk;
            }
            if (result > 0) {
                stream->head = (stream->head + size) % NEVA_BYTE_STREAM_CAPACITY;
                stream->count -= size;
                stream->read_pos += size;
                event = stream_changed_locked(stream);
            }
        }
    } else if (!stream->reader_alive) {
        result = NEVA_STATUS_PEER_CLOSED;
    } else if (NEVA_BYTE_STREAM_CAPACITY - stream->count < size) {
        // Every request up to IO_MAX is indivisible, including a full buffer.
        result = NEVA_STATUS_WOULD_BLOCK;
    } else {
        uint32_t tail = (stream->head + stream->count)
            % NEVA_BYTE_STREAM_CAPACITY;
        result = size;
        size_t done = 0;
        while (done < size) {
            uint32_t ring_pos = (tail + (uint32_t)done)
                % NEVA_BYTE_STREAM_CAPACITY;
            size_t contig = NEVA_BYTE_STREAM_CAPACITY - ring_pos;
            size_t page_rem = done < first
                ? (first - done) : (size - done);
            size_t chunk = size - done;
            if (contig < chunk) chunk = contig;
            if (page_rem < chunk) chunk = page_rem;
            uintptr_t source = done < first
                ? io_pages[0] + done
                : io_pages[1] + (done - first);
            if (fault_access_copy(&stream->bytes[ring_pos],
                                  (const void*)source, chunk) < 0) {
                result = NEVA_STATUS_FAULT;
                break;
            }
            done += chunk;
        }
        if (result > 0) {
            if (stream->staged_count > 0) {
                for (uint32_t i = 0; i < stream->staged_count; i++) {
                    uint32_t idx = (stream->handle_head + stream->handle_count + i)
                        % NEVA_BYTE_STREAM_HANDLE_CAP;
                    stream->handles[idx].attach_pos = stream->write_pos;
                }
                stream->handle_count += stream->staged_count;
                stream->staged_count = 0;
            }
            stream->count += size;
            stream->write_pos += size;
            event = stream_changed_locked(stream);
        }
    }
    stream_unlock(stream, flags);
    stream_notify(event);
    return (uint64_t)result;
}

static const INevaObjectVTable stream_vtable = {
    .destroy = stream_endpoint_destroy,
    .rpc = stream_rpc,
};

NevaStatus byte_stream_create(NevaThread* caller, neva_handle_t* reader,
                              neva_handle_t* writer) {
    *reader = 0;
    *writer = 0;
    ByteStream* stream = kmalloc(sizeof(*stream));
    ByteStreamEndpoint* read_end = kmalloc(sizeof(*read_end));
    ByteStreamEndpoint* write_end = kmalloc(sizeof(*write_end));
    if (!stream || !read_end || !write_end) {
        kfree(stream);
        kfree(read_end);
        kfree(write_end);
        return NEVA_STATUS_NO_MEMORY;
    }
    stream->reader_alive = 1;
    stream->writer_alive = 1;
    read_end->stream = stream;
    write_end->stream = stream;
    object_init_typed(&read_end->base, &stream_vtable, NEVA_OBJECT_BYTE_STREAM_READER);
    object_init_typed(&write_end->base, &stream_vtable, NEVA_OBJECT_BYTE_STREAM_WRITER);
    object_acquire(&read_end->base);
    object_acquire(&write_end->base);
    *reader = process_handle_register(caller, &read_end->base,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    if (*reader) {
        *writer = process_handle_register(caller, &write_end->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    }
    if (!*writer && *reader) {
        process_handle_release(caller, *reader);
        *reader = 0;
    }
    object_release(&read_end->base);
    object_release(&write_end->base);
    return *writer ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}
