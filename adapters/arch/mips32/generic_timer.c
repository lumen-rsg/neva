#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "driver.h"
#include "irq.h"
#include "thread.h"
#include "timekeeping.h"
#include "timer.h"
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define BCM7231_CP0_COUNT_HZ 371000000ULL

extern void brcm_16550_poll_rx(void);

typedef struct {
    IDriver driver;
    uint64_t frequency;
    uint64_t quantum_ticks;
} TimerDriver;

static TimerDriver timer_drv;
static int g_timer_armed;
static uint32_t g_armed_compare;

static inline uint32_t read_cp0_count(void) {
    uint32_t v;
    __asm__ volatile("mfc0 %0, $9" : "=r"(v));
    return v;
}

static inline void write_cp0_compare(uint32_t v) {
    __asm__ volatile(
        "mtc0 %0, $11\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(v) : "memory");
}

static void timer_arm(uint64_t ticks) {
    uint32_t delta = (ticks == 0) ? 1U :
        (ticks > 0x7FFFFFFFULL ? 0x7FFFFFFFU : (uint32_t)ticks);
    uint32_t now = read_cp0_count();
    if (g_timer_armed) {
        int32_t remaining = (int32_t)(g_armed_compare - now);
        // Never push back an already-expired or earlier pending timer IRQ.
        if (remaining <= (int32_t)delta) {
            return;
        }
    }
    uint32_t target = now + delta;
    g_armed_compare = target;
    g_timer_armed = 1;
    write_cp0_compare(target);
}

static void timer_irq_handler_cb(uint32_t intid, void* ctx) {
    (void)intid;
    (void)ctx;
    g_timer_armed = 0;

    CpuLocal* cpu = cpulocal_get();
    if (cpu) {
        cpu->timer_irq_count++;
        if (!cpu->timer_verified) {
            cpu->timer_verified = 1;
        }
    }

    brcm_16550_poll_rx();
    scheduler_tick();
    if (cpu) cpu->preempt_requested = 1;
    scheduler_rearm_local_timer();
}

static int timer_probe(IDriver* self) {
    (void)self;
    return 0;
}

static int timer_start(IDriver* self) {
    TimerDriver* td = (TimerDriver*)self;
    td->frequency = BCM7231_CP0_COUNT_HZ;
    if (timekeeping_init(td->frequency, arch_counter_read(),
                         arch_counter_read) < 0) {
        LOG_ERROR_U("timer: invalid frequency ", td->frequency);
        return -1;
    }
    td->quantum_ticks = timekeeping_ticks_from_ms(10);
    if (td->quantum_ticks == 0 || td->quantum_ticks > INT32_MAX) {
        LOG_ERROR_U("timer: invalid quantum ", td->quantum_ticks);
        return -1;
    }

    self->intid = TIMER_PPI_ID;
    if (irq_register(TIMER_PPI_ID, timer_irq_handler_cb, self) < 0) return -1;

    g_timer_armed = 0;
    timer_arm(td->quantum_ticks);

    CpuLocal* cpu = cpulocal_get();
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
    .handle_irq = NULL,
};

void timer_init(void) {
    object_init_typed(&timer_drv.driver.base,
                      (const INevaObjectVTable*)&timer_driver_vtable,
                      NEVA_OBJECT_DRIVER);
    timer_start((IDriver*)&timer_drv);
}

int timer_init_cpu(void) {
    if (timer_drv.quantum_ticks == 0) return -1;
    g_timer_armed = 0;
    timer_arm(timer_drv.quantum_ticks);
    CpuLocal* cpu = cpulocal_get();
    if (cpu) cpu->timer_initialized = 1;
    return 0;
}

void timer_rearm(void) {
    timer_arm(timer_drv.quantum_ticks);
}

void timer_disarm(void) {
    timer_arm(timer_drv.quantum_ticks ? timer_drv.quantum_ticks : 3710000ULL);
}

void timer_arm_after_ns(uint64_t delta_ns) {
    uint64_t freq = timer_drv.frequency;
    if (freq == 0) {
        timer_rearm();
        return;
    }
    if (delta_ns == 0) delta_ns = 1ULL;
    uint64_t secs = delta_ns / 1000000000ULL;
    uint64_t rem = delta_ns % 1000000000ULL;
    uint64_t ticks = (secs > (uint64_t)INT32_MAX / freq)
        ? (uint64_t)INT32_MAX
        : secs * freq + (rem * freq + 999999999ULL) / 1000000000ULL;
    if (ticks == 0) ticks = 1ULL;
    if (ticks > (uint64_t)INT32_MAX) ticks = (uint64_t)INT32_MAX;
    timer_arm(ticks);
}

uint64_t timer_get_frequency(void) {
    return timer_drv.frequency;
}

uint64_t timer_get_quantum_ticks(void) {
    return timer_drv.quantum_ticks;
}

IDriver* timer_get_driver(void) {
    object_init_typed(&timer_drv.driver.base,
                      (const INevaObjectVTable*)&timer_driver_vtable,
                      NEVA_OBJECT_DRIVER);
    return &timer_drv.driver;
}

void mips32_dump_diag(void) {
    CpuLocal* cpu = cpulocal_get();
    LOG_ERROR0("[MIPS32_DIAG]\n");
    if (cpu) {
        LOG_ERROR_U("  timer_irqs=", cpu->timer_irq_count);
    }
    LOG_ERROR_U("  uptime_ms=", timekeeping_uptime_ms());
    LOG_ERROR_U("  threads=", (uint64_t)scheduler_thread_count());
    NevaThread* t = cpu ? cpu->current_thread : NULL;
    if (t) {
        LOG_ERROR_U("  cur_pid=", t->id);
        LOG_ERROR_U("  cur_state=", (uint64_t)t->state);
        LOG_ERROR_U("  cur_wait=", (uint64_t)t->wait.reason);
        uintptr_t epc = t->kernel_sp ? ((TrapFrame*)(uintptr_t)t->kernel_sp)->cp0_epc : 0U;
        LOG_ERROR_X("  cur_epc=", epc);
    } else {
        LOG_ERROR0("  cur_pid=none(idle)\n");
    }
}
