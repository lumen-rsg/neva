#include "irq.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Include the real core/device/irq.c implementation to verify EL1 quiesce
// timeout fail-closed quarantine semantics directly on host.
#define NEVA_USB_SERVICE 0
#include "../../core/device/irq.c"

#define THREAD_COUNT 8
#define DISPATCH_COUNT 10000

typedef struct {
    uint32_t intid;
    atomic_int calls;
    int register_result;
} ThreadCase;

static void fail(const char* message) {
    fprintf(stderr, "irq_test: %s\n", message);
    exit(1);
}

static void counting_handler(uint32_t intid, void* ctx) {
    ThreadCase* test = (ThreadCase*)ctx;
    if (!test || test->intid != intid) fail("handler context mismatch");
    atomic_fetch_add_explicit(&test->calls, 1, memory_order_relaxed);
}

static void conflicting_handler(uint32_t intid, void* ctx) {
    (void)intid;
    (void)ctx;
}

static void* register_and_dispatch(void* arg) {
    ThreadCase* test = (ThreadCase*)arg;
    test->register_result = irq_register(test->intid, counting_handler, test);
    for (int i = 0; i < DISPATCH_COUNT; i++) irq_dispatch(test->intid);
    return NULL;
}

// ============================================================================
// Minimal Host Stubs for core/device/irq.c White-Box Security Tests
// ============================================================================

NevaDeviceCatalogObject g_device_catalog;

static uint32_t g_disable_calls;
static uint32_t g_last_disabled_intid;
static uint32_t g_enable_calls;
static uint32_t g_unmask_calls;
static uint32_t g_event_signals;
static uint32_t g_warn_logs;
static uint32_t g_retire_mapping_calls;
static NevaObject* g_stub_event_handle_obj;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* pointer) { free(pointer); }

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    if (!object || object->ref_count == 0U) return;
    object->ref_count--;
    if (object->ref_count == 0U && object->vtable && object->vtable->destroy) {
        object->vtable->destroy(object);
    }
}

void kmsg_write(int level, const char* msg) {
    (void)msg;
    if (level >= LOG_WARN) g_warn_logs++;
}

void irq_controller_enable_line(uint32_t intid, uint8_t priority,
                                int level_triggered) {
    (void)intid;
    (void)priority;
    (void)level_triggered;
    g_enable_calls++;
}

void irq_controller_disable_line(uint32_t intid) {
    g_disable_calls++;
    g_last_disabled_intid = intid;
}

void irq_controller_unmask_line(uint32_t intid) {
    (void)intid;
    g_unmask_calls++;
}

NevaStatus event_signal(NevaEvent* event, uint64_t delta) {
    (void)event;
    (void)delta;
    g_event_signals++;
    return NEVA_STATUS_OK;
}

NevaObject* process_handle_acquire_typed(NevaThread* thread,
                                         neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    (void)thread;
    (void)required_rights;
    (void)expected_type;
    (void)rights_out;
    if (handle == 7U && g_stub_event_handle_obj) {
        return object_acquire(g_stub_event_handle_obj);
    }
    return NULL;
}

int device_generation_current(const NevaDeviceObject* device,
                              uint32_t generation) {
    if (!device) return 0;
    return device->present && device->reset_generation == generation;
}

int device_reset_transport(NevaDeviceObject* device) {
    return (device && device->quiesce)
        ? device->quiesce(device->transport_context) : -1;
}

int device_owner_domain_active_locked(const NevaDeviceObject* device,
                                      const NevaObject* domain) {
    if (!device || !domain) return 0;
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain
            && device->owner_domain_refs[i] > 0U
            && !device->owner_domain_retired[i]) {
            return 1;
        }
    }
    return 0;
}

void device_owner_domain_mark_retired_locked(NevaDeviceObject* device,
                                             const NevaObject* domain) {
    if (!device || !domain) return;
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain) {
            device->owner_domain_retired[i] = 1U;
            break;
        }
    }
}

void device_retire_mappings(NevaDeviceObject* device) {
    (void)device;
    g_retire_mapping_calls++;
}

