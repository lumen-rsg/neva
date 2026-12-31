#include "usb_service.h"
#include "device_info.h"
#include "usb_abi.h"
#include "device_abi.h"
#include "handle.h"
#include "spinlock.h"
#include "thread.h"
#include "user_access.h"
#ifndef NEVA_HOST_TEST
#include "arch_cpu.h"
#include "arch_trap.h"
#include "panic.h"
#include "debug.h"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct {
    NevaObject base;
    NevaObject* process;
    uint64_t generation;
} UsbLease;

// Static command/result storage survives handle destruction and process reaping.
// The hardware's private DMA arena is likewise never owned by an EL0 mapping.
static struct {
    _Alignas(64) SpinLock lock;
    UsbTransport* transport;
    NevaObject* domain;
    uint64_t generation, transport_generation;
    NevaUsbResultV1 result;
    UsbTransportRequest request;
    uint32_t active, cancel, pumping;
} g_usb;

static void unlock(uint64_t flags) {
    spinlock_release(&g_usb.lock);
    spinlock_irq_restore(flags);
}

static void cancel(uint64_t generation) {
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    if (g_usb.active && generation == g_usb.generation) g_usb.cancel = 1;
    unlock(flags);
}

static void lease_destroy(NevaObject* object) {
    UsbLease* lease = (UsbLease*)object;
    cancel(lease->generation);
    object_release(lease->process);
    kfree(lease);
}

