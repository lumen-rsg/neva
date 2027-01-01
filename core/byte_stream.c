#include "byte_stream.h"
#include "../ports/byte_stream.h"
#include "event.h"
#include "fault_access.h"
#include "handle.h"
#include "physical_access.h"
#include "pmm.h"
#include "spinlock.h"
#include "user_access.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
extern void* memcpy(void* dest, const void* src, size_t n);
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

// Graph state packs [31:16] = inflight_count (endpoints of this stream queued
// in another ByteStream) and [15:0] = contained_streams (endpoints of other
// ByteStreams queued inside this stream). Enforcing (inflight == 0 || contained
// == 0) guarantees the handle-transfer graph has max path length 1 and cannot
// form reference cycles.
#define STREAM_GRAPH_INFLIGHT_SHIFT 16U
#define STREAM_GRAPH_CONTAINED_MASK 0xFFFFU
#define STREAM_GRAPH_INFLIGHT_STEP  (1U << STREAM_GRAPH_INFLIGHT_SHIFT)

typedef struct {
    NevaObject* object;
    uint32_t rights;
    uint64_t tag;
    uint64_t attach_pos;
} ByteStreamHandleItem;

typedef struct {
    _Alignas(64) SpinLock lock;
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    // Non-IRQ-off per-direction locks serialize concurrent readers with readers
    // and writers with writers outside stream->lock without lock-stealing spins.
    // Canonical lock order: {read_lock | write_lock} -> lock.
    _Alignas(64) SpinLock read_lock;
    _Alignas(64) SpinLock write_lock;
#endif
    _Alignas(64) uint32_t graph_state;
    uint32_t head;
    uint32_t count;
    uint32_t read_inflight;
    uint32_t write_inflight;
    uint64_t read_pos;
    uint64_t write_pos;
    uint32_t handle_head;
    uint32_t handle_count;
    uint32_t staged_count;
    uint8_t reader_alive;
    uint8_t writer_alive;
    NevaByteStreamPeerCredV1 reader_cred;
    NevaByteStreamPeerCredV1 writer_cred;
    NevaEvent* change;
    uint8_t bytes[NEVA_BYTE_STREAM_CAPACITY];
    ByteStreamHandleItem handles[NEVA_BYTE_STREAM_HANDLE_CAP];
} ByteStream;

typedef struct {
    NevaObject base;
    ByteStream* stream;
} ByteStreamEndpoint;

static int is_byte_stream_object(const NevaObject* object) {
    return object && (object->type == NEVA_OBJECT_BYTE_STREAM_READER
                      || object->type == NEVA_OBJECT_BYTE_STREAM_WRITER);
}