NevaStatus device_copy_request(const NevaMessage* message, void* request,
                               size_t size) {
    if (!message || message->arg1 != size || message->arg0 == 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memcpy(request, (const void*)(uintptr_t)message->arg0, size);
    return NEVA_STATUS_OK;
}

NevaStatus device_copy_result(const NevaMessage* message, const void* result,
                              size_t size) {
    if (!message || message->arg1 != size || message->arg0 == 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memcpy((void*)(uintptr_t)message->arg0, result, size);
    return NEVA_STATUS_OK;
}

static int failing_quiesce(void* ctx) {
    int* calls = (int*)ctx;
    if (calls) (*calls)++;
    return -1; // Simulate hardware reset/quiesce timeout
}

static int succeeding_quiesce(void* ctx) {
    int* calls = (int*)ctx;
    if (calls) (*calls)++;
    return 0;
}

static void reset_stub_counters(void) {
    g_disable_calls = 0;
    g_last_disabled_intid = 0;
    g_enable_calls = 0;
    g_unmask_calls = 0;
    g_event_signals = 0;
    g_warn_logs = 0;
    g_retire_mapping_calls = 0;
    g_stub_event_handle_obj = NULL;
    memset(&g_device_catalog, 0, sizeof(g_device_catalog));
}

static void test_quiesce_timeout_quarantines_irq_without_panic(void) {
    reset_stub_counters();

    NevaObject driver_domain = { 0 };
    object_init_typed(&driver_domain, NULL, NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&driver_domain);

    NevaEvent irq_event = { 0 };
    object_init_typed(&irq_event.base, NULL, NEVA_OBJECT_EVENT);
    object_acquire(&irq_event.base);
    g_stub_event_handle_obj = &irq_event.base;

    int quiesce_calls = 0;
    NevaDeviceObject dev = { 0 };
    spinlock_init(&dev.lock);
    memcpy(dev.name, "virtio-bad0", 12);
    dev.device_id = 0xBEEF01ULL;
    dev.present = 1;
    dev.has_irq = 1;
    dev.level_irq = 1;
    dev.reset_generation = 1;
    dev.quiesce = failing_quiesce;
    dev.transport_context = &quiesce_calls;
    dev.owner_domains[0] = &driver_domain;
    dev.owner_domain_refs[0] = 1U;
    dev.active_owner_count = 1U;

    NevaIrqObject irq = { 0 };
    object_init_typed(&irq.base, &g_device_irq_source_vtable, NEVA_OBJECT_IRQ);
    spinlock_init(&irq.lock);
    irq.device = &dev;
    irq.intid = 55U;
    irq.generation = 2U;
    irq.reset_generation = 1U;
    irq.bound = 1U;
    irq.masked = 0U;
    irq.flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY;
    irq.owner_domain = object_acquire(&driver_domain);
    irq.event = (NevaEvent*)object_acquire(&irq_event.base);
    dev.irq = &irq;

    g_device_catalog.devices[0] = &dev;
    g_device_catalog.device_count = 1U;

    // 1. Trigger driver domain stop while hardware quiesce fails/times out.
    // Must NOT panic EL1; must quarantine device+IRQ and mask controller line.
    device_resource_domain_stopped(&driver_domain);

    assert(quiesce_calls == 1);
    assert(dev.quarantined == 1U);
    assert(irq.quarantined == 1U);
    assert(irq.bound == 0U);
    assert(irq.masked == 1U);
    assert(dev.reset_generation == 2U);
    assert(dev.pending_mapping_retire == 1U);
    assert(dev.owner_domain_retired[0] == 1U);
    assert(g_disable_calls == 1U);
    assert(g_last_disabled_intid == 55U);
    assert(g_warn_logs >= 2U);

    // Release deferred references cleanly.
    device_resource_domain_released(&driver_domain);
    assert(irq.retired_event == NULL);
    assert(irq.retired_domain == NULL);
    assert(g_retire_mapping_calls == 1U);

    // 2. Spurious interrupt on quarantined line must be masked and ignored.
    uint32_t before_disable = g_disable_calls;
    device_irq_handler(55U, &irq);
    assert(g_event_signals == 0U);
    assert(irq.observed_count == 0U);
    assert(g_disable_calls == before_disable + 1U);

    // 3. Re-bind, unmask, and complete RPCs must fail closed (NEVA_STATUS_BAD_STATE)
    //    and never re-enable/unmask the quarantined interrupt line.
    NevaIrqHandleObject handle = { 0 };
    object_init_typed(&handle.base, &g_device_irq_vtable, NEVA_OBJECT_IRQ);
    handle.source = &irq;
    handle.reset_generation = dev.reset_generation; // Even a current handle!

    NevaThread caller = { 0 };
    caller.service_domain = (struct NevaServiceDomain*)&driver_domain;

    NevaIrqBindV1 bind_req = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind_req),
        .event_handle = 7U,
        .expected_generation = irq.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    NevaMessage msg = {
        .caller = &caller,
        .method = IRQ_RPC_BIND_EVENT,
        .arg0 = (uint64_t)(uintptr_t)&bind_req,
        .arg1 = sizeof(bind_req),
    };
    assert((NevaStatus)(int64_t)irq_rpc(&handle.base, &msg)
           == NEVA_STATUS_BAD_STATE);

    NevaResourceGenerationV1 unmask_req = {
        .magic = NEVA_RESOURCE_GENERATION_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(unmask_req),
        .expected_generation = irq.generation,
    };
    msg.method = IRQ_RPC_UNMASK;
    msg.arg0 = (uint64_t)(uintptr_t)&unmask_req;
    msg.arg1 = sizeof(unmask_req);
    assert((NevaStatus)(int64_t)irq_rpc(&handle.base, &msg)
           == NEVA_STATUS_BAD_STATE);

    NevaIrqCompleteV1 complete_req = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete_req),
        .expected_generation = irq.generation,
        .observed_count = irq.observed_count,
    };
    msg.method = IRQ_RPC_COMPLETE;
    msg.arg0 = (uint64_t)(uintptr_t)&complete_req;
    msg.arg1 = sizeof(complete_req);
    assert((NevaStatus)(int64_t)irq_rpc(&handle.base, &msg)
           == NEVA_STATUS_BAD_STATE);

    assert(g_enable_calls == 0U);
    assert(g_unmask_calls == 0U);
    assert(irq.bound == 0U);
    assert(irq.masked == 1U);
}

