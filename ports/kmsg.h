#pragma once

#include <stdint.h>
#include <stddef.h>

// Initialize the kernel message ring buffer. Call once before any kmsg output.
void kmsg_init(void);

// Write a message into the ring buffer with [seconds.milliseconds] timestamp.
// Also outputs to the console if g_console is available.
// Safe to call before kmsg_init (no-ops).
void kmsg_write(int level, const char* msg);

// Read from the kernel log buffer at the given logical byte offset.
// Returns the number of bytes copied into buf. 0 when no more data.
size_t kmsg_read(char* buf, size_t bufsize, size_t offset);

// Return the total number of bytes ever written (monotonically increasing).
size_t kmsg_total_written(void);
