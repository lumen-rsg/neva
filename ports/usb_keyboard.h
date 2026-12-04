#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t configuration, interface_number, endpoint, interval;
    uint16_t packet_size;
} UsbBootKeyboard;

// Select exactly one default-alternate boot keyboard with one interrupt-IN
// endpoint. No report-descriptor interpreter, hubs or high-bandwidth endpoints.
int usb_boot_keyboard_find(const uint8_t*, size_t, UsbBootKeyboard*);

typedef struct { uint8_t modifiers, keys[6]; } UsbKeyboardState;
typedef struct { uint8_t usage, pressed, modifiers; } UsbKeyEvent;
typedef struct { uint8_t count; UsbKeyEvent events[20]; } UsbKeyChanges;

// Transactional: malformed/rollover reports leave both state and output intact.
// Modifier usages E0..E7, then key releases and presses; no synthetic auto-repeat.
int usb_boot_keyboard_report(UsbKeyboardState*, const uint8_t*, size_t, UsbKeyChanges*);
char usb_keyboard_ascii(const UsbKeyEvent*);