static uint64_t lease_rpc_submit(const UsbLease* lease,
                                   const NevaMessage* message) {
    NevaUsbRequestV1 input;
    if (message->arg1 != sizeof(input) || message->arg2) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (copy_from_rpc(message, &input, message->arg0, sizeof(input)) < 0) {
        return NEVA_STATUS_FAULT;
    }
    if (input.magic != NEVA_USB_REQUEST_MAGIC
        || input.version != NEVA_USB_ABI_VERSION
        || input.size != sizeof(input) || input.reserved) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (lease->generation != g_usb.generation || !g_usb.active || g_usb.cancel) {
        status = NEVA_STATUS_STALE;
    } else if (g_usb.result.state != NEVA_USB_READY
               && g_usb.result.state != NEVA_USB_DONE) {
        status = NEVA_STATUS_BUSY;
    } else if (g_usb.result.sequence == UINT64_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else if (input.sequence != g_usb.result.sequence + 1) {
        status = NEVA_STATUS_STALE;
    }
    if (status == NEVA_STATUS_OK) {
        g_usb.request = (UsbTransportRequest){
            .operation = input.operation, .root_port = input.root_port,
            .packet_size = input.packet_size, .request_type = input.request_type,
            .request = input.request, .value = input.value, .index = input.index,
            .length = input.length,
        };
        __builtin_memcpy(g_usb.request.data, input.data, sizeof(input.data));
        g_usb.result = (NevaUsbResultV1){
            .magic = NEVA_USB_RESULT_MAGIC, .version = NEVA_USB_ABI_VERSION,
            .size = sizeof(g_usb.result), .generation = lease->generation,
            .sequence = input.sequence, .state = NEVA_USB_QUEUED,
            .status = NEVA_STATUS_WOULD_BLOCK,
        };
    }
    unlock(flags);
    return status;
}

static uint64_t lease_rpc_query(const UsbLease* lease,
                                  const NevaMessage* message) {
    if (message->arg1 != sizeof(NevaUsbResultV1) || message->arg2) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    if (lease->generation != g_usb.generation) {
        unlock(flags);
        return NEVA_STATUS_STALE;
    }
    NevaUsbResultV1 result = g_usb.result;
    if (g_usb.cancel) {
        result.status = NEVA_STATUS_CANCELLED;
        result.actual_length = result.speed = 0;
        __builtin_memset(result.data, 0, sizeof(result.data));
    }
    unlock(flags);
    return copy_to_rpc(message, message->arg0, &result, sizeof(result)) < 0
        ? NEVA_STATUS_FAULT : NEVA_STATUS_OK;
}

static uint64_t lease_rpc_retire(const UsbLease* lease,
                                   const NevaMessage* message) {
    if (message->arg0 || message->arg1 || message->arg2) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    if (lease->generation != g_usb.generation) {
        unlock(flags);
        return NEVA_STATUS_STALE;
    }
    if (g_usb.active) g_usb.cancel = 1;
    unlock(flags);
    return NEVA_STATUS_OK;
}

static uint64_t lease_rpc(NevaObject* object, const NevaMessage* message) {
    UsbLease* lease = (UsbLease*)object;
    if (!message || !message->caller
        || (NevaObject*)message->caller->service_process != lease->process) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    switch (message->method) {
    case USB_HOST_RPC_SUBMIT:
        return lease_rpc_submit(lease, message);
    case USB_HOST_RPC_QUERY:
        return lease_rpc_query(lease, message);
    case USB_HOST_RPC_RETIRE:
        return lease_rpc_retire(lease, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

static const INevaObjectVTable g_lease_vtable = {.rpc = lease_rpc, .destroy = lease_destroy};

void usb_service_init(UsbTransport* transport) {
    g_usb.transport = transport;
    spinlock_init(&g_usb.lock);
}

static NevaStatus usb_validate_open_request(const NevaMessage* message,
                                            NevaDeviceResourceOpenV1* request) {
    if (!message || !message->caller || !message->caller->service_process
        || !message->caller->service_domain || !g_usb.transport) {
        return NEVA_STATUS_BAD_STATE;
    }
    if (message->arg1 != sizeof(*request) || message->arg2) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (copy_from_rpc(message, request, message->arg0, sizeof(*request)) < 0) {
        return NEVA_STATUS_FAULT;
    }
    const uint32_t allowed = HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
        | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_ADMIN;
    if (request->magic != NEVA_DEVICE_RESOURCE_OPEN_MAGIC
        || request->version != NEVA_DEVICE_ABI_VERSION
        || request->size != sizeof(*request) || request->resource_index
        || request->flags || request->reserved
        || !request->requested_rights || (request->requested_rights & ~allowed)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (request->expected_reset_generation != 1) return NEVA_STATUS_STALE;
    return NEVA_STATUS_OK;
}

static NevaStatus usb_claim_lease_locked(UsbLease* lease, NevaObject** domain) {
    if (g_usb.active) return NEVA_STATUS_BUSY;
    if (g_usb.result.state == NEVA_USB_QUARANTINED) return NEVA_STATUS_IO;
    if (g_usb.generation == UINT64_MAX) return NEVA_STATUS_LIMIT_REACHED;

    lease->generation = ++g_usb.generation;
    g_usb.domain = *domain;
    *domain = NULL;
    g_usb.active = 1;
    g_usb.cancel = 0;
    g_usb.transport_generation = 0;
    g_usb.result = (NevaUsbResultV1){
        .magic = NEVA_USB_RESULT_MAGIC, .version = NEVA_USB_ABI_VERSION,
        .size = sizeof(g_usb.result), .generation = lease->generation,
        .state = NEVA_USB_OPENING, .status = NEVA_STATUS_WOULD_BLOCK,
    };
    return NEVA_STATUS_OK;
}

uint64_t usb_service_open(const NevaMessage* message) {
    NevaDeviceResourceOpenV1 request;
    NevaStatus status = usb_validate_open_request(message, &request);
    if (status != NEVA_STATUS_OK) return status;

    UsbLease* lease = kmalloc(sizeof(*lease));
    if (!lease) return NEVA_STATUS_NO_MEMORY;
    object_init_typed(&lease->base, &g_lease_vtable, NEVA_OBJECT_USB_HOST);
    lease->process = object_acquire((NevaObject*)message->caller->service_process);
    NevaObject* domain = object_acquire((NevaObject*)message->caller->service_domain);
    // Keep an unpublished local reference until register succeeds or rollback
    // completes. No capability operation nests under the USB admission lock.
    object_acquire(&lease->base);

    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    status = usb_claim_lease_locked(lease, &domain);
    unlock(flags);
    object_release(domain);

    uint64_t handle = status;
    if (status == NEVA_STATUS_OK) {
        handle = process_handle_register(
            message->caller, &lease->base, request.requested_rights);
        if (!handle) handle = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    object_release(&lease->base);
    return handle;
}

void usb_service_domain_stopped(NevaObject* domain) {
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    if (domain && g_usb.domain == domain) g_usb.cancel = 1;
    unlock(flags);
}

int usb_service_idle(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    int idle = !g_usb.active && g_usb.result.state != NEVA_USB_QUARANTINED;
    unlock(flags);
    return idle;
}

static int usb_service_pump_once(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_usb.lock);
    if (!g_usb.active || g_usb.pumping || (!g_usb.cancel
        && g_usb.result.state != NEVA_USB_OPENING && g_usb.result.state != NEVA_USB_QUEUED)) {
        unlock(flags);
        return 0;
    }
    g_usb.pumping = 1;
    uint32_t opening = g_usb.result.state == NEVA_USB_OPENING;
    uint32_t cancelled = g_usb.cancel;
    uint64_t generation = g_usb.generation, transport_generation = g_usb.transport_generation;
    UsbTransportRequest request = g_usb.request;
    g_usb.result.state = NEVA_USB_RUNNING;
    unlock(flags);
    UsbTransportResult output = {0};
    NevaStatus status = NEVA_STATUS_CANCELLED;
    if (!cancelled) {
        status = opening ? usb_transport_open(g_usb.transport, generation, &transport_generation)
            : usb_transport_execute(g_usb.transport, generation, transport_generation, &request, &output);
    }
    UsbTransportInfo info;
    usb_transport_query(g_usb.transport, &info);
    flags = spinlock_acquire_irqsave(&g_usb.lock);
    g_usb.transport_generation = transport_generation;
    // Domain death, close and explicit retire all invalidate publication, even
    // if the hardware completion arrived successfully on another CPU.
    cancelled = g_usb.cancel;
    int stopping = cancelled || info.state != USB_TRANSPORT_READY;
    if (!stopping) {
        g_usb.result.state = opening ? NEVA_USB_READY : NEVA_USB_DONE;
        g_usb.result.status = status;
        g_usb.result.actual_length = output.actual_length;
        g_usb.result.speed = output.speed;
        size_t copy_len = output.actual_length <= sizeof(g_usb.result.data)
            ? output.actual_length : sizeof(g_usb.result.data);
        if (copy_len > 0U) {
            __builtin_memcpy(g_usb.result.data, output.data, copy_len);
        }
        if (copy_len < sizeof(g_usb.result.data)) {
            __builtin_memset(g_usb.result.data + copy_len, 0,
                             sizeof(g_usb.result.data) - copy_len);
        }
        g_usb.pumping = 0;
        unlock(flags);
        return 1;
    }
    unlock(flags);
    if (transport_generation && info.state == USB_TRANSPORT_READY)
        (void)usb_transport_retire(g_usb.transport, generation, transport_generation);
    usb_transport_query(g_usb.transport, &info);
    flags = spinlock_acquire_irqsave(&g_usb.lock);
    NevaObject* domain = g_usb.domain;
    g_usb.domain = NULL;
    g_usb.result.state = info.state == USB_TRANSPORT_IDLE ? NEVA_USB_RETIRED : NEVA_USB_QUARANTINED;
    g_usb.result.status = info.state != USB_TRANSPORT_IDLE ? NEVA_STATUS_IO
        : g_usb.cancel ? NEVA_STATUS_CANCELLED : status;
    g_usb.result.actual_length = g_usb.result.speed = 0;
    __builtin_memset(g_usb.result.data, 0, sizeof(g_usb.result.data));
    g_usb.active = g_usb.pumping = g_usb.cancel = 0;
    unlock(flags);
    object_release(domain);
    return 1;
}

void usb_service_pump(void) {
    (void)usb_service_pump_once();
}

#ifndef NEVA_HOST_TEST
static IConsole* g_usb_console;
static uint32_t g_reset_method;

static _Noreturn void usb_worker(void) {
    uint32_t busy_burst = 0U;
    for (;;) {
        int did_work = usb_service_pump_once();
        const IConsoleVTable* console = (const IConsoleVTable*)g_usb_console->base.vtable;
        char c = console->getc(g_usb_console);
        if (c == 'h') {
            if (usb_service_idle() && g_reset_method != 0U)
                LOG_INFO0("KERNEL_PROBE_RESET_READY\n");
            LOG_INFO0("KERNEL_PROBE_ALIVE\n");
        } else if (c == 'r' && usb_service_idle()) {
            // This profile has no storage or filesystem services. Never enable
            // this UART reset path in the Silt SD profile without shutdown/flush.
            LOG_INFO0("KERNEL_PROBE_RESETTING\n");
            (void)platform_system_reset(g_reset_method);
        }
        // Back off when idle to avoid 1000 Hz wakeups while preserving prompt
        // responsiveness during active USB transfers.
        if (did_work && busy_burst < 8U) {
            busy_burst++;
            continue;
        }
        busy_burst = 0U;
        uint64_t sleep_ms = did_work ? 1ULL : (usb_service_idle() ? 25ULL : 4ULL);
        // SVC saves this EL1 thread's continuation before blocking, just as
        // for EL0. WFE alone consumes our own lock-release SEV and busy-loops.
        arch_kernel_sleep_ms(sleep_ms);
    }
}

void usb_service_start_worker(IConsole* console, uint32_t reset_method) {
    g_usb_console = console;
    g_reset_method = reset_method;
    NevaThread* thread = kmalloc(sizeof(*thread));
    uint8_t* stack = kmalloc(16384);
    if (!thread || !stack) panic_now("usb-worker-allocation");
    object_init(&thread->base, NULL);
    thread->id = scheduler_alloc_pid();
    thread->k_stack = stack;
    TrapFrame* frame = (TrapFrame*)(stack + 16384 - sizeof(*frame));
    arch_trap_frame_init_kernel(frame, (uintptr_t)usb_worker, 0);
    thread->kernel_sp = (uintptr_t)frame;
    if (scheduler_add_thread(thread) < 0) panic_now("usb-worker-publication");
}
#endif
