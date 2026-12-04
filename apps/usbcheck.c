#include "libneva.h"
#include "device_abi.h"
#include "usb_abi.h"
#include "usb_descriptor.h"
#include "usb_keyboard.h"

#if NEVA_USB_HID_TEST
static UsbBootKeyboard g_keyboard;
#endif

static uint32_t g_device, g_lease;
static uint64_t g_sequence;
static NevaUsbResultV1 g_result;

static void check(int condition, const char* stage) {
    if (condition) return;
    neva_print("USB_EL0_FAILED: ");
    neva_println(stage);
    sys_exit(1);
}

static uint32_t startup(const char* name) {
    NevaStartupHandleV1 record;
    check(neva_startup_find(name, &record) == NEVA_STATUS_OK, name);
    return record.handle;
}

static int64_t query(uint32_t handle) {
    return (int64_t)sys_rpc(handle, USB_HOST_RPC_QUERY, (uintptr_t)&g_result, sizeof(g_result));
}

static void wait_state(uint32_t state) {
    for (unsigned i = 0; i < 10000; i++) {
        check(query(g_lease) == NEVA_STATUS_OK, "query");
        if (g_result.state == state) return;
        check(g_result.state != NEVA_USB_RETIRED && g_result.state != NEVA_USB_QUARANTINED,
              "unexpected retirement");
        sys_sleep(1);
    }
    check(0, "completion deadline");
}

static NevaDeviceResourceOpenV1 resource(uint32_t rights) {
    return (NevaDeviceResourceOpenV1){
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC, .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(NevaDeviceResourceOpenV1), .expected_reset_generation = 1,
        .requested_rights = rights,
    };
}

static int64_t open_lease(void) {
    NevaDeviceResourceOpenV1 request = resource(
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN);
    return (int64_t)sys_rpc(g_device, DEVICE_RPC_OPEN_USB, (uintptr_t)&request, sizeof(request));
}

static void acquire(void) {
    for (unsigned i = 0; i < 10000; i++) {
        int64_t handle = open_lease();
        if (handle > 0 && handle <= UINT32_MAX) {
            g_lease = (uint32_t)handle;
            g_sequence = 0;
            wait_state(NEVA_USB_READY);
            check(g_result.status == NEVA_STATUS_OK, "open completion");
            return;
        }
        check(handle == NEVA_STATUS_BUSY, "open lease");
        sys_sleep(1);
    }
    check(0, "reclaim deadline");
}

static void submit(NevaUsbRequestV1 request) {
    request.magic = NEVA_USB_REQUEST_MAGIC;
    request.version = NEVA_USB_ABI_VERSION;
    request.size = sizeof(request);
    request.sequence = ++g_sequence;
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_SUBMIT, (uintptr_t)&request, sizeof(request))
          == NEVA_STATUS_OK, "submit");
}

static void execute(NevaUsbRequestV1 request) {
    submit(request);
    wait_state(NEVA_USB_DONE);
    check(g_result.status == NEVA_STATUS_OK && g_result.sequence == g_sequence, "request completion");
}

static void retire(void) {
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_RETIRE, 0, 0) == NEVA_STATUS_OK, "retire");
    for (unsigned i = 0; i < 10000; i++) {
        check(query(g_lease) == NEVA_STATUS_OK, "retire query");
        if (g_result.state == NEVA_USB_RETIRED) return;
        sys_sleep(1);
    }
    check(0, "halt deadline");
}

static void descriptor(uint16_t value, uint16_t length) {
    execute((NevaUsbRequestV1){.operation = NEVA_USB_CONTROL, .request_type = 0x80,
                              .request = 6, .value = value, .length = length});
}

