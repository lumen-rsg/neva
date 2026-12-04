#include "usb_keyboard.h"
#include "usb_descriptor.h"

int usb_boot_keyboard_find(const uint8_t* bytes, size_t size, UsbBootKeyboard* out) {
    UsbConfigurationSummary summary;
    if (!out || usb_configuration_parse(bytes, size, &summary)) return -1;
    UsbBootKeyboard result = {.configuration = summary.configuration};
    int selected = 0, found = 0;
    for (size_t offset = 9; offset < size; offset += bytes[offset]) {
        const uint8_t* d = bytes + offset;
        if (d[1] == 4) {
            selected = !d[3] && d[5] == 3 && d[6] == 1 && d[7] == 1;
            if (selected) {
                if (found || d[4] != 1) return -1;
                result.interface_number = d[2];
            }
        } else if (d[1] == 5 && selected) {
            uint16_t packet = d[4] | ((uint16_t)d[5] << 8);
            if (found || d[0] != 7 || !(d[2] & 0x80) || d[3] != 3
                || packet < 8 || packet > 64 || !d[6]) return -1;
            result.endpoint = d[2];
            result.interval = d[6];
            result.packet_size = packet;
            found = 1;
        }
    }
    if (!found) return -1;
    *out = result;
    return 0;
}

static int contains(const uint8_t* keys, uint8_t usage) {
    for (size_t i = 0; i < 6; i++) if (keys[i] == usage) return 1;
    return 0;
}

int usb_boot_keyboard_report(UsbKeyboardState* state, const uint8_t* bytes, size_t size,
                             UsbKeyChanges* out) {
    if (!state || !bytes || !out || size != 8 || bytes[1]) return -1;
    for (size_t i = 2; i < 8; i++) {
        if (!bytes[i]) continue;
        // ErrorRollOver, POSTFail, ErrorUndefined are not key presses.
        if (bytes[i] <= 3 || bytes[i] >= 0xe0) return -1;
        for (size_t j = 2; j < i; j++) if (bytes[j] == bytes[i]) return -1;
    }
    UsbKeyChanges changes = {0};
    for (uint8_t i = 0; i < 8; i++) {
        if ((state->modifiers ^ bytes[0]) & (1U << i))
            changes.events[changes.count++] = (UsbKeyEvent){(uint8_t)(0xe0 + i),
                (uint8_t)((bytes[0] >> i) & 1), bytes[0]};
    }
    for (size_t i = 0; i < 6; i++) {
        uint8_t usage = state->keys[i];
        if (usage && !contains(bytes + 2, usage))
            changes.events[changes.count++] = (UsbKeyEvent){usage, 0, bytes[0]};
    }
    for (size_t i = 2; i < 8; i++) {
        uint8_t usage = bytes[i];
        if (usage && !contains(state->keys, usage))
            changes.events[changes.count++] = (UsbKeyEvent){usage, 1, bytes[0]};
    }
    state->modifiers = bytes[0];
    for (size_t i = 0; i < 6; i++) state->keys[i] = bytes[i + 2];
    *out = changes;
    return 0;
}

char usb_keyboard_ascii(const UsbKeyEvent* event) {
    if (!event || !event->pressed || (event->modifiers & ~0x22U)) return 0;
    uint8_t key = event->usage;
    int shift = (event->modifiers & 0x22) != 0;
    if (key >= 4 && key <= 29) return (char)((shift ? 'A' : 'a') + key - 4);
    if (key >= 30 && key <= 39) return (shift ? "!@#$%^&*()" : "1234567890")[key - 30];
    if (key == 40) return '\n';
    if (key == 42) return '\b';
    if (key == 43) return '\t';
    if (key == 44) return ' ';
    return 0;
}