static void test_quiesce_timeout_without_irq_bound_still_quarantines(void) {
    reset_stub_counters();

    NevaObject driver_domain = { 0 };
    object_init_typed(&driver_domain, NULL, NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&driver_domain);

    int quiesce_calls = 0;
    NevaDeviceObject dev = { 0 };
    spinlock_init(&dev.lock);
    memcpy(dev.name, "virtio-dma0", 12);
    dev.device_id = 0xBEEF02ULL;
    dev.present = 1;
    dev.has_irq = 1;
    dev.reset_generation = 1;
    dev.quiesce = failing_quiesce;
    dev.transport_context = &quiesce_calls;
    dev.owner_domains[0] = &driver_domain;
    dev.owner_domain_refs[0] = 1U;
    dev.active_owner_count = 1U;

    NevaIrqObject irq = { 0 };
    object_init_typed(&irq.base, &g_device_irq_source_vtable, NEVA_OBJECT_IRQ);
    spinlock_init(&irq.lock);
    irq.device = &dev;
    irq.intid = 56U;
    irq.generation = 1U;
    irq.reset_generation = 1U;
    irq.bound = 0U; // Driver never bound IRQ, only owned DMA/MMIO resources
    irq.masked = 0U;
    dev.irq = &irq;

    g_device_catalog.devices[0] = &dev;
    g_device_catalog.device_count = 1U;

    device_resource_domain_stopped(&driver_domain);

    assert(quiesce_calls == 1);
    assert(dev.quarantined == 1U);
    assert(irq.quarantined == 1U);
    assert(irq.masked == 1U);
    assert(g_disable_calls == 1U);
    assert(g_last_disabled_intid == 56U);
}

