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
    uint64_t max_delta_ns;
    uint64_t ns_to_ticks_mult;
    uint32_t ns_to_ticks_shift;
} TimerDriver;

static TimerDriver timer_drv;
static int g_timer_armed;
static uint32_t g_armed_compare;

static void mips32_timer_compute_ns_to_ticks(TimerDriver* td) {
    uint64_t freq = td->frequency;
    uint64_t q = ((uint64_t)INT32_MAX) / freq;
    uint64_t r = ((uint64_t)INT32_MAX) % freq;
    td->max_delta_ns = q * 1000000000ULL + (r * 1000000000ULL) / freq;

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

static inline uint64_t mips32_mul_ceil_shr(uint64_t a, uint64_t b,
                                           uint32_t shift) {
    uint64_t a_lo = (uint32_t)a;
    uint64_t a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b;
    uint64_t b_hi = b >> 32;

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;

    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    if (shift == 0U) return lo;
    uint64_t mask = (1ULL << shift) - 1ULL;
    if (lo > UINT64_MAX - mask) hi++;
    lo += mask;
    if (hi >= (1ULL << shift)) return UINT64_MAX;
    return (hi << (64U - shift)) | (lo >> shift);
}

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
    mips32_timer_compute_ns_to_ticks(td);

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
    if (timer_drv.frequency == 0) {
        timer_rearm();
        return;
    }
    if (delta_ns == 0) delta_ns = 1ULL;
    uint64_t ticks;
    if (delta_ns >= timer_drv.max_delta_ns) {
        ticks = (uint64_t)INT32_MAX;
    } else {
        ticks = mips32_mul_ceil_shr(delta_ns, timer_drv.ns_to_ticks_mult,
                                    timer_drv.ns_to_ticks_shift);
        if (ticks == 0) ticks = 1ULL;
        if (ticks > (uint64_t)INT32_MAX) ticks = (uint64_t)INT32_MAX;
    }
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
