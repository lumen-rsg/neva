// Privileged transport client. USB descriptor policy is separate from xHCI DMA.
#include "usb_probe.h"
#include "../ports/usb_transport.h"
#include "usb_descriptor.h"
#include "debug.h"

#define PROBE_OWNER 0x555342U

int usb_probe_enabled(void) { return 1; }

static NevaStatus execute(UsbTransport* transport, uint64_t generation,
                          UsbTransportRequest request, UsbTransportResult* result) {
    return usb_transport_execute(transport, PROBE_OWNER, generation, &request, result);
}

static int read_descriptor(UsbTransport* t, uint64_t generation, uint8_t type,
                           uint16_t length, UsbTransportResult* result) {
    UsbTransportRequest request = {
        .operation = USB_TRANSPORT_CONTROL, .request_type = 0x80,
        .request = 6, .value = (uint16_t)type << 8, .length = length,
    };
    return execute(t, generation, request, result) != NEVA_STATUS_OK;
}

static int attach_and_read(UsbTransport* t, uint64_t generation, UsbTransportResult* result, uint32_t* speed) {
    if (execute(t, generation, (UsbTransportRequest){.operation = USB_TRANSPORT_ATTACH, .root_port = 1},
                result) != NEVA_STATUS_OK) return -1;
    if (speed) *speed = result->speed;
    if (read_descriptor(t, generation, 1, 8, result) || result->actual_length != 8
        || result->data[0] != 18 || result->data[1] != 1) return -1;
    // Packet size is descriptor policy. The transport validates the context update.
    if (execute(t, generation, (UsbTransportRequest){.operation = USB_TRANSPORT_EP0_PACKET,
                .packet_size = result->data[7]}, result) != NEVA_STATUS_OK) return -1;
    if (read_descriptor(t, generation, 1, 18, result) || result->actual_length != 18
        || result->data[0] != 18 || result->data[1] != 1 || !result->data[17]) return -1;
    return 0;
}