static void test_clean_quiesce_allows_rebind(void) {
    reset_stub_counters();

    NevaObject driver_domain = { 0 };
    object_init_typed(&driver_domain, NULL, NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&driver_domain);

    NevaEvent irq_event = { 0 };
    object_init_typed(&irq_event.base, NULL, NEVA_OBJECT_EVENT);
    object_acquire(&irq_event.base);
    g_stub_event_handle_obj = &irq_event.base;

    int quiesce_calls = 0;
    NevaDeviceObject dev = { 0 };
    spinlock_init(&dev.lock);
    memcpy(dev.name, "virtio-ok0", 11);
    dev.device_id = 0xBEEF03ULL;
    dev.present = 1;
    dev.has_irq = 1;
    dev.reset_generation = 1;
    dev.quiesce = succeeding_quiesce;
    dev.transport_context = &quiesce_calls;

    NevaIrqObject irq = { 0 };
    object_init_typed(&irq.base, &g_device_irq_source_vtable, NEVA_OBJECT_IRQ);
    spinlock_init(&irq.lock);
    irq.device = &dev;
    irq.intid = 57U;
    irq.generation = 1U;
    irq.reset_generation = 1U;
    irq.bound = 1U;
    irq.masked = 0U;
    irq.owner_domain = object_acquire(&driver_domain);
    irq.event = (NevaEvent*)object_acquire(&irq_event.base);
    dev.irq = &irq;

    g_device_catalog.devices[0] = &dev;
    g_device_catalog.device_count = 1U;

    device_resource_domain_stopped(&driver_domain);
    assert(quiesce_calls == 1);
    assert(dev.quarantined == 0U);
    assert(irq.quarantined == 0U);
    assert(g_warn_logs == 0U);

    // Replacement bind with new generation succeeds cleanly.
    NevaIrqHandleObject handle = { 0 };
    object_init_typed(&handle.base, &g_device_irq_vtable, NEVA_OBJECT_IRQ);
    handle.source = &irq;
    handle.reset_generation = dev.reset_generation;

    NevaThread replacement = { 0 };
    replacement.service_domain = (struct NevaServiceDomain*)&driver_domain;

    NevaIrqBindV1 bind_req = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind_req),
        .event_handle = 7U,
        .expected_generation = irq.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    NevaMessage msg = {
        .caller = &replacement,
        .method = IRQ_RPC_BIND_EVENT,
        .arg0 = (uint64_t)(uintptr_t)&bind_req,
        .arg1 = sizeof(bind_req),
    };
    uint64_t new_gen = irq_rpc(&handle.base, &msg);
    assert(new_gen == irq.generation);
    assert(irq.bound == 1U);
    assert(g_enable_calls == 1U);
}

int main(void) {
    irq_init();

    ThreadCase primary = { .intid = 30, .calls = 0, .register_result = -1 };
    ThreadCase secondary = { .intid = 30, .calls = 0, .register_result = -1 };
    if (irq_register(30, counting_handler, &primary) != 0) {
        fail("initial PPI registration failed");
    }
    if (irq_register(30, counting_handler, &secondary) != 0) {
        fail("idempotent PPI registration failed");
    }
    if (irq_register(30, conflicting_handler, NULL) == 0) {
        fail("conflicting PPI handler was accepted");
    }
    irq_dispatch(30);
    if (atomic_load(&primary.calls) != 1 || atomic_load(&secondary.calls) != 0) {
        fail("PPI registration did not preserve the first context");
    }

    ThreadCase spi = { .intid = 48, .calls = 0, .register_result = -1 };
    if (irq_register(spi.intid, counting_handler, &spi) != 0) {
        fail("SPI registration failed");
    }
    if (irq_register(spi.intid, counting_handler, &spi) == 0) {
        fail("duplicate SPI registration was accepted");
    }

    pthread_t threads[THREAD_COUNT];
    ThreadCase cases[THREAD_COUNT];
    for (int i = 0; i < THREAD_COUNT; i++) {
        cases[i].intid = 64U + (uint32_t)i;
        atomic_init(&cases[i].calls, 0);
        cases[i].register_result = -1;
        if (pthread_create(&threads[i], NULL, register_and_dispatch, &cases[i]) != 0) {
            fail("pthread_create failed");
        }
    }
    for (int i = 0; i < THREAD_COUNT; i++) {
        if (pthread_join(threads[i], NULL) != 0) fail("pthread_join failed");
        if (cases[i].register_result != 0) fail("concurrent registration failed");
        if (atomic_load(&cases[i].calls) != DISPATCH_COUNT) {
            fail("concurrent dispatch lost callbacks");
        }
        if (!irq_has_handler(cases[i].intid)) fail("registered handler not visible");
    }

    if (irq_has_handler(1023)) fail("unknown handler reported present");

    test_quiesce_timeout_quarantines_irq_without_panic();
    test_quiesce_timeout_without_irq_bound_still_quarantines();
    test_clean_quiesce_allows_rebind();

    puts("irq_test: PASS");
    return 0;
}
