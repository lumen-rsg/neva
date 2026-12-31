//
// Created by cv2 on 21.04.2026.
//
// ARM Generic Timer driver for the QEMU virt machine.
// Uses the EL1 physical timer (non-secure) for preemptive scheduling.
// Implements IDriver for the driver framework.
//

#include "driver.h"
#include "irq.h"
#include "arch/arm64/gic.h"
#include "thread.h"
#include "cpulocal.h"
#include "timekeeping.h"
#include "timer.h"
#include "debug.h"
#include <limits.h>
#include <stdint.h>
#include <stddef.h>

// Timer control register bits
#define TIMER_CTRL_ENABLE   (1U << 0)
#define TIMER_CTRL_IMASK    (1U << 1)  // Interrupt mask (0 = not masked)
#define TIMER_CTRL_ISTATUS  (1U << 2)  // Timer condition met (read-only)

typedef struct {
    IDriver driver;
    uint64_t frequency;
    uint64_t quantum_ticks;
    uint64_t max_delta_ns;
    uint64_t ns_to_ticks_mult;
    uint32_t ns_to_ticks_shift;
} TimerDriver;

typedef struct {
    _Alignas(64) uint8_t enabled;
} CpuTimerState;

static TimerDriver timer_drv;
static CpuTimerState g_timer_enabled[MAX_CPUS];

static void timer_compute_ns_to_ticks(TimerDriver* td) {
    uint64_t freq = td->frequency;
    // Max delta_ns that fits below INT32_MAX ticks: floor(INT32_MAX * 1e9 / freq).
    uint64_t q = ((uint64_t)INT32_MAX) / freq;
    uint64_t r = ((uint64_t)INT32_MAX) % freq;
    td->max_delta_ns = q * 1000000000ULL + (r * 1000000000ULL) / freq;

    // Precompute ceil(freq * 2^shift / 1e9) so ticks = ceil((delta_ns * mult) >> shift).
    uint64_t mq = freq / 1000000000ULL;
    uint64_t mr = freq % 1000000000ULL;
    uint32_t shift = 0U;
    while (shift < 63U && mq < (1ULL << 62)) {
        mq <<= 1;
        mr <<= 1;
        if (mr >= 1000000000ULL) {
            mr -= 1000000000ULL;
            mq |= 1ULL;
        }
        shift++;
    }
    if (mr != 0ULL) mq++;
    td->ns_to_ticks_mult = mq;
    td->ns_to_ticks_shift = shift;
}

static uint64_t timer_counter_read(void) {
    uint64_t counter;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(counter));
    return counter;
}

static void timer_enable_el0_counter_access(void) {
    uint64_t cntkctl = 0;
    __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(cntkctl));
    cntkctl |= (1ULL << 0) | (1ULL << 1); // EL0PCTEN | EL0VCTEN
    __asm__ volatile("msr cntkctl_el1, %0\nisb" : : "r"(cntkctl) : "memory");
}

static inline void timer_program_ticks(uint64_t ticks) {
    CpuLocal* cpu = cpulocal_get();
    uint32_t id = (cpu && cpu->cpu_id < MAX_CPUS) ? cpu->cpu_id : 0U;
    __asm__ volatile("msr CNTP_TVAL_EL0, %0" : : "r"(ticks));
    if (__builtin_expect(!g_timer_enabled[id].enabled, 0)) {
        g_timer_enabled[id].enabled = 1U;
        __asm__ volatile("msr CNTP_CTL_EL0, %0"
                         : : "r"((uint64_t)TIMER_CTRL_ENABLE));
    }
    __asm__ volatile("isb" ::: "memory");
}

// Timer IRQ handler — rearms, requests preemption
static void timer_irq_handler_cb(uint32_t intid, void* ctx) {
    (void)intid;
    (void)ctx;

    CpuLocal* cpu = cpulocal_get();
    if (cpu) {
        cpu->timer_irq_count++;
        if (!cpu->timer_verified) {
            cpu->timer_verified = 1;
        }
    }

    // Timer IRQs are per-CPU scheduling events. Wall time and deadlines come
    // from the one system-wide architectural counter, so SMP cannot speed them up.
    scheduler_tick();
    if (cpu) cpu->preempt_requested = 1;
    scheduler_rearm_local_timer();
}

static int timer_probe(IDriver* self) {
    (void)self;
    return 0;  // Timer is always present
}

