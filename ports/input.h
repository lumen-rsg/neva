#pragma once

#include "object.h"
#include <stdint.h>

// ============================================================================
// Virtio-Input Event (matches device wire format, 8 bytes)
// ============================================================================

typedef struct {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} InputEvent;

_Static_assert(sizeof(InputEvent) == 8, "InputEvent must be 8 bytes");

// Event types (Linux evdev constants)
#define EV_SYN    0x00
#define EV_KEY    0x01
#define EV_REL    0x02

// Relative axes (mouse)
#define REL_X     0x00
#define REL_Y     0x01
#define REL_WHEEL 0x08

// ============================================================================
// Key Codes (subset of Linux evdev keycodes)
// ============================================================================

#define KEY_ESC        1
#define KEY_1          2
#define KEY_2          3
#define KEY_3          4
#define KEY_4          5
#define KEY_5          6
#define KEY_6          7
#define KEY_7          8
#define KEY_8          9
#define KEY_9          10
#define KEY_0          11
#define KEY_MINUS     12
#define KEY_EQUAL     13
#define KEY_BACKSPACE 14
#define KEY_TAB       15
#define KEY_Q         16
#define KEY_W         17
#define KEY_E         18
#define KEY_R         19
#define KEY_T         20
#define KEY_Y         21
#define KEY_U         22
#define KEY_I         23
#define KEY_O         24
#define KEY_P         25
#define KEY_LEFTBRACE  26
#define KEY_RIGHTBRACE 27
#define KEY_ENTER     28
#define KEY_LEFTCTRL  29
#define KEY_A         30
#define KEY_S         31
#define KEY_D         32
#define KEY_F         33
#define KEY_G         34
#define KEY_H         35
#define KEY_J         36
#define KEY_K         37
#define KEY_L         38
#define KEY_SEMICOLON 39
#define KEY_APOSTROPHE 40
#define KEY_GRAVE     41
#define KEY_LEFTSHIFT 42
#define KEY_BACKSLASH 43
#define KEY_Z         44
#define KEY_X         45
#define KEY_C         46
#define KEY_V         47
#define KEY_B         48
#define KEY_N         49
#define KEY_M         50
#define KEY_COMMA     51
#define KEY_DOT       52
#define KEY_SLASH     53
#define KEY_RIGHTSHIFT 54
#define KEY_LEFTALT   56
#define KEY_SPACE     57
#define KEY_CAPSLOCK  58

// Navigation keys (Linux evdev keycodes)
#define KEY_UP        103
#define KEY_LEFT      105
#define KEY_RIGHT     106
#define KEY_DOWN      108

// Mouse button codes (in EV_KEY space)
#define BTN_LEFT     0x110
#define BTN_RIGHT    0x111
#define BTN_MIDDLE   0x112

// ============================================================================
// Keyboard Ring Buffer
// ============================================================================

#define KBD_BUF_SIZE 256

// ============================================================================
// Mouse State
// ============================================================================

typedef struct {
    int32_t  x;
    int32_t  y;
    int32_t  wheel;
    uint8_t  buttons;  // Bit 0=left, 1=right, 2=middle
} MouseState;

// Pointer-free operational counters exported through the System object. Keep
// this contract stable: it is safe for production callers and deliberately
// excludes MMIO addresses, ring pointers, and kernel object addresses.
typedef struct {
    uint64_t irq_count;
    uint64_t key_count;
    uint64_t device_count;
    uint64_t spi;
    uint64_t transport_index;
    uint64_t queue_driver_index;
    uint64_t queue_device_index;
    uint64_t device_failed;
} InputDiagnostics;

#define INPUT_DIAGNOSTICS_WORDS (sizeof(InputDiagnostics) / sizeof(uint64_t))

void input_get_diagnostics(InputDiagnostics* diagnostics);

// ============================================================================
// IInputDevice Interface
// ============================================================================

typedef struct IInputDevice IInputDevice;

typedef struct {
    INevaObjectVTable base_vtable;

    // Read next decoded character, returns 0 if none available
    char (*getc)(IInputDevice* self);

    // Snapshot current mouse state
    void (*get_mouse)(IInputDevice* self, MouseState* out);
} IInputDeviceVTable;

// Input device RPC methods (via sys_rpc)
#define INPUT_RPC_GET_RAW   10  // arg0=buf_ptr, arg1=max_count -> event count

struct IInputDevice {
    NevaObject base;
};