static void enumerate(void) {
    execute((NevaUsbRequestV1){.operation = NEVA_USB_ATTACH, .root_port = 1});
    descriptor(0x100, 8);
    check(g_result.actual_length == 8 && g_result.data[1] == 1, "device prefix");
    execute((NevaUsbRequestV1){.operation = NEVA_USB_EP0_PACKET, .packet_size = g_result.data[7]});
    descriptor(0x100, 18);
    check(g_result.actual_length == 18 && g_result.data[0] == 18, "device descriptor");
    neva_print("USB_EL0_DEVICE: vid=");
    neva_print_int(g_result.data[8] | ((uint32_t)g_result.data[9] << 8));
    neva_print(" pid=");
    neva_print_int(g_result.data[10] | ((uint32_t)g_result.data[11] << 8));
    neva_putc('\n');
    descriptor(0x200, 512);
    UsbConfigurationSummary summary;
    check(usb_configuration_parse(g_result.data, g_result.actual_length, &summary) == 0,
          "configuration parser");
    neva_print("USB_EL0_CONFIG: bytes=");
    neva_print_int(g_result.actual_length);
    neva_print(" interfaces=");
    neva_print_int(summary.interface_count);
    neva_putc('\n');
    for (uint32_t i = 0; i < summary.interface_count; i++) {
        neva_print("USB_EL0_INTERFACE: class="); neva_print_int(summary.interfaces[i].class_code);
        neva_print(" protocol="); neva_print_int(summary.interfaces[i].protocol);
        neva_print(" endpoints="); neva_print_int(summary.interfaces[i].endpoints);
        neva_putc('\n');
    }
#if NEVA_USB_HID_TEST
    check(!usb_boot_keyboard_find(g_result.data, g_result.actual_length, &g_keyboard), "boot keyboard selection");
#endif
    for (uint32_t i = g_result.actual_length; i < sizeof(g_result.data); i++)
        check(!g_result.data[i], "short response tail");
}

#if NEVA_USB_HID_TEST
static void keyboard_configure(uint16_t idle) {
    execute((NevaUsbRequestV1){.operation = NEVA_USB_CONTROL, .request = 9,
                              .value = g_keyboard.configuration});
    execute((NevaUsbRequestV1){.operation = NEVA_USB_CONTROL, .request_type = 0x21,
                              .request = 11, .index = g_keyboard.interface_number});
    execute((NevaUsbRequestV1){.operation = NEVA_USB_CONTROL, .request_type = 0x21,
                              .request = 10, .value = idle << 8, .index = g_keyboard.interface_number});
    execute((NevaUsbRequestV1){.operation = NEVA_USB_INTERRUPT_CONFIGURE,
        .packet_size = g_keyboard.packet_size, .index = g_keyboard.endpoint, .value = g_keyboard.interval});
    neva_print("USB_HID_ENDPOINT: address="); neva_print_int(g_keyboard.endpoint);
    neva_print(" packet="); neva_print_int(g_keyboard.packet_size);
    neva_print(" interval="); neva_print_int(g_keyboard.interval); neva_putc('\n');
}

static void keyboard_poll(void) {
    execute((NevaUsbRequestV1){.operation = NEVA_USB_INTERRUPT_POLL, .length = g_keyboard.packet_size});
}

static void keyboard_idle_test(void) {
    keyboard_configure(0);
    unsigned reports = 0, idle = 0;
    for (unsigned i = 0; i < 1000; i++) {
        keyboard_poll();
        if (!g_result.actual_length) idle++;
        else { check(g_result.actual_length == 8, "boot report size"); reports++;
            if (reports <= 3) neva_println("USB_HID_REPORT_RECEIVED"); }
        sys_sleep(1);
    }
    neva_print("USB_HID_REPORTS: "); neva_print_int(reports);
    neva_print(" idle="); neva_print_int(idle); neva_putc('\n');
    check(idle > 10, "idle poll without retirement");
    neva_println("USB_HID_IDLE_OK");
    // Leave a TD armed, then close admission and require the normal halt fence.
    for (unsigned i = 0; i < 1000; i++) {
        keyboard_poll();
        if (!g_result.actual_length) break;
    }
    check(!g_result.actual_length, "arm before retirement");
    neva_println("USB_HID_RETIRE_ARMED");
}

