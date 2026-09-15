#pragma once

#include <stddef.h>
#include <stdint.h>

#define USB_PROBE_CONFIG_MAX 512U
#define USB_PROBE_INTERFACES_MAX 8U

typedef struct {
    uint8_t number, alternate, class_code, subclass, protocol, endpoints;
} UsbInterfaceSummary;

typedef struct {
    uint8_t configuration, interface_count;
    UsbInterfaceSummary interfaces[USB_PROBE_INTERFACES_MAX];
} UsbConfigurationSummary;

// Parse a complete bounded configuration; reject malformed lengths/counts.
int usb_configuration_parse(const uint8_t* bytes, size_t size, UsbConfigurationSummary* out);