static int stream_graph_reserve_edge(ByteStream* container, ByteStream* item) {
    if (container == item) return -1;
    // Reserve item as an in-flight endpoint (requires item holds no streams).
    uint32_t expected = __atomic_load_n(&item->graph_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((expected & STREAM_GRAPH_CONTAINED_MASK) != 0U) return -1;
        uint32_t inflight = expected >> STREAM_GRAPH_INFLIGHT_SHIFT;
        if (inflight >= 0xFFFFU) return -1;
        uint32_t desired = expected + STREAM_GRAPH_INFLIGHT_STEP;
        if (__atomic_compare_exchange_n(&item->graph_state, &expected, desired,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    // Reserve container as holding a stream (requires container is not in flight).
    expected = __atomic_load_n(&container->graph_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((expected >> STREAM_GRAPH_INFLIGHT_SHIFT) != 0U) {
            __atomic_fetch_sub(&item->graph_state, STREAM_GRAPH_INFLIGHT_STEP,
                               __ATOMIC_RELEASE);
            return -1;
        }
        uint32_t contained = expected & STREAM_GRAPH_CONTAINED_MASK;
        if (contained >= 0xFFFFU) {
            __atomic_fetch_sub(&item->graph_state, STREAM_GRAPH_INFLIGHT_STEP,
                               __ATOMIC_RELEASE);
            return -1;
        }
        uint32_t desired = expected + 1U;
        if (__atomic_compare_exchange_n(&container->graph_state, &expected,
                                        desired, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    return 0;
}

static void stream_graph_release_edge(ByteStream* container, NevaObject* object) {
    if (!is_byte_stream_object(object)) return;
    ByteStream* item = ((ByteStreamEndpoint*)object)->stream;
    __atomic_fetch_sub(&container->graph_state, 1U, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&item->graph_state, STREAM_GRAPH_INFLIGHT_STEP,
                       __ATOMIC_RELEASE);
}

static NevaByteStreamPeerCredV1 capture_thread_cred(NevaThread* caller) {
    NevaThread* owner = thread_process_leader(caller);
    NevaCredSnapshot cred = thread_cred_snapshot(owner);
    return (NevaByteStreamPeerCredV1){
        .magic = NEVA_BYTE_STREAM_PEER_CRED_MAGIC,
        .version = NEVA_BYTE_STREAM_PEER_CRED_VERSION,
        .size = sizeof(NevaByteStreamPeerCredV1),
        .pid = owner ? (owner->tgid ? owner->tgid : owner->id) : 0,
        .uid = cred.uid,
        .gid = cred.gid,
        .euid = cred.euid,
        .egid = cred.egid,
        .reserved = 0,
    };
}

static void stream_unlock(ByteStream* stream, uint64_t flags) {
    spinlock_release(&stream->lock);
    spinlock_irq_restore(flags);
}

static NevaEvent* stream_changed_locked(ByteStream* stream) {
    NevaEvent* event = stream->change;
    stream->change = NULL;
    return event;
}

static int stream_handle_ready_locked(const ByteStream* stream) {
    if (stream->handle_count == 0) return 0;
    uint64_t pos = stream->handles[stream->handle_head].attach_pos;
    return pos < stream->read_pos
        || (stream->count == 0 && pos == stream->read_pos);
}

static void stream_notify(NevaEvent* event) {
    // Never acquire the scheduler lock while holding a stream lock. Completion
    // is persistent and broadcasts, including to waiters admitted after death.
    if (!event) return;
    (void)event_complete(event, NEVA_STATUS_OK);
    object_release(&event->base);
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
        stream_graph_release_edge(stream, drained[i]);
        object_release(drained[i]);
    }
    // No access to stream after unlocking unless both endpoint lifetimes ended.
    if (dead) kfree(stream);
    kfree(object);
}

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
static int stream_pin_user_pages(AddressSpace* as, uintptr_t vaddr,
                                 size_t first, size_t size, int write_access,
                                 uintptr_t io_pages[2],
                                 uintptr_t pinned_pages[2]) {
    if (!as || vaddr > MMU_USER_VA_TOP
        || vaddr + size - 1U < vaddr
        || vaddr + size - 1U > MMU_USER_VA_TOP
        || vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        return -1;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area0 = vm_area_find(&as->vm.areas, vaddr);
    const VmArea* area1 = first < size
        ? vm_area_find(&as->vm.areas, vaddr + first) : area0;
    uintptr_t paddr0 = 0;
    uintptr_t paddr1 = 0;
    if (!area0 || area0->kind == VM_AREA_GUARD || area0->kind == VM_AREA_DEVICE
        || !area1 || area1->kind == VM_AREA_GUARD || area1->kind == VM_AREA_DEVICE
        || mmu_translate_user(as, vaddr, write_access, &paddr0) < 0
        || (first < size
            && mmu_translate_user(as, vaddr + first, write_access, &paddr1) < 0)) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }
    uintptr_t page0 = paddr0 & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    if (pmm_frame_kind(page0) == PMM_FRAME_DEVICE || pmm_frame_pin(page0) < 0) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }
    uintptr_t page1 = 0;
    if (first < size) {
        page1 = paddr1 & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
        if (pmm_frame_kind(page1) == PMM_FRAME_DEVICE
            || pmm_frame_pin(page1) < 0) {
            (void)pmm_frame_unpin(page0);
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return -1;
        }
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    io_pages[0] = (uintptr_t)physical_to_kernel(paddr0);
    pinned_pages[0] = page0;
    if (first < size) {
        io_pages[1] = (uintptr_t)physical_to_kernel(paddr1);
        pinned_pages[1] = page1;
    }
    return 0;
}

static void stream_unpin_user_pages(const uintptr_t pinned_pages[2]) {
    if (pinned_pages[0]) (void)pmm_frame_unpin(pinned_pages[0]);
    if (pinned_pages[1]) (void)pmm_frame_unpin(pinned_pages[1]);
}
#else
static int stream_pin_user_pages(AddressSpace* as, uintptr_t vaddr,
                                 size_t first, size_t size, int write_access,
                                 uintptr_t io_pages[2],
                                 uintptr_t pinned_pages[2]) {
    pinned_pages[0] = 0;
    pinned_pages[1] = 0;
    if (mmu_translate_user(as, vaddr, write_access, &io_pages[0]) < 0
        || (first < size
            && mmu_translate_user(as, vaddr + first, write_access, &io_pages[1]) < 0)) {
        return -1;
    }
    io_pages[0] = (uintptr_t)physical_to_kernel(io_pages[0]);
    if (first < size) io_pages[1] = (uintptr_t)physical_to_kernel(io_pages[1]);
    return 0;
}

static void stream_unpin_user_pages(const uintptr_t pinned_pages[2]) {
    (void)pinned_pages;
}
#endif

static uint32_t stream_clamp_read_size_locked(const ByteStream* stream,
                                              uint32_t size) {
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
    return size;
}

static int64_t stream_copy_ring_read(const ByteStream* stream,
                                     uint32_t start_ring, uint32_t size,
                                     size_t first,
                                     const uintptr_t io_pages[2]) {
    size_t done = 0;
    while (done < size) {
        uint32_t ring_pos = (start_ring + (uint32_t)done)
            % NEVA_BYTE_STREAM_CAPACITY;
        size_t contig = NEVA_BYTE_STREAM_CAPACITY - ring_pos;
        size_t page_rem = done < first ? (first - done) : (size - done);
        size_t chunk = size - done;
        if (contig < chunk) chunk = contig;
        if (page_rem < chunk) chunk = page_rem;
        uintptr_t destination = done < first
            ? io_pages[0] + done
            : io_pages[1] + (done - first);
        if (fault_access_copy((void*)destination,
                              &stream->bytes[ring_pos], chunk) < 0) {
            return NEVA_STATUS_FAULT;
        }
        done += chunk;
    }
    return (int64_t)size;
}

static int64_t stream_copy_ring_write(ByteStream* stream,
                                      uint32_t start_ring, uint32_t size,
                                      size_t first,
                                      const uintptr_t io_pages[2]) {
    size_t done = 0;
    while (done < size) {
        uint32_t ring_pos = (start_ring + (uint32_t)done)
            % NEVA_BYTE_STREAM_CAPACITY;
        size_t contig = NEVA_BYTE_STREAM_CAPACITY - ring_pos;
        size_t page_rem = done < first ? (first - done) : (size - done);
        size_t chunk = size - done;
        if (contig < chunk) chunk = contig;
        if (page_rem < chunk) chunk = page_rem;
        uintptr_t source = done < first
            ? io_pages[0] + done
            : io_pages[1] + (done - first);
        if (fault_access_copy(&stream->bytes[ring_pos],
                              (const void*)source, chunk) < 0) {
            return NEVA_STATUS_FAULT;
        }
        done += chunk;
    }
    return (int64_t)size;
}

static uint64_t stream_rpc(NevaObject* object, const NevaMessage* msg) {
    ByteStream* stream = ((ByteStreamEndpoint*)object)->stream;
    int reader = object->type == NEVA_OBJECT_BYTE_STREAM_READER;
    if (msg->method == BYTE_STREAM_RPC_PEER_CRED) {
        if (msg->arg1 != sizeof(NevaByteStreamPeerCredV1) || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        NevaByteStreamPeerCredV1 cred = reader
            ? stream->writer_cred : stream->reader_cred;
        stream_unlock(stream, flags);
        return copy_to_rpc(msg, (uintptr_t)msg->arg0, &cred, sizeof(cred)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (msg->method == BYTE_STREAM_RPC_DUP_CHANGE_EVENT) {
        if (!msg->caller || msg->arg0 || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        NevaEvent* event = stream->change;
        if (event) object_acquire(&event->base);
        stream_unlock(stream, flags);

        if (!event) {
            // Allocate change event outside the IRQ-off stream spinlock.
            NevaEvent* fresh = event_create(0, 1);
            if (!fresh) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            object_acquire(&fresh->base); // Local ownership until installed/dropped.

            flags = spinlock_acquire_irqsave(&stream->lock);
            if (!stream->change) {
                stream->change = fresh;
                object_acquire(&fresh->base); // Stream ownership.
                event = fresh;
                fresh = NULL;
            } else {
                event = stream->change;
                object_acquire(&event->base);
            }
            stream_unlock(stream, flags);
            if (fresh) object_release(&fresh->base);
        }

        neva_handle_t handle = process_handle_register(
            msg->caller, &event->base, HANDLE_RIGHT_READ);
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
            uint32_t avail = stream->count > stream->read_inflight
                ? stream->count - stream->read_inflight : 0U;
            if (avail > 0) bits |= NEVA_BYTE_STREAM_READABLE;
            if (stream_handle_ready_locked(stream)) bits |= NEVA_BYTE_STREAM_HANDLE_READY;
            if (avail > 0 && stream->handle_count > 0
                && stream->handles[stream->handle_head].attach_pos == stream->read_pos) {
                bits |= NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY;
            }
            if (!stream->writer_alive) bits |= NEVA_BYTE_STREAM_PEER_CLOSED;
        } else {
            if (!stream->reader_alive) bits |= NEVA_BYTE_STREAM_PEER_CLOSED;
            else if (NEVA_BYTE_STREAM_CAPACITY - stream->count - stream->write_inflight
                     >= NEVA_BYTE_STREAM_IO_MAX) {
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
        uint32_t count = stream->count > stream->read_inflight
            ? stream->count - stream->read_inflight : 0U;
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

        int edge_reserved = 0;
        if (is_byte_stream_object(target)) {
            if (stream_graph_reserve_edge(
                    stream, ((ByteStreamEndpoint*)target)->stream) < 0) {
                object_release(target);
                return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
            }
            edge_reserved = 1;
        }

        NevaByteStreamPeerCredV1 writer_cred = capture_thread_cred(msg->caller);
        NevaStatus status;
        NevaEvent* event = NULL;
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_acquire(&stream->write_lock);
#endif
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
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
            stream->writer_cred = writer_cred;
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
            stream->writer_cred = writer_cred;
            status = NEVA_STATUS_OK;
            event = stream_changed_locked(stream);
        }
        stream_unlock(stream, flags);
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_release(&stream->write_lock);
#endif
        if (status != NEVA_STATUS_OK) {
            if (edge_reserved) stream_graph_release_edge(stream, target);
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
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_acquire(&stream->write_lock);
#endif
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        while (stream->staged_count > 0) {
            stream->staged_count--;
            uint32_t idx = (stream->handle_head + stream->handle_count + stream->staged_count)
                % NEVA_BYTE_STREAM_HANDLE_CAP;
            discarded[discarded_count++] = stream->handles[idx].object;
        }
        stream_unlock(stream, flags);
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_release(&stream->write_lock);
#endif
        for (uint32_t i = 0; i < discarded_count; i++) {
            stream_graph_release_edge(stream, discarded[i]);
            object_release(discarded[i]);
        }
        return (uint64_t)(int64_t)NEVA_STATUS_OK;
    }
    if (msg->method == BYTE_STREAM_RPC_RECV_HANDLE) {
        if (!reader) return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        if (!msg->caller || msg->arg1 || msg->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (msg->arg0 != 0
            && !rpc_range_accessible(msg, (uintptr_t)msg->arg0,
                                     sizeof(uint64_t), 1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        NevaByteStreamPeerCredV1 reader_cred = capture_thread_cred(msg->caller);
        ByteStreamHandleItem item = { 0 };
        uint32_t expected_head = 0U;
        NevaEvent* event = NULL;
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_acquire(&stream->read_lock);
#endif
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        if (!stream_handle_ready_locked(stream)) {
            int64_t empty_status = (stream->writer_alive || stream->count > 0)
                ? NEVA_STATUS_WOULD_BLOCK : 0;
            stream_unlock(stream, flags);
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
            spinlock_release(&stream->read_lock);
#endif
            return (uint64_t)empty_status;
        }
        // Peek without popping: keep the queued handle intact if tag copy-out
        // faults or the caller's handle table is full (NO_MEMORY).
        expected_head = stream->handle_head;
        item = stream->handles[expected_head];
        (void)object_acquire(item.object);
        stream_unlock(stream, flags);

        if (msg->arg0 != 0
            && copy_to_rpc(msg, (uintptr_t)msg->arg0, &item.tag,
                           sizeof(item.tag)) != 0) {
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
            spinlock_release(&stream->read_lock);
#endif
            object_release(item.object);
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        neva_handle_t received = process_handle_register(
            msg->caller, item.object, item.rights);
        if (!received) {
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
            spinlock_release(&stream->read_lock);
#endif
            object_release(item.object);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }

        int popped = 0;
        flags = spinlock_acquire_irqsave(&stream->lock);
        if (stream_handle_ready_locked(stream)
            && stream->handle_head == expected_head
            && stream->handles[expected_head].object == item.object) {
            stream->handle_head =
                (stream->handle_head + 1U) % NEVA_BYTE_STREAM_HANDLE_CAP;
            stream->handle_count--;
            stream->reader_cred = reader_cred;
            event = stream_changed_locked(stream);
            popped = 1;
        }
        stream_unlock(stream, flags);
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
        spinlock_release(&stream->read_lock);
#endif
        if (!popped) {
            (void)process_handle_release(msg->caller, received);
            object_release(item.object);
            return (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
        }
        stream_graph_release_edge(stream, item.object);
        object_release(item.object); // Queue's reference.
        object_release(item.object); // Peek's temporary reference.
        stream_notify(event);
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
    uintptr_t pinned_pages[2] = { 0 };
    size_t first = MMU_PAGE_SIZE - (msg->arg0 & (MMU_PAGE_SIZE - 1));
    if (first > size) first = size;

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    // Fast path (NV-C06): pin already-mapped writable/readable user pages in a
    // single VM lock before falling back to rpc_range_accessible (demand paging/COW).
    if (msg->caller) {
        int write_access = reader ? 1 : 0;
        if (stream_pin_user_pages(msg->caller->address_space, msg->arg0, first,
                                  size, write_access, io_pages, pinned_pages) < 0) {
            if (!rpc_range_accessible(msg, msg->arg0, size, write_access)
                || stream_pin_user_pages(msg->caller->address_space, msg->arg0,
                                         first, size, write_access, io_pages,
                                         pinned_pages) < 0) {
                return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
            }
        }
    } else {
        if (!rpc_range_accessible(msg, msg->arg0, size, reader ? 1 : 0)) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        io_pages[0] = msg->arg0;
        io_pages[1] = msg->arg0 + first;
    }
#else
    if (!rpc_range_accessible(msg, msg->arg0, size, reader ? 1 : 0)) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (msg->caller) {
        int write_access = reader ? 1 : 0;
        if (stream_pin_user_pages(msg->caller->address_space, msg->arg0, first,
                                  size, write_access, io_pages, pinned_pages) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
    } else {
        io_pages[0] = msg->arg0;
        io_pages[1] = msg->arg0 + first;
    }
#endif

    NevaByteStreamPeerCredV1 caller_cred = msg->caller
        ? capture_thread_cred(msg->caller) : (NevaByteStreamPeerCredV1){ 0 };
    int64_t result = 0;
    NevaEvent* event = NULL;

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    // Two-phase lock-dropped ring transfer (NV-C06): per-direction non-IRQ-off
    // spinlocks serialize same-direction access while allowing concurrent
    // reader + writer to copy disjoint ring ranges in parallel outside
    // IRQ-off stream->lock.
    if (reader) {
        uint32_t start_ring = 0;
        uint32_t reserved = 0;
        spinlock_acquire(&stream->read_lock);
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        if (msg->caller) stream->reader_cred = caller_cred;
        if (!stream->count) {
            result = stream->writer_alive ? NEVA_STATUS_WOULD_BLOCK : 0;
        } else {
            reserved = stream_clamp_read_size_locked(stream, size);
            start_ring = stream->head;
            stream->read_inflight = reserved;
        }
        stream_unlock(stream, flags);
        if (reserved > 0U) {
            result = stream_copy_ring_read(
                stream, start_ring, reserved, first, io_pages);
            flags = spinlock_acquire_irqsave(&stream->lock);
            if (result > 0) {
                stream->head =
                    (stream->head + reserved) % NEVA_BYTE_STREAM_CAPACITY;
                stream->count -= reserved;
                stream->read_pos += reserved;
                event = stream_changed_locked(stream);
            }
            stream->read_inflight = 0U;
            stream_unlock(stream, flags);
        }
        spinlock_release(&stream->read_lock);
    } else {
        uint32_t start_ring = 0;
        uint32_t reserved = 0;
        spinlock_acquire(&stream->write_lock);
        uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
        if (!stream->reader_alive) {
            result = NEVA_STATUS_PEER_CLOSED;
        } else if (NEVA_BYTE_STREAM_CAPACITY - stream->count < size) {
            // Every request up to IO_MAX is indivisible, including a full buffer.
            result = NEVA_STATUS_WOULD_BLOCK;
        } else {
            if (msg->caller) stream->writer_cred = caller_cred;
            start_ring = (stream->head + stream->count)
                % NEVA_BYTE_STREAM_CAPACITY;
            reserved = size;
            stream->write_inflight = reserved;
        }
        stream_unlock(stream, flags);
        if (reserved > 0U) {
            result = stream_copy_ring_write(
                stream, start_ring, reserved, first, io_pages);
            flags = spinlock_acquire_irqsave(&stream->lock);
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
                stream->count += reserved;
                stream->write_pos += reserved;
                event = stream_changed_locked(stream);
            }
            stream->write_inflight = 0U;
            stream_unlock(stream, flags);
        }
        spinlock_release(&stream->write_lock);
    }
#else
    uint64_t flags = spinlock_acquire_irqsave(&stream->lock);
    if (reader) {
        if (msg->caller) stream->reader_cred = caller_cred;
        if (!stream->count) {
            result = stream->writer_alive ? NEVA_STATUS_WOULD_BLOCK : 0;
        } else {
            size = stream_clamp_read_size_locked(stream, size);
            result = stream_copy_ring_read(
                stream, stream->head, size, first, io_pages);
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
        if (msg->caller) stream->writer_cred = caller_cred;
        uint32_t tail = (stream->head + stream->count)
            % NEVA_BYTE_STREAM_CAPACITY;
        result = stream_copy_ring_write(stream, tail, size, first, io_pages);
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
#endif

    stream_unpin_user_pages(pinned_pages);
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
    NevaByteStreamPeerCredV1 creator_cred = capture_thread_cred(caller);
    stream->reader_cred = creator_cred;
    stream->writer_cred = creator_cred;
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
