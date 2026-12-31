#include "kmsg.h"
#include "debug.h"
#include "arch_cpu.h"
#include "spinlock.h"
#include "console.h"
#include "cpulocal.h"
#ifndef NEVA_HOST_TEST
#include "panic.h"
#endif
#include <stddef.h>

// Log levels (must match debug.h LogLevel values)
#define KMSG_LEVEL_DEBUG 0
#define KMSG_LEVEL_INFO  1
#define KMSG_LEVEL_WARN  2
#define KMSG_LEVEL_ERROR 3

#define KMSG_RING_SIZE 16384U  // 16 KB

typedef struct {
    char ring[KMSG_CPU_RING_SIZE];
    uint32_t head;
    size_t total_written;
} CpuLogRing;

static struct {
    char     ring[KMSG_RING_SIZE];
    uint32_t head;            // Next write position (wraps)
    size_t   total_written;   // Monotonically increasing byte count
    size_t   console_offset;  // Bytes already drained to g_console
    int      console_draining;
    CpuLogRing cpu[MAX_CPUS];
    _Alignas(64) SpinLock lock;
    int      initialized;
} g_kmsg;

// Console for dual-output
extern IConsole* g_console;

static inline uint64_t read_cntpct(void) {
#ifdef NEVA_HOST_TEST
    return 0;
#else
    return arch_counter_read();
#endif
}

// Timer frequency — 62.5 MHz on QEMU virt. We read it once from the
// system register (CNTFRQ_EL0) during init.
static uint32_t g_timer_freq_khz;  // frequency in kHz (to avoid 64-bit division)

