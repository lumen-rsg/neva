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
    SpinLock lock;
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

// Write a single byte into the ring buffer at the current head position.
// Caller must hold the lock.
static void ring_putc(char c) {
    g_kmsg.ring[g_kmsg.head] = c;
    g_kmsg.head = (g_kmsg.head + 1) % KMSG_RING_SIZE;
    g_kmsg.total_written++;
}

static void cpu_ring_putc(CpuLogRing* ring, char c) {
    ring->ring[ring->head] = c;
    ring->head = (ring->head + 1U) % KMSG_CPU_RING_SIZE;
    ring->total_written++;
}

// Write a string into the ring buffer. Returns the number of bytes written.
static size_t ring_write(const char* s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        ring_putc(s[i]);
    }
    return len;
}

static void cpu_ring_write(CpuLogRing* ring, const char* data, size_t length) {
    for (size_t i = 0; i < length; i++) cpu_ring_putc(ring, data[i]);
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
    for (uint32_t i = 0; i < KMSG_RING_SIZE; i++) {
        g_kmsg.ring[i] = 0;
    }
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        g_kmsg.cpu[cpu].head = 0;
        g_kmsg.cpu[cpu].total_written = 0;
        for (uint32_t i = 0; i < KMSG_CPU_RING_SIZE; i++) {
            g_kmsg.cpu[cpu].ring[i] = 0;
        }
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
    uint64_t flags = spinlock_acquire_irqsave(&g_kmsg.lock);
#ifndef NEVA_HOST_TEST
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        if (g_kmsg.cpu[cpu].head >= KMSG_CPU_RING_SIZE) {
            panic_now("kmsg-cpu-ring-corrupt");
        }
    }
#endif
    ring_write(record, record_len);
    cpu_ring_write(&g_kmsg.cpu[cpu_id], record, record_len);
    int become_drainer = (g_console != NULL && !g_kmsg.console_draining);
    if (become_drainer) g_kmsg.console_draining = 1;
    spinlock_release(&g_kmsg.lock);
    spinlock_irq_restore(flags);

    if (!become_drainer) return;

    char chunk[KMSG_RECORD_MAX];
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
        uint32_t start = (uint32_t)(g_kmsg.console_offset % KMSG_RING_SIZE);
        for (size_t i = 0; i < chunk_len; i++) {
            chunk[i] = g_kmsg.ring[(start + (uint32_t)i) % KMSG_RING_SIZE];
        }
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
    uint32_t start = (uint32_t)(offset % KMSG_RING_SIZE);
    for (size_t i = 0; i < to_read; i++) {
        buf[i] = g_kmsg.ring[(start + (uint32_t)i) % KMSG_RING_SIZE];
    }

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
    uint32_t start = (uint32_t)(offset % KMSG_CPU_RING_SIZE);
    for (size_t i = 0; i < to_read; i++) {
        buf[i] = ring->ring[(start + (uint32_t)i) % KMSG_CPU_RING_SIZE];
    }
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
