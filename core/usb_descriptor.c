#include "usb_descriptor.h"

int usb_configuration_parse(const uint8_t* bytes, size_t size, UsbConfigurationSummary* out) {
    if (!bytes || !out || size < 9 || size > USB_PROBE_CONFIG_MAX || bytes[0] != 9
        || bytes[1] != 2 || ((size_t)bytes[2] | (size_t)bytes[3] << 8) != size
        || !bytes[5]) return -1;
    UsbConfigurationSummary result = {.configuration = bytes[5]};
    uint8_t distinct = 0, endpoints = 0, expected = 0;
    uint32_t endpoint_mask = 0;
    for (size_t offset = 9; offset < size;) {
        if (size - offset < 2) return -1;
        size_t length = bytes[offset];
        uint8_t type = bytes[offset + 1];
        if (length < 2 || length > size - offset) return -1;
        const uint8_t* d = bytes + offset;
        if (type == 2 || type == 1) return -1;
        if (type == 4) {
            if (length != 9 || result.interface_count == USB_PROBE_INTERFACES_MAX
                || endpoints != expected) return -1;
            int seen = 0;
            for (uint8_t i = 0; i < result.interface_count; i++) {
                if (result.interfaces[i].number != d[2]) continue;
                if (result.interfaces[i].alternate == d[3]) return -1;
                seen = 1;
            }
            if (!seen) distinct++;
            result.interfaces[result.interface_count++] = (UsbInterfaceSummary){
                .number = d[2], .alternate = d[3], .class_code = d[5],
                .subclass = d[6], .protocol = d[7], .endpoints = d[4],
            };
            endpoints = 0;
            expected = d[4];
            endpoint_mask = 0;
        } else if (type == 5) {
            if (length < 7 || !result.interface_count || endpoints == expected
                || !(d[2] & 15) || (d[2] & 0x70) || !(d[4] | ((d[5] & 7) << 8))) return -1;
            uint32_t bit = 1U << ((d[2] & 15) + ((d[2] & 0x80) ? 16 : 0));
            if (endpoint_mask & bit) return -1;
            endpoint_mask |= bit;
            endpoints++;
        }
        offset += length;
    }
    if (!distinct || distinct != bytes[4] || endpoints != expected) return -1;
    *out = result;
    return 0;
}