// Convert raw counter ticks to milliseconds.
static uint32_t ticks_to_ms(uint64_t ticks) {
    if (g_timer_freq_khz == 0) return 0;
    // ticks / (freq_hz / 1000) = ticks / freq_khz = ms
    // Do the division in 32-bit since freq_khz fits in 32 bits.
    uint32_t freq_khz = g_timer_freq_khz;
    return (uint32_t)(ticks / freq_khz);
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

#define KMSG_RING_MASK     (KMSG_RING_SIZE - 1U)
#define KMSG_CPU_RING_MASK (KMSG_CPU_RING_SIZE - 1U)

_Static_assert((KMSG_RING_SIZE & KMSG_RING_MASK) == 0U,
               "KMSG_RING_SIZE must be a power of two");
_Static_assert((KMSG_CPU_RING_SIZE & KMSG_CPU_RING_MASK) == 0U,
               "KMSG_CPU_RING_SIZE must be a power of two");

static void ring_copy_in(char* ring_buf, uint32_t ring_size, uint32_t* head,
                         size_t* total_written, const char* s, size_t len) {
    if (len == 0U) return;
    if (len >= ring_size) {
        s += len - ring_size;
        *total_written += len - ring_size;
        *head = (uint32_t)((*head + (len - ring_size)) & (ring_size - 1U));
        len = ring_size;
    }
    uint32_t pos = *head;
    uint32_t first = ring_size - pos;
    if (len <= first) {
        __builtin_memcpy(ring_buf + pos, s, len);
    } else {
        __builtin_memcpy(ring_buf + pos, s, first);
        __builtin_memcpy(ring_buf, s + first, len - first);
    }
    *head = (uint32_t)((pos + len) & (ring_size - 1U));
    *total_written += len;
}

static void ring_copy_out(const char* ring_buf, uint32_t ring_size,
                          size_t offset, char* dst, size_t len) {
    if (len == 0U) return;
    uint32_t start = (uint32_t)(offset & (ring_size - 1U));
    uint32_t first = ring_size - start;
    if (len <= first) {
        __builtin_memcpy(dst, ring_buf + start, len);
    } else {
        __builtin_memcpy(dst, ring_buf + start, first);
        __builtin_memcpy(dst + first, ring_buf, len - first);
    }
}

// Write a string into the ring buffer. Returns the number of bytes written.
static size_t ring_write(const char* s, size_t len) {
    ring_copy_in(g_kmsg.ring, KMSG_RING_SIZE, &g_kmsg.head,
                 &g_kmsg.total_written, s, len);
    return len;
}

static void cpu_ring_write(CpuLogRing* ring, const char* data, size_t length) {
    ring_copy_in(ring->ring, KMSG_CPU_RING_SIZE, &ring->head,
                 &ring->total_written, data, length);
}

#ifdef NEVA_HOST_TEST
static _Thread_local uint32_t g_test_cpu_id;

void kmsg_test_set_cpu_id(uint32_t cpu_id) {
    g_test_cpu_id = cpu_id;
}
#endif

static uint32_t current_cpu_id(void) {
#ifdef NEVA_HOST_TEST
    return g_test_cpu_id < MAX_CPUS ? g_test_cpu_id : 0;
#else
    CpuLocal* cpu = cpulocal_get();
    return cpu && cpu->cpu_id < MAX_CPUS ? cpu->cpu_id : 0;
#endif
}

// Format an unsigned 32-bit value as decimal into buf.
// Returns number of characters written.
static int fmt_u32(char* buf, uint32_t val) {
    char tmp[10];
    int pos = 0;
    if (val == 0) {
        buf[0] = '0';
        return 1;
    }
    while (val > 0) {
        tmp[pos++] = '0' + (val % 10);
        val /= 10;
    }
    for (int i = pos - 1; i >= 0; i--) {
        buf[pos - 1 - i] = tmp[i];
    }
    return pos;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void kmsg_init(void) {
    spinlock_init(&g_kmsg.lock);
    g_kmsg.head = 0;
    g_kmsg.total_written = 0;
    g_kmsg.console_offset = 0;
    g_kmsg.console_draining = 0;
    g_kmsg.initialized = 1;

    // Read timer frequency from the system register (written by firmware/QEMU)
    {
#ifdef NEVA_HOST_TEST
        g_timer_freq_khz = 1;
#else
        uint64_t freq = arch_counter_frequency();
        g_timer_freq_khz = (uint32_t)(freq / 1000);
#endif
    }

    // Zero the ring for clean reads
    __builtin_memset(g_kmsg.ring, 0, sizeof(g_kmsg.ring));
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        g_kmsg.cpu[cpu].head = 0;
        g_kmsg.cpu[cpu].total_written = 0;
        __builtin_memset(g_kmsg.cpu[cpu].ring, 0, sizeof(g_kmsg.cpu[cpu].ring));
    }
}

void kmsg_write(int level, const char* msg) {
    if (!g_kmsg.initialized) {
        // Before init — output to console only if available.
        if (g_console) {
            char early[KMSG_RECORD_MAX];
            size_t len = 0;
            const char* tag = kmsg_level_tag(level);
            for (size_t i = 0; tag[i] && len + 1 < sizeof(early); i++) {
                early[len++] = tag[i];
            }
            for (size_t i = 0; msg[i] && len + 1 < sizeof(early); i++) {
                early[len++] = msg[i];
            }
            early[len] = '\0';
            console_print(g_console, early);
        }
        return;
    }

    // Format the timestamp prefix: [SSSSS.mmm cpu=N]
    // Uses the hardware cycle counter (CNTPCT_EL0), which runs from power-on.
    char prefix[32];
    int ppos = 0;
    uint32_t cpu_id = current_cpu_id();
    {
        uint32_t ms = ticks_to_ms(read_cntpct());
        uint32_t secs = ms / 1000;
        uint32_t frac = ms % 1000;

        prefix[ppos++] = '[';
        ppos += fmt_u32(&prefix[ppos], secs);
        prefix[ppos++] = '.';
        // Zero-pad milliseconds to 3 digits
        if (frac < 100) prefix[ppos++] = '0';
        if (frac < 10)  prefix[ppos++] = '0';
        ppos += fmt_u32(&prefix[ppos], frac);
        prefix[ppos++] = ' ';
        prefix[ppos++] = 'c';
        prefix[ppos++] = 'p';
        prefix[ppos++] = 'u';
        prefix[ppos++] = '=';
        ppos += fmt_u32(&prefix[ppos], cpu_id);
        prefix[ppos++] = ']';
        prefix[ppos++] = ' ';
        prefix[ppos] = '\0';
    }

    // Build one bounded, terminated record. This makes the exact byte sequence
    // stored in both rings identical to the single sequence sent to a console.
    char record[KMSG_RECORD_MAX];
    size_t record_len = 0;
    const char* tag = kmsg_level_tag(level);
    for (size_t i = 0; tag[i] && record_len + 1 < sizeof(record); i++) {
        record[record_len++] = tag[i];
    }
    static const char dim_on[] = "\033[2m";
    for (size_t i = 0; dim_on[i] && record_len + 1 < sizeof(record); i++) {
        record[record_len++] = dim_on[i];
    }
    for (int i = 0; i < ppos && record_len + 1 < sizeof(record); i++) {
        record[record_len++] = prefix[i];
    }
    static const char dim_off[] = "\033[0m";
    for (size_t i = 0; dim_off[i] && record_len + 1 < sizeof(record); i++) {
        record[record_len++] = dim_off[i];
    }
    size_t msg_len = 0;
    while (msg[msg_len] && record_len + msg_len + 1 < sizeof(record)) msg_len++;
    for (size_t i = 0; i < msg_len; i++) record[record_len++] = msg[i];
    record[record_len] = '\0';

    // Append the complete record to the global and per-CPU rings under the
    // short IRQ-off spinlock, then drain pending ring bytes to g_console with
    // the spinlock released and IRQs enabled. Single-drainer ownership keeps
    // console output ordered identically to the global ring without blocking
    // interrupts during slow UART TX or deadlocking nested IRQ log writes.
    char chunk[KMSG_RECORD_MAX];
    const char* first_print = NULL;
    IConsole* first_console = NULL;
    int become_drainer = 0;

    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);
#ifndef NEVA_HOST_TEST
    if (g_kmsg.cpu[cpu_id].head >= KMSG_CPU_RING_SIZE) {
        panic_now("kmsg-cpu-ring-corrupt");
    }
#endif
    size_t prev_written = g_kmsg.total_written;
    ring_write(record, record_len);
    cpu_ring_write(&g_kmsg.cpu[cpu_id], record, record_len);
    if (g_console != NULL && !g_kmsg.console_draining) {
        g_kmsg.console_draining = 1;
        become_drainer = 1;
        first_console = g_console;
        if (g_kmsg.console_offset == prev_written) {
            // Uncontended fast path: emit the just-formatted record directly
            // without copying back out of the ring or taking a third lock.
            g_kmsg.console_offset = g_kmsg.total_written;
            first_print = record;
        } else {
            if (g_kmsg.total_written > KMSG_RING_SIZE) {
                size_t oldest = g_kmsg.total_written - KMSG_RING_SIZE;
                if (g_kmsg.console_offset < oldest) {
                    g_kmsg.console_offset = oldest;
                }
            }
            size_t avail = g_kmsg.total_written - g_kmsg.console_offset;
            size_t chunk_len = avail < (sizeof(chunk) - 1U)
                ? avail : (sizeof(chunk) - 1U);
            ring_copy_out(g_kmsg.ring, KMSG_RING_SIZE,
                          g_kmsg.console_offset, chunk, chunk_len);
            chunk[chunk_len] = '\0';
            g_kmsg.console_offset += chunk_len;
            first_print = chunk;
        }
    }
    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);

    if (!become_drainer) return;
    if (first_print && first_console) {
        console_print(first_console, first_print);
    }

    for (;;) {
        size_t chunk_len = 0;
        IConsole* console = NULL;
        flags = spinlock_acquire_irqsave(&g_kmsg.lock);
        if (g_kmsg.total_written > KMSG_RING_SIZE) {
            size_t oldest = g_kmsg.total_written - KMSG_RING_SIZE;
            if (g_kmsg.console_offset < oldest) {
                g_kmsg.console_offset = oldest;
            }
        }
        if (!g_console || g_kmsg.console_offset >= g_kmsg.total_written) {
            g_kmsg.console_draining = 0;
            spinlock_release(&g_kmsg.lock);
            spinlock_irq_restore(flags);
            break;
        }
        size_t available = g_kmsg.total_written - g_kmsg.console_offset;
        chunk_len = available < (sizeof(chunk) - 1U)
            ? available : (sizeof(chunk) - 1U);
        ring_copy_out(g_kmsg.ring, KMSG_RING_SIZE,
                      g_kmsg.console_offset, chunk, chunk_len);
        chunk[chunk_len] = '\0';
        g_kmsg.console_offset += chunk_len;
        console = g_console;
        spinlock_release(&g_kmsg.lock);
        spinlock_irq_restore(flags);

        console_print(console, chunk);
    }
}

