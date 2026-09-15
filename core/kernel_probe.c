#include "kernel_platform.h"
#include "kernel_address.h"
#include "physical_access.h"
#include "thread.h"
#include "cpulocal.h"
#include "pmm.h"
#include "debug.h"
#include "panic.h"
#include "timekeeping.h"
#include "spinlock.h"
#if NEVA_USB_PROBE
#include "usb_probe.h"
#endif

extern void* kmalloc(size_t size);
static IConsole* g_probe_console;
static PsciConduit g_probe_reset_conduit;
static uint32_t g_done, g_cpu_mask;
static SpinLock g_probe_lock;
static size_t g_free_before;
static uint64_t g_rounds[16];

static void probe_status(void) {
    LOG_INFO_U("KERNEL_PROBE: workers completed=", __atomic_load_n(&g_done, __ATOMIC_ACQUIRE));
    LOG_INFO_U("KERNEL_PROBE: execution CPU mask=", __atomic_load_n(&g_cpu_mask, __ATOMIC_ACQUIRE));
    LOG_INFO_U("KERNEL_PROBE: free pages=", pmm_free_count());
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        LOG_INFO_U("KERNEL_PROBE: timer CPU=", cpu);
        LOG_INFO_U("KERNEL_PROBE: timer IRQs=", g_cpu_locals[cpu].timer_irq_count);
    }
}

static _Noreturn void probe_worker(uint64_t index) {
    uint64_t end = timekeeping_deadline_after_ms(500);
    do {
        // Preserve the CPU observation across timer-driven migration.
        uint64_t flags = spinlock_acquire_irqsave(&g_probe_lock);
        __atomic_store_n(&g_cpu_mask, g_cpu_mask | (1U << cpulocal_get()->cpu_id), __ATOMIC_RELEASE);
        spinlock_release(&g_probe_lock);
        spinlock_irq_restore(flags);
        uintptr_t physical = pmm_alloc_page();
        if (!physical) panic_now("probe-pmm-exhausted");
        volatile uint64_t* page = physical_to_kernel(physical);
        uint64_t value = physical ^ (index << 56) ^ g_rounds[index];
        page[0] = value;
        page[511] = ~value;
        if (page[0] != value || page[511] != ~value) panic_now("probe-pmm-data");
        pmm_free_page(physical);
        g_rounds[index]++;
    } while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), end));
    uint64_t flags = spinlock_acquire_irqsave(&g_probe_lock);
    __atomic_store_n(&g_done, g_done + 1U, __ATOMIC_RELEASE);
    spinlock_release(&g_probe_lock);
    spinlock_irq_restore(flags);
    if (index == 0) {
        while (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) != 16) __asm__ volatile("wfe");
        if (pmm_free_count() != g_free_before) panic_now("probe-pmm-accounting");
        if (__atomic_load_n(&g_cpu_mask, __ATOMIC_ACQUIRE) != (1U << g_cpu_count) - 1)
            panic_now("probe-scheduler-cpu-coverage");
        for (uint32_t i = 0; i < 16; i++) {
            if (!g_rounds[i]) panic_now("probe-worker-starved");
            LOG_INFO_U("KERNEL_PROBE: worker rounds=", g_rounds[i]);
        }
        probe_status();
#if NEVA_USB_PROBE
        usb_probe_run();
#endif
        LOG_INFO0("KERNEL_PROBE_READY: scheduler/PMM on all CPUs; h=status, r=reset\n");
#if NEVA_USB_PROBE
        LOG_INFO0("USB_INSPECT_READY: i=inspect top USB2 port\n");
#endif
        const IConsoleVTable* console = (const IConsoleVTable*)g_probe_console->base.vtable;
        for (;;) {
            char c = console->getc(g_probe_console);
            if (c == 'h') {
                probe_status();
                if (g_probe_reset_conduit != PSCI_CONDUIT_NONE)
                    LOG_INFO0("KERNEL_PROBE_RESET_READY\n");
                LOG_INFO0("KERNEL_PROBE_ALIVE\n");
            } else if (c == 'r') {
                // Probe has no filesystem services and its USB run has completed.
                LOG_INFO0("KERNEL_PROBE_RESETTING\n");
                int64_t result = psci_system_reset(g_probe_reset_conduit);
                LOG_INFO_X("KERNEL_PROBE_RESET_FAILED: ", (uint64_t)result);
            }
#if NEVA_USB_PROBE
            else if (c == 'i') usb_probe_inspect();
#endif
            else if (c) console->putc(g_probe_console, c);
            __asm__ volatile("wfe");
        }
    }
    for (;;) __asm__ volatile("wfe");
}

void kernel_probe_prepare(IConsole* console, PsciConduit reset_conduit) {
    g_probe_console = console;
    g_probe_reset_conduit = reset_conduit;
    for (uint32_t i = 0; i < 16; i++) {
        NevaThread* thread = kmalloc(sizeof(*thread));
        uint8_t* stack = kmalloc(16384);
        if (!thread || !stack) panic_now("probe-thread-allocation");
        object_init(&thread->base, NULL);
        thread->id = scheduler_alloc_pid();
        thread->k_stack = stack;
        TrapFrame* frame = (TrapFrame*)(stack + 16384 - sizeof(*frame));
        frame->elr_el1 = (uintptr_t)probe_worker;
        frame->spsr_el1 = 0x345; // EL1h with IRQs unmasked; privileged test threads only.
        frame->x[0] = i;
        thread->kernel_sp = (uintptr_t)frame;
        if (scheduler_add_thread(thread) < 0) panic_now("probe-thread-publication");
    }
    g_free_before = pmm_free_count();
}
