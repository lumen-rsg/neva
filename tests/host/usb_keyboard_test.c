#include "usb_keyboard.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

static const uint8_t config[] = {
    9,2,34,0,1,1,0,0x80,50, 9,4,0,0,1,3,1,1,0,
    9,0x21,0x11,1,0,1,0x22,63,0, 7,5,0x81,3,8,0,10,
};
int main(void) {
    UsbBootKeyboard k;
    assert(!usb_boot_keyboard_find(config, sizeof(config), &k));
    assert(k.endpoint == 0x81 && k.packet_size == 8 && k.interval == 10);
    for (size_t n = 0; n < sizeof(config); n++) assert(usb_boot_keyboard_find(config, n, &k));
    const unsigned offsets[] = {12, 15, 16, 29, 30, 31, 32, 33};
    const uint8_t values[] = {1, 0, 2, 1, 2, 7, 8, 0};
    for (size_t n = 0; n < sizeof(offsets) / sizeof(offsets[0]); n++) {
        uint8_t bad[sizeof(config)]; memcpy(bad, config, sizeof(config)); bad[offsets[n]] = values[n];
        UsbBootKeyboard before = k;
        assert(usb_boot_keyboard_find(bad, sizeof(bad), &k));
        assert(!memcmp(&k, &before, sizeof(k)));
    }
    UsbKeyboardState state = {0}; UsbKeyChanges changes;
    uint8_t report[8] = {2,0,17}; // Shift + N
    assert(!usb_boot_keyboard_report(&state, report, 8, &changes));
    assert(changes.count == 2 && changes.events[0].usage == 0xe1);
    assert(usb_keyboard_ascii(&changes.events[1]) == 'N');
    assert(!usb_boot_keyboard_report(&state, report, 8, &changes) && !changes.count);
    // Rollover, duplicate, reserved byte and truncated packets cannot release held keys.
    for (unsigned n = 0; n < 4; n++) {
        uint8_t bad[8] = {2,0,17};
        if (n == 0) bad[2] = 1;
        if (n == 1) bad[3] = 17;
        if (n == 2) bad[1] = 1;
        UsbKeyboardState before = state; UsbKeyChanges prior = changes;
        assert(usb_boot_keyboard_report(&state, bad, n == 3 ? 7 : 8, &changes));
        assert(!memcmp(&state, &before, sizeof(state)) && !memcmp(&changes, &prior, sizeof(changes)));
    }
    memset(report, 0, 8);
    assert(!usb_boot_keyboard_report(&state, report, 8, &changes));
    assert(changes.count == 2 && !changes.events[0].pressed && !changes.events[1].pressed);
    // Six simultaneous replacements plus all modifier transitions = maximum 20 events.
    state = (UsbKeyboardState){.keys = {4,5,6,7,8,9}};
    uint8_t maximum[8] = {255,0,10,11,12,13,14,15};
    assert(!usb_boot_keyboard_report(&state, maximum, 8, &changes) && changes.count == 20);
    assert(!usb_keyboard_ascii(&changes.events[19])); // Ctrl/Alt/GUI never become text.
    puts("USB boot keyboard descriptor selection, transitions, modifiers and malformed reports: PASS");
}
