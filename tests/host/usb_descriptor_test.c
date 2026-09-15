#include "usb_descriptor.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

static const uint8_t keyboard[] = {
    9,2,34,0,1,1,0,0x80,50,
    9,4,0,0,1,3,1,1,0,
    9,0x21,0x11,1,0,1,0x22,63,0,
    7,5,0x81,3,8,0,1,
};

int main(void) {
    UsbConfigurationSummary out;
    assert(!usb_configuration_parse(keyboard, sizeof(keyboard), &out));
    assert(out.interface_count == 1 && out.configuration == 1);
    assert(out.interfaces[0].class_code == 3 && out.interfaces[0].protocol == 1);
    assert(usb_configuration_parse(NULL, 34, &out) == -1);
    assert(usb_configuration_parse(keyboard, 34, NULL) == -1);
    for (size_t n = 0; n < sizeof(keyboard); n++)
        assert(usb_configuration_parse(keyboard, n, &out) == -1);
    uint8_t bad[USB_PROBE_CONFIG_MAX + 1];
    const size_t offsets[] = {0,1,2,4,5,9,13,18,27,29,31};
    const uint8_t values[] = {0,1,33,2,0,0,2,255,6,0x80,0};
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        memcpy(bad, keyboard, sizeof(keyboard));
        bad[offsets[i]] = values[i];
        memset(&out, 0xa5, sizeof(out));
        UsbConfigurationSummary before = out;
        assert(usb_configuration_parse(bad, sizeof(keyboard), &out) == -1);
        assert(!memcmp(&before, &out, sizeof(out)));
    }
    // Alternate settings count as one interface; duplicate identities fail.
    memcpy(bad, keyboard, sizeof(keyboard));
    memcpy(bad + 34, keyboard + 9, 25);
    bad[2] = 59;
    assert(usb_configuration_parse(bad, 59, &out) == -1);
    bad[37] = 1;
    assert(!usb_configuration_parse(bad, 59, &out));
    assert(out.interface_count == 2 && out.interfaces[1].alternate == 1);
    // Duplicate endpoint within one alternate setting fails.
    memcpy(bad, keyboard, sizeof(keyboard));
    memcpy(bad + 34, keyboard + 27, 7);
    bad[2] = 41; bad[13] = 2;
    assert(usb_configuration_parse(bad, 41, &out) == -1);
    bad[36] = 0x82;
    assert(!usb_configuration_parse(bad, 41, &out));
    // Class-specific opaque payloads are allowed, but never escape wTotalLength.
    memcpy(bad, keyboard, sizeof(keyboard));
    bad[2] = 36; bad[34] = 2; bad[35] = 0xff;
    assert(!usb_configuration_parse(bad, 36, &out));
    bad[34] = 3;
    assert(usb_configuration_parse(bad, 36, &out) == -1);
    assert(usb_configuration_parse(bad, sizeof(bad), &out) == -1);
    puts("USB descriptor bounds, malformed records, alternatives and endpoints: PASS");
}
