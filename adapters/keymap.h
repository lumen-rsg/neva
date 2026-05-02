//
// US keyboard scancode → character mapping
// Indexed by Linux evdev keycode (0–111).
// 0 = no printable character (modifier, function key, etc.)
//
#pragma once

#include <stdint.h>

#define KEYMAP_MAX 112

static const char keymap_unshifted[KEYMAP_MAX] = {
    0,    // 0
    0,    // 1  KEY_ESC
    '1',  // 2  KEY_1
    '2',  // 3  KEY_2
    '3',  // 4  KEY_3
    '4',  // 5  KEY_4
    '5',  // 6  KEY_5
    '6',  // 7  KEY_6
    '7',  // 8  KEY_7
    '8',  // 9  KEY_8
    '9',  // 10 KEY_9
    '0',  // 11 KEY_0
    '-',  // 12 KEY_MINUS
    '=',  // 13 KEY_EQUAL
    '\b', // 14 KEY_BACKSPACE
    '\t', // 15 KEY_TAB
    'q',  // 16 KEY_Q
    'w',  // 17 KEY_W
    'e',  // 18 KEY_E
    'r',  // 19 KEY_R
    't',  // 20 KEY_T
    'y',  // 21 KEY_Y
    'u',  // 22 KEY_U
    'i',  // 23 KEY_I
    'o',  // 24 KEY_O
    'p',  // 25 KEY_P
    '[',  // 26 KEY_LEFTBRACE
    ']',  // 27 KEY_RIGHTBRACE
    '\n', // 28 KEY_ENTER
    0,    // 29 KEY_LEFTCTRL
    'a',  // 30 KEY_A
    's',  // 31 KEY_S
    'd',  // 32 KEY_D
    'f',  // 33 KEY_F
    'g',  // 34 KEY_G
    'h',  // 35 KEY_H
    'j',  // 36 KEY_J
    'k',  // 37 KEY_K
    'l',  // 38 KEY_L
    ';',  // 39 KEY_SEMICOLON
    '\'', // 40 KEY_APOSTROPHE
    '`',  // 41 KEY_GRAVE
    0,    // 42 KEY_LEFTSHIFT
    '\\', // 43 KEY_BACKSLASH
    'z',  // 44 KEY_Z
    'x',  // 45 KEY_X
    'c',  // 46 KEY_C
    'v',  // 47 KEY_V
    'b',  // 48 KEY_B
    'n',  // 49 KEY_N
    'm',  // 50 KEY_M
    ',',  // 51 KEY_COMMA
    '.',  // 52 KEY_DOT
    '/',  // 53 KEY_SLASH
    0,    // 54 KEY_RIGHTSHIFT
    0,    // 55
    0,    // 56 KEY_LEFTALT
    ' ',  // 57 KEY_SPACE
    0,    // 58 KEY_CAPSLOCK
    // 59-111: F-keys, navigation, keypad — no printable output
    0,0,0,0,0, 0,0,0,0,0,  // 59-68  F1-F10
    0,0,                    // 69-70  NUMLOCK, SCROLLLOCK
    0,0,0,0,0, 0,0,0,0,0,  // 71-80  keypad
    0,0,0,0,0, 0,0,0,0,0,  // 81-90
    0,0,0,0,0, 0,0,0,0,0,  // 91-100
    0,0,                    // 101-102
    0,0,0,0,0,0,0,0,       // 103-110
    0,                      // 111
};

static const char keymap_shifted[KEYMAP_MAX] = {
    0,    // 0
    0,    // 1  KEY_ESC
    '!',  // 2  KEY_1
    '@',  // 3  KEY_2
    '#',  // 4  KEY_3
    '$',  // 5  KEY_4
    '%',  // 6  KEY_5
    '^',  // 7  KEY_6
    '&',  // 8  KEY_7
    '*',  // 9  KEY_8
    '(',  // 10 KEY_9
    ')',  // 11 KEY_0
    '_',  // 12 KEY_MINUS
    '+',  // 13 KEY_EQUAL
    '\b', // 14 KEY_BACKSPACE
    '\t', // 15 KEY_TAB
    'Q',  // 16 KEY_Q
    'W',  // 17 KEY_W
    'E',  // 18 KEY_E
    'R',  // 19 KEY_R
    'T',  // 20 KEY_T
    'Y',  // 21 KEY_Y
    'U',  // 22 KEY_U
    'I',  // 23 KEY_I
    'O',  // 24 KEY_O
    'P',  // 25 KEY_P
    '{',  // 26 KEY_LEFTBRACE
    '}',  // 27 KEY_RIGHTBRACE
    '\n', // 28 KEY_ENTER
    0,    // 29 KEY_LEFTCTRL
    'A',  // 30 KEY_A
    'S',  // 31 KEY_S
    'D',  // 32 KEY_D
    'F',  // 33 KEY_F
    'G',  // 34 KEY_G
    'H',  // 35 KEY_H
    'J',  // 36 KEY_J
    'K',  // 37 KEY_K
    'L',  // 38 KEY_L
    ':',  // 39 KEY_SEMICOLON
    '"',  // 40 KEY_APOSTROPHE
    '~',  // 41 KEY_GRAVE
    0,    // 42 KEY_LEFTSHIFT
    '|',  // 43 KEY_BACKSLASH
    'Z',  // 44 KEY_Z
    'X',  // 45 KEY_X
    'C',  // 46 KEY_C
    'V',  // 47 KEY_V
    'B',  // 48 KEY_B
    'N',  // 49 KEY_N
    'M',  // 50 KEY_M
    '<',  // 51 KEY_COMMA
    '>',  // 52 KEY_DOT
    '?',  // 53 KEY_SLASH
    0,    // 54 KEY_RIGHTSHIFT
    0,    // 55
    0,    // 56 KEY_LEFTALT
    ' ',  // 57 KEY_SPACE
    0,    // 58 KEY_CAPSLOCK
    0,0,0,0,0, 0,0,0,0,0,
    0,0,
    0,0,0,0,0, 0,0,0,0,0,
    0,0,0,0,0, 0,0,0,0,0,
    0,0,0,0,0, 0,0,0,0,0,
    0,0,
    0,0,0,0,0,0,0,0,
    0,
};