static void keyboard_input_test(void) {
    keyboard_configure(0);
    UsbKeyboardState state = {0};
    unsigned matched = 0, idle = 0, releases = 0, reports = 0;
    const char expected[] = "NevaNeva\n";
    neva_println("USB_HID_READY: type NevaNeva then Enter on the USB keyboard");
    for (unsigned i = 0; i < 150000; i++) {
        keyboard_poll();
        if (!g_result.actual_length) { idle++; sys_sleep(2); continue; }
        reports++;
        UsbKeyChanges changes;
        if (usb_boot_keyboard_report(&state, g_result.data, g_result.actual_length, &changes)) {
            neva_println("USB_HID_REPORT_REJECTED");
            continue;
        }
        for (unsigned j = 0; j < changes.count; j++) {
            UsbKeyEvent* event = &changes.events[j];
            if (!event->pressed) releases++;
            neva_print("USB_HID_KEY: usage="); neva_print_int(event->usage);
            neva_print(" down="); neva_print_int(event->pressed);
            neva_print(" modifiers="); neva_print_int(event->modifiers); neva_putc('\n');
            char value = usb_keyboard_ascii(event);
            if (value && matched < sizeof(expected) - 1)
                matched = value == expected[matched] ? matched + 1 : (value == expected[0] ? 1U : 0U);
        }
        int held = state.modifiers != 0;
        for (unsigned j = 0; j < 6; j++) held |= state.keys[j] != 0;
        if (matched == sizeof(expected) - 1 && !held && idle > 10 && releases >= 9 && reports >= 16) {
            neva_println("USB_HID_INPUT_OK: NevaNeva+Enter press release shift idle");
            neva_println("USB_HID_RING_WRAP_OK: at least 16 reports on 15-entry ring");
            // Arm an idle TD again so final retirement fences pending DMA too.
            keyboard_poll();
            return;
        }
    }
    check(0, "keyboard input deadline");
}
#endif

void main(void) {
    // This profile publishes its worker before initd. Discover its actual PID
    // through the read-only System listing; first verify denial with signal 0
    // before attempting any real signal against the kernel continuation.
    uint32_t processes[8][6];
    int64_t count = (int64_t)sys_rpc(startup("system"), SYSTEM_RPC_PROC_LIST,
                                   (uintptr_t)processes, sizeof(processes));
    check(count >= 3 && processes[0][2] == 0, "worker discovery");
    uint32_t worker = processes[0][0];
    check(sys_kill(worker, 0) == NEVA_STATUS_ACCESS_DENIED, "kernel signal probe denied");
    check(sys_kill(worker, SIGSTOP) == NEVA_STATUS_ACCESS_DENIED, "kernel stop denied");
    check(sys_kill(worker, SIGKILL) == NEVA_STATUS_ACCESS_DENIED, "kernel kill denied");
    neva_println("USB_EL0_WORKER_PROTECTED");
    uint32_t catalog = startup("devices");
    NevaDeviceCatalogInfoV1 info;
    check((int64_t)sys_rpc(catalog, DEVICE_CATALOG_RPC_QUERY, (uintptr_t)&info, sizeof(info)) == 0,
          "catalog query");
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {.header = {
        .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC, .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(NevaDeviceCatalogListV1), .expected_generation = info.generation,
        .entry_capacity = 8,
    }};
    check((int64_t)sys_rpc(catalog, DEVICE_CATALOG_RPC_LIST, (uintptr_t)&listing, sizeof(listing)) == 0,
          "catalog list");
    for (uint32_t i = 0; i < listing.header.entry_count; i++) {
        NevaDeviceCatalogEntryV1* entry = &listing.entries[i];
        if (entry->device_class != NEVA_DEVICE_USB) continue;
        check(!entry->mmio_count && !entry->irq_count && entry->dma_mode == NEVA_DMA_NONE, "resource isolation");
        NevaDeviceCatalogOpenV1 open = {
            .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC, .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(open), .expected_device_id = entry->device_id,
            .expected_generation = info.generation, .entry_index = (uint16_t)i,
            .requested_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT,
        };
        int64_t handle = (int64_t)sys_rpc(catalog, DEVICE_CATALOG_RPC_OPEN, (uintptr_t)&open, sizeof(open));
        check(handle > 0 && handle <= UINT32_MAX, "device open");
        g_device = (uint32_t)handle;
        break;
    }
    check(g_device != 0, "USB device discovery");
    NevaDeviceResourceOpenV1 raw = resource(HANDLE_RIGHT_RPC | HANDLE_RIGHT_WRITE);
    for (uint32_t method = DEVICE_RPC_OPEN_IRQ; method <= DEVICE_RPC_OPEN_DMA_DOMAIN; method++)
        check((int64_t)sys_rpc(g_device, method, (uintptr_t)&raw, sizeof(raw)) == NEVA_STATUS_NOT_SUPPORTED,
              "raw resource denied");
    acquire();
    uint64_t initial_generation = g_result.generation;
    check(open_lease() == NEVA_STATUS_BUSY, "exclusive lease");
    if (initial_generation == 1) {
        // Crash an actual EL0 owner while the independent worker debounces the
        // port. Initd restarts us; the replacement must wait for the halt fence.
        submit((NevaUsbRequestV1){.operation = NEVA_USB_ATTACH, .root_port = 1});
        wait_state(NEVA_USB_RUNNING);
        neva_println("USB_EL0_OWNER_EXIT_ACTIVE");
        sys_exit(77);
    }
    check(initial_generation == 2, "restart generation");
    neva_println("USB_EL0_OWNER_RESTART_OK");
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_SUBMIT, 1, sizeof(NevaUsbRequestV1)) == NEVA_STATUS_FAULT,
          "bad request pointer");
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_QUERY, 1, sizeof(g_result)) == NEVA_STATUS_FAULT,
          "bad result pointer");
    // Fork inherits the token but creates a different Process identity.
    int64_t child = sys_fork();
    check(child >= 0, "fork");
    if (!child) sys_exit(query(g_lease) == NEVA_STATUS_ACCESS_DENIED ? 0 : 1);
    check(sys_wait((uint32_t)child) == 0, "inherited authority rejected");
    // A member exiting retires the entire owning ServiceDomain's lease.
    retire();
    uint32_t old = g_lease;
    acquire();
    check(query(old) == NEVA_STATUS_STALE, "stale lease");
    (void)sys_handle_close(old);
    neva_println("USB_EL0_AUTHORITY_OK");
    for (unsigned i = 0; i < 600; i++) execute((NevaUsbRequestV1){.operation = NEVA_USB_NOOP});
    enumerate();
    for (unsigned i = 0; i < 260; i++) descriptor(0x100, 18);
    neva_println("USB_EL0_RING_WRAP_OK");
