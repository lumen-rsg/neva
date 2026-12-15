#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

// ============================================================================
// RPC Method Numbers (mirrored from kernel port headers)
// ============================================================================

// Console RPC methods (ports/console.h)
#define CONSOLE_RPC_PUTC                 1  // arg0 = char
#define CONSOLE_RPC_PRINT                2  // arg0 = string pointer
#define CONSOLE_RPC_GETC                 3  // returns char (0 if none)
#define CONSOLE_RPC_SET_CURSOR           4  // arg0 = row, arg1 = col
#define CONSOLE_RPC_GET_CURSOR           5  // returns (row << 32) | col
#define CONSOLE_RPC_GET_SIZE             6  // returns (rows << 32) | cols
#define CONSOLE_RPC_CLEAR                7  // clears entire screen
#define CONSOLE_RPC_CLEAR_LINE           8  // arg0: 0=cursor-to-EOL, 1=whole-line
#define CONSOLE_RPC_PUT_AT               9  // arg0 = char, arg1 = (row << 16) | col
#define CONSOLE_RPC_SHOW_CURSOR          10 // arg0: 1=show, 0=hide
#define CONSOLE_RPC_DUP_READ_EVENT       11 // returns a read Event capability
#define CONSOLE_RPC_REGISTER_READ_EVENT  12 // admin: arg0 = writable Event
#define CONSOLE_RPC_READ_OUTPUT          13 // arg0=buf or 0 for total, arg1=len, arg2=offset
#define CONSOLE_RPC_DUP_OUTPUT_EVENT     14 // returns a read Event capability for console output
#define CONSOLE_RPC_SET_UART_MUTE        15 // admin: arg0=1 mute UART TX, arg0=0 unmute

// Navigation key codes (produced by kernel input driver)
#define NEVA_KEY_UP    0x80
#define NEVA_KEY_DOWN  0x81
#define NEVA_KEY_LEFT  0x82
#define NEVA_KEY_RIGHT 0x83

// System diagnostics shape is canonical in ports/system.h.
#define SYSTEM_INPUT_STATS_WORDS 8

// Framebuffer device RPC methods (ports/fb.h)
#define FB_RPC_GET_INFO 1 // returns (width << 32) | height
#define FB_RPC_MAP      2 // returns SHM handle wrapping framebuffer
#define FB_RPC_FLUSH    3 // arg0=x, arg1=y, arg2=(w<<16)|h

// Input device RPC methods (ports/input.h)
#define INPUT_RPC_GET_RAW 10 // arg0=buf_ptr, arg1=max_count -> event count

// Input event types and constants (mirrored from ports/input.h)
typedef struct {
    uint16_t type;
    uint16_t code;
    int32_t value;
} NevaInputEvent;

#define NEVA_EV_KEY    0x01
#define NEVA_EV_REL    0x02
#define NEVA_REL_X     0x00
#define NEVA_REL_Y     0x01
#define NEVA_REL_WHEEL 0x08
#define NEVA_BTN_LEFT   0x110
#define NEVA_BTN_RIGHT  0x111
#define NEVA_BTN_MIDDLE 0x112

// VFS RPC methods (ports/vfs.h)
#define VFS_RPC_OPEN      1 // arg0 = path -> returns file handle
#define VFS_RPC_LIST      2 // arg0 = buf, arg1 = size, arg2 = subpath -> bytes written
#define VFS_RPC_CREATE    3 // arg0 = path, arg1 = mode (0 means 0644) -> handle or -1
#define VFS_RPC_UNLINK    4 // arg0 = path -> 0 or -1
#define VFS_RPC_MKDIR     5 // arg0 = path -> 0 or -1
#define VFS_RPC_RMDIR     6 // arg0 = path -> 0 or -1
#define VFS_RPC_RENAME    7 // arg0 = old_path, arg1 = new_path -> 0 or -1
#define VFS_RPC_LINK      8 // arg0 = existing_path, arg1 = new_path -> 0 or -1
#define VFS_RPC_OPEN_EXEC 9 // arg0 = path -> executable file handle or error

// File RPC methods (ports/vfs.h)
#define FILE_RPC_READ   1 // arg0 = buf, arg1 = max_size -> bytes read
#define FILE_RPC_WRITE  2 // arg0 = buf, arg1 = size -> bytes written
#define FILE_RPC_CLOSE  3
#define FILE_RPC_SIZE   4 // -> file size
#define FILE_RPC_SEEK   5 // arg0 = position -> new position
#define FILE_RPC_STAT   6 // -> {mode, uid, gid, size, flags} packed
#define FILE_RPC_CHMOD  7 // arg0 = new_mode -> 0 or -1
#define FILE_RPC_CHOWN  8 // arg0 = uid, arg1 = gid -> 0 or -1
#define FILE_RPC_IO_MAX 4096U

// Net RPC methods (ports/net.h)
#define NET_RPC_SEND       1 // arg0 = buf_ptr, arg1 = buf_len
#define NET_RPC_RECV       2 // arg0 = buf_ptr, arg1 = buf_size
#define NET_RPC_GET_MAC    3 // arg0 = mac_out_ptr (6 bytes)
#define NET_RPC_GET_STATUS 4 // returns link status byte

static inline uint64_t sys_rpc(uint32_t handle, uint32_t method,
                               uint64_t arg0, uint64_t arg1) {
    return neva_arch_syscall5(SYS_RPC, handle, method, arg0, arg1, 0);
}

// Extended RPC with arg2 for path-based VFS operations.
static inline uint64_t sys_rpc5(uint32_t handle, uint32_t method,
                                uint64_t arg0, uint64_t arg1, uint64_t arg2) {
    return neva_arch_syscall5(SYS_RPC, handle, method, arg0, arg1, arg2);
}
