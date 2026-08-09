#pragma once

#include <stdint.h>
#include <stddef.h>

#define KMSG_CPU_RING_SIZE 4096U
#define KMSG_RECORD_MAX    512U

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

// Read the log stream produced by one logical CPU. The offset is local to that
// CPU's stream and follows the same monotonically increasing semantics as
// kmsg_read(). Invalid CPU IDs return zero.
size_t kmsg_read_cpu(uint32_t cpu_id, char* buf, size_t bufsize, size_t offset);
size_t kmsg_total_written_cpu(uint32_t cpu_id);

#ifdef NEVA_HOST_TEST
// Host tests use an explicit thread-local CPU ID instead of TPIDR_EL1.
void kmsg_test_set_cpu_id(uint32_t cpu_id);
#endif