size_t kmsg_read(char* buf, size_t bufsize, size_t offset) {
    if (!g_kmsg.initialized || bufsize == 0) return 0;

    // Hold the lock to get a consistent snapshot of head and total_written,
    // and to prevent concurrent writes from tearing our reads.
    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);

    // Clamp offset to the oldest available data
    if (g_kmsg.total_written > KMSG_RING_SIZE) {
        size_t oldest = g_kmsg.total_written - KMSG_RING_SIZE;
        if (offset < oldest) offset = oldest;
    }

    // Nothing to read if offset is at or past the write head
    if (offset >= g_kmsg.total_written) {
        spinlock_release(&g_kmsg.lock);
        spinlock_irq_restore(flags);
        return 0;
    }

    // Calculate how many bytes we can read
    size_t available = g_kmsg.total_written - offset;
    size_t to_read = (bufsize < available) ? bufsize : available;

    // Copy from ring buffer
    ring_copy_out(g_kmsg.ring, KMSG_RING_SIZE, offset, buf, to_read);

    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);

    return to_read;
}

size_t kmsg_total_written(void) {
    // Read under lock for consistency
    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);
    size_t total = g_kmsg.total_written;
    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);
    return total;
}

size_t kmsg_read_cpu(uint32_t cpu_id, char* buf, size_t bufsize, size_t offset) {
    if (!g_kmsg.initialized || !buf || bufsize == 0 || cpu_id >= MAX_CPUS) return 0;

    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);
    CpuLogRing* ring = &g_kmsg.cpu[cpu_id];
    if (ring->total_written > KMSG_CPU_RING_SIZE) {
        size_t oldest = ring->total_written - KMSG_CPU_RING_SIZE;
        if (offset < oldest) offset = oldest;
    }
    if (offset >= ring->total_written) {
        spinlock_release(&g_kmsg.lock);
        spinlock_irq_restore(flags);
        return 0;
    }

    size_t available = ring->total_written - offset;
    size_t to_read = bufsize < available ? bufsize : available;
    ring_copy_out(ring->ring, KMSG_CPU_RING_SIZE, offset, buf, to_read);
    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);
    return to_read;
}

size_t kmsg_total_written_cpu(uint32_t cpu_id) {
    if (!g_kmsg.initialized || cpu_id >= MAX_CPUS) return 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);
    size_t total = g_kmsg.cpu[cpu_id].total_written;
    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);
    return total;
}