static int probe(UsbTransport* t, uint64_t* active) {
    UsbTransportResult result;
    if (usb_transport_open(t, PROBE_OWNER, active) != NEVA_STATUS_OK) return -1;
    uint64_t ignored;
    if (usb_transport_open(t, PROBE_OWNER + 1, &ignored) != NEVA_STATUS_BUSY) return -1;
    UsbTransportRequest noop = {.operation = USB_TRANSPORT_NOOP};
    if (usb_transport_execute(t, PROBE_OWNER + 1, *active, &noop, &result) != NEVA_STATUS_ACCESS_DENIED)
        return -1;
    if (execute(t, *active, (UsbTransportRequest){.operation = UINT32_MAX}, &result)
        != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    if (execute(t, *active, (UsbTransportRequest){.operation = USB_TRANSPORT_CONTROL, .length = 513},
                &result) != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    if (execute(t, *active, (UsbTransportRequest){.operation = USB_TRANSPORT_EP0_PACKET, .packet_size = 9},
                &result) != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    if (execute(t, *active, (UsbTransportRequest){.operation = USB_TRANSPORT_CONTROL,
                .request = 5, .value = 17}, &result) != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    if (execute(t, *active, (UsbTransportRequest){.operation = USB_TRANSPORT_CONTROL}, &result)
        != NEVA_STATUS_BAD_STATE) return -1;
    LOG_INFO0("USB_TRANSPORT_REJECTIONS_OK\n");
    for (unsigned i = 0; i < 600; i++)
        if (execute(t, *active, noop, &result) != NEVA_STATUS_OK) return -1;
    LOG_INFO0("USB_PROBE_COMMAND_WRAP_OK: 600 correlated completions\n");
    if (attach_and_read(t, *active, &result, NULL)) return -1;
    uint16_t vendor = result.data[8] | ((uint16_t)result.data[9] << 8);
    uint16_t product = result.data[10] | ((uint16_t)result.data[11] << 8);
    LOG_INFO_X("USB_PROBE: vendor=", vendor);
    LOG_INFO_X("USB_PROBE: product=", product);
    LOG_INFO0("USB_PROBE_DEVICE_DESCRIPTOR_OK\n");
    if (read_descriptor(t, *active, 2, 9, &result) || result.actual_length != 9) return -1;
    uint16_t bytes = result.data[2] | ((uint16_t)result.data[3] << 8);
    if (bytes < 9 || bytes > USB_PROBE_CONFIG_MAX || read_descriptor(t, *active, 2, bytes, &result)
        || result.actual_length != bytes) return -1;
    UsbConfigurationSummary configuration;
    if (usb_configuration_parse(result.data, bytes, &configuration)) return -1;
    LOG_INFO_U("USB_PROBE: configuration bytes=", bytes);
    LOG_INFO_U("USB_PROBE: interface descriptors=", configuration.interface_count);
    for (unsigned i = 0; i < configuration.interface_count; i++) {
        const UsbInterfaceSummary* interface = &configuration.interfaces[i];
        LOG_INFO_U("USB_PROBE: interface=", interface->number);
        LOG_INFO_U("USB_PROBE: class=", interface->class_code);
        LOG_INFO_U("USB_PROBE: subclass=", interface->subclass);
        LOG_INFO_U("USB_PROBE: protocol=", interface->protocol);
        LOG_INFO_U("USB_PROBE: endpoints=", interface->endpoints);
    }
    if (read_descriptor(t, *active, 2, USB_TRANSPORT_DATA_MAX, &result)
        || result.actual_length != bytes) return -1;
    for (size_t i = bytes; i < sizeof(result.data); i++) if (result.data[i]) return -1;
    LOG_INFO0("USB_TRANSPORT_SHORT_READ_OK\n");
    // SET_CONFIGURATION(0) is a benign no-data control OUT while still addressed.
    if (execute(t, *active, (UsbTransportRequest){.operation = USB_TRANSPORT_CONTROL, .request = 9},
                &result) != NEVA_STATUS_OK || result.actual_length) return -1;
    LOG_INFO0("USB_TRANSPORT_NO_DATA_OK\n");
    for (unsigned i = 0; i < 260; i++)
        if (read_descriptor(t, *active, 1, 18, &result) || result.actual_length != 18
            || (result.data[8] | ((uint16_t)result.data[9] << 8)) != vendor
            || (result.data[10] | ((uint16_t)result.data[11] << 8)) != product) return -1;
    LOG_INFO0("USB_TRANSPORT_TRANSFER_WRAP_OK: 260 descriptor reads\n");
    uint64_t retired = *active;
    if (usb_transport_retire(t, PROBE_OWNER + 1, retired) != NEVA_STATUS_ACCESS_DENIED
        || usb_transport_retire(t, PROBE_OWNER, retired) != NEVA_STATUS_OK) return -1;
    *active = 0;
    if (execute(t, retired, noop, &result) != NEVA_STATUS_STALE) return -1;
    if (usb_transport_open(t, PROBE_OWNER, active) != NEVA_STATUS_OK || *active <= retired) return -1;
    if (execute(t, retired, noop, &result) != NEVA_STATUS_STALE || attach_and_read(t, *active, &result, NULL))
        return -1;
    LOG_INFO0("USB_TRANSPORT_REOPEN_OK\n");
    // An unsupported descriptor should stall. Failure must retire DMA, not
    // publish a partial response, and a new lease must recover without reboot.
    UsbTransportResult before = result;
    if (!read_descriptor(t, *active, 0xff, 18, &result)) return -1;
    for (size_t i = 0; i < sizeof(result); i++)
        if (((uint8_t*)&result)[i] != ((uint8_t*)&before)[i]) return -1;
    UsbTransportInfo info;
    usb_transport_query(t, &info);
    if (info.state != USB_TRANSPORT_IDLE) return -1;
    retired = *active;
    *active = 0;
    if (usb_transport_open(t, PROBE_OWNER, active) != NEVA_STATUS_OK || *active <= retired
        || attach_and_read(t, *active, &result, NULL)) return -1;
    LOG_INFO0("USB_TRANSPORT_ERROR_RECOVERY_OK\n");
    if (usb_transport_retire(t, PROBE_OWNER, *active) != NEVA_STATUS_OK) return -1;
    *active = 0;
    usb_transport_query(t, &info);
    if (info.state != USB_TRANSPORT_IDLE) return -1;
    LOG_INFO_U("USB_TRANSPORT: completed requests=", info.completed_requests);
    return 0;
}

void usb_probe_run(void) {
    LOG_INFO0("USB_PROBE_BEGIN: structured transport client, top blue Type-A\n");
    UsbTransport* transport = kernel_usb_transport();
    uint64_t generation = 0;
    int result = probe(transport, &generation);
    if (generation) (void)usb_transport_retire(transport, PROBE_OWNER, generation);
    if (result) LOG_INFO0("USB_PROBE_FAILED\n");
    else {
        LOG_INFO0("USB_TRANSPORT_QUALIFIED\n");
        LOG_INFO0("USB_PROBE_ENUMERATION_OK\n");
    }
}

void usb_probe_inspect(void) {
    LOG_INFO0("USB_INSPECT_BEGIN\n");
    UsbTransport* t = kernel_usb_transport();
    UsbTransportResult result;
    uint64_t generation = 0;
    uint32_t speed;
    int status = -1;
    if (usb_transport_open(t, PROBE_OWNER, &generation) != NEVA_STATUS_OK) goto done;
    if (attach_and_read(t, generation, &result, &speed)) goto done;
    LOG_INFO_U("USB_INSPECT: speed=", speed);
    LOG_INFO_U("USB_INSPECT: vendor=", result.data[8] | ((uint16_t)result.data[9] << 8));
    LOG_INFO_U("USB_INSPECT: product=", result.data[10] | ((uint16_t)result.data[11] << 8));
    LOG_INFO_U("USB_INSPECT: usb_bcd=", result.data[2] | ((uint16_t)result.data[3] << 8));
    LOG_INFO_U("USB_INSPECT: device_class=", result.data[4]);
    if (read_descriptor(t, generation, 2, USB_TRANSPORT_DATA_MAX, &result)) goto done;
    UsbConfigurationSummary configuration;
    if (usb_configuration_parse(result.data, result.actual_length, &configuration)) goto done;
    LOG_INFO_U("USB_INSPECT: configuration=", configuration.configuration);
    LOG_INFO_U("USB_INSPECT: configuration_bytes=", result.actual_length);
    LOG_INFO_U("USB_INSPECT: interfaces=", configuration.interface_count);
    for (size_t i = 0; i < configuration.interface_count; i++) {
        const UsbInterfaceSummary* interface = &configuration.interfaces[i];
        LOG_INFO_U("USB_INSPECT: interface=", interface->number);
        LOG_INFO_U("USB_INSPECT: alternate=", interface->alternate);
        LOG_INFO_U("USB_INSPECT: class=", interface->class_code);
        LOG_INFO_U("USB_INSPECT: subclass=", interface->subclass);
        LOG_INFO_U("USB_INSPECT: protocol=", interface->protocol);
        LOG_INFO_U("USB_INSPECT: endpoints=", interface->endpoints);
    }
    status = 0;
done:
    if (generation && usb_transport_retire(t, PROBE_OWNER, generation) != NEVA_STATUS_OK) status = -1;
    if (status) LOG_INFO0("USB_INSPECT_FAILED\n");
    LOG_INFO0("USB_INSPECT_DONE\n");
}
