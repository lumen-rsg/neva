//
// Created by cv2 on 27.03.2026.
//

#pragma once

#include "object.h"

// Forward declare the console interface
typedef struct IConsole IConsole;

// Console Contract
typedef struct {
    INevaObjectVTable base_vtable;

    void (*putc)(IConsole* self, char c);
    void (*print)(IConsole* self, const char* str);
    // NEW: Read a character
    char (*getc)(IConsole* self);
} IConsoleVTable;

// The Console Object
struct IConsole {
    NevaObject base; // Inherit base object state
};

// Syntactic sugar for calling methods
static inline void console_print(IConsole* console, const char* str) {
    const IConsoleVTable* vtable = (const IConsoleVTable*)console->base.vtable;
    vtable->print(console, str);
}