static int timer_start(IDriver* self) {
    TimerDriver* td = (TimerDriver*)self;

    // CNTFRQ is common to all CPUs and defines both the scheduler quantum and
    // conversions from the free-running architectural counter.
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(td->frequency));
    if (timekeeping_init(td->frequency, timer_counter_read(), timer_counter_read) < 0) {
        LOG_ERROR_U("timer: invalid CNTFRQ ", td->frequency);
        return -1;
    }
    td->quantum_ticks = timekeeping_ticks_from_ms(4);
    if (td->quantum_ticks == 0 || td->quantum_ticks > INT32_MAX) {
        LOG_ERROR_U("timer: invalid quantum ", td->quantum_ticks);
        return -1;
    }
    timer_compute_ns_to_ticks(td);

    // Disable the timer before configuration
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)0));
    __asm__ volatile("isb" ::: "memory");

    CpuLocal* cpu = cpulocal_get();
    uint32_t cpu_id = (cpu && cpu->cpu_id < MAX_CPUS) ? cpu->cpu_id : 0U;
    g_timer_enabled[cpu_id].enabled = 0U;
    timer_program_ticks(td->quantum_ticks);
    timer_enable_el0_counter_access();

    // Register IRQ handler
    self->intid = TIMER_PPI_ID;
    if (irq_register(TIMER_PPI_ID, timer_irq_handler_cb, self) < 0) return -1;

    if (cpu) cpu->timer_initialized = 1;

    return 0;
}

static const IDriverVTable timer_driver_vtable = {
    .base_vtable = {
        .rpc = NULL,
        .get_type = NULL,
        .destroy = NULL,
    },
    .probe = timer_probe,
    .start = timer_start,
    .stop = NULL,
    .handle_irq = NULL,  // Handled via irq_register callback
};

// Legacy API — used by kmain before driver framework is fully wired
void timer_init(void) {
    object_init_typed(&timer_drv.driver.base,
                      (const INevaObjectVTable*)&timer_driver_vtable,
                      NEVA_OBJECT_DRIVER);
    timer_start((IDriver*)&timer_drv);
}

// Initialize a secondary CPU's EL1 physical timer. The system-wide IRQ dispatch
// registration already exists; the GIC enables the PPI in each redistributor.
int timer_init_cpu(void) {
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency != timer_drv.frequency || timer_drv.quantum_ticks == 0) {
        LOG_ERROR_U("timer: secondary CNTFRQ mismatch ", frequency);
        return -1;
    }

    // Disable timer
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)0));
    __asm__ volatile("isb" ::: "memory");

    CpuLocal* cpu = cpulocal_get();
    uint32_t cpu_id = (cpu && cpu->cpu_id < MAX_CPUS) ? cpu->cpu_id : 0U;
    g_timer_enabled[cpu_id].enabled = 0U;
    timer_program_ticks(timer_drv.quantum_ticks);
    timer_enable_el0_counter_access();

    // The IRQ dispatch table is system-wide; the GIC enables this PPI separately
    // on each CPU and dispatches through the primary registration.
    if (cpu) cpu->timer_initialized = 1;
    return 0;
}

void timer_rearm(void) {
    timer_program_ticks(timer_drv.quantum_ticks);
}

void timer_disarm(void) {
    CpuLocal* cpu = cpulocal_get();
    uint32_t cpu_id = (cpu && cpu->cpu_id < MAX_CPUS) ? cpu->cpu_id : 0U;
    g_timer_enabled[cpu_id].enabled = 0U;
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)0));
    __asm__ volatile("isb" ::: "memory");
}

void timer_arm_after_ns(uint64_t delta_ns) {
    if (timer_drv.frequency == 0) {
        timer_rearm();
        return;
    }
    if (delta_ns == 0) delta_ns = 1ULL;
    uint64_t ticks;
    if (delta_ns >= timer_drv.max_delta_ns) {
        ticks = (uint64_t)INT32_MAX;
    } else {
        uint32_t shift = timer_drv.ns_to_ticks_shift;
        __extension__ unsigned __int128 prod =
            (__extension__ (unsigned __int128)delta_ns)
            * (__extension__ (unsigned __int128)timer_drv.ns_to_ticks_mult);
        if (shift > 0U) {
            prod += ((__extension__ (unsigned __int128)1) << shift) - 1U;
            ticks = (uint64_t)(prod >> shift);
        } else {
            ticks = (uint64_t)prod;
        }
        if (ticks == 0) ticks = 1ULL;
        if (ticks > (uint64_t)INT32_MAX) ticks = (uint64_t)INT32_MAX;
    }
    timer_program_ticks(ticks);
}

uint64_t timer_get_frequency(void) {
    return timer_drv.frequency;
}

uint64_t timer_get_quantum_ticks(void) {
    return timer_drv.quantum_ticks;
}

// Expose the driver instance for registration
IDriver* timer_get_driver(void) {
    object_init_typed(&timer_drv.driver.base,
                      (const INevaObjectVTable*)&timer_driver_vtable,
                      NEVA_OBJECT_DRIVER);
    return &timer_drv.driver;
}
