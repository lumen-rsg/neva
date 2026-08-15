//
// Created by cv2 on 27.03.2026.
//

#pragma once

#include "object.h"

#define CONSOLE_RPC_TEXT_MAX 512U

// Forward declare the console interface
typedef struct IConsole IConsole;

// Console Contract
typedef struct {
    INevaObjectVTable base_vtable;

    void (*putc)(IConsole* self, char c);
    void (*print)(IConsole* self, const char* str);
    char (*getc)(IConsole* self);
    void (*set_cursor)(IConsole* self, uint32_t row, uint32_t col);
    uint64_t (*get_cursor)(IConsole* self);   // (row << 32) | col
    uint64_t (*get_size)(IConsole* self);      // (rows << 32) | cols
    void (*clear)(IConsole* self);
    void (*clear_line)(IConsole* self, int mode); // 0=cursor-to-EOL, 1=whole-line
    void (*put_at)(IConsole* self, char c, uint32_t row, uint32_t col);
    void (*show_cursor)(IConsole* self, int visible); // 1=show, 0=hide
} IConsoleVTable;

// Console RPC method numbers
typedef enum {
    CONSOLE_RPC_PUTC        = 1,  // arg0 = char
    CONSOLE_RPC_PRINT       = 2,  // arg0 = string pointer
    CONSOLE_RPC_GETC        = 3,  // returns char (0 if none available)
    CONSOLE_RPC_SET_CURSOR  = 4,  // arg0 = row, arg1 = col
    CONSOLE_RPC_GET_CURSOR  = 5,  // returns (row << 32) | col
    CONSOLE_RPC_GET_SIZE    = 6,  // returns (rows << 32) | cols
    CONSOLE_RPC_CLEAR       = 7,  // clears entire screen
    CONSOLE_RPC_CLEAR_LINE  = 8,  // arg0: 0=cursor-to-EOL, 1=whole-line
    CONSOLE_RPC_PUT_AT      = 9,  // arg0 = char, arg1 = (row << 16) | col
    CONSOLE_RPC_SHOW_CURSOR = 10, // arg0: 1=show, 0=hide
    CONSOLE_RPC_DUP_READ_EVENT = 11, // returns a read Event capability
    CONSOLE_RPC_REGISTER_READ_EVENT = 12, // admin: arg0 = writable Event
} ConsoleRpc;

// The Console Object
struct IConsole {
    NevaObject base; // Inherit base object state
};

// Syntactic sugar for calling methods
static inline void console_print(IConsole* console, const char* str) {
    const IConsoleVTable* vtable = (const IConsoleVTable*)console->base.vtable;
    vtable->print(console, str);
}