#if NEVA_USB_HID_TEST
    uint32_t control = startup("control");
    const NevaStartupInfoV1* boot = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    check(sys_service_call(control, 1, boot->unit_id, boot->instance_generation,
                           0, 0, NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK, "ready notify");
    keyboard_idle_test();
#endif
    retire();
    (void)sys_handle_close(g_lease);
    // An inspect-only lease can query completion but cannot submit or retire.
    NevaDeviceResourceOpenV1 inspection = resource(HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT);
    int64_t handle = (int64_t)sys_rpc(g_device, DEVICE_RPC_OPEN_USB, (uintptr_t)&inspection, sizeof(inspection));
    check(handle > 0 && handle <= UINT32_MAX, "inspect lease");
    g_lease = (uint32_t)handle;
    wait_state(NEVA_USB_READY);
    // SYS_RPC reports a failed handle/rights lookup as the legacy -1.
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_SUBMIT, 0, 0) == -1,
          "write attenuation");
    check((int64_t)sys_rpc(g_lease, USB_HOST_RPC_RETIRE, 0, 0) == -1,
          "admin attenuation");
    (void)sys_handle_close(g_lease);
    acquire();
    enumerate();
#if NEVA_USB_HID_TEST
    keyboard_input_test();
#endif
    retire();
    (void)sys_handle_close(g_lease);
    neva_println("USB_EL0_CLOSE_REOPEN_OK");
#if !NEVA_USB_HID_TEST
    uint32_t control = startup("control");
    const NevaStartupInfoV1* boot = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    check(sys_service_call(control, 1, boot->unit_id, boot->instance_generation,
                           0, 0, NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK, "ready notify");
#endif
#if NEVA_USB_HID_TEST
    neva_println("USB_HID_QUALIFIED");
#endif
    neva_println("USB_EL0_QUALIFIED");
    for (;;) sys_sleep(1000);
}
