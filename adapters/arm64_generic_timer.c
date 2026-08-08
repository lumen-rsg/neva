//
// Created by cv2 on 21.04.2026.
//
// ARM Generic Timer driver for the QEMU virt machine.
// Uses the EL1 physical timer (non-secure) for preemptive scheduling.
// Implements IDriver for the driver framework.
//

#include "driver.h"
#include "irq.h"
#include "gic.h"
#include "thread.h"
#include "cpulocal.h"
#include <stdint.h>
#include <stddef.h>

// Timer control register bits
#define TIMER_CTRL_ENABLE   (1U << 0)
#define TIMER_CTRL_IMASK    (1U << 1)  // Interrupt mask (0 = not masked)
#define TIMER_CTRL_ISTATUS  (1U << 2)  // Timer condition met (read-only)

// At 62.5 MHz: 1ms = 62500 ticks.
#define TIMER_QUANTUM_TICKS 62500U
#define TIMER_PPI_ID        30

typedef struct {
    IDriver driver;
    uint64_t frequency;
    uint32_t quantum_ticks;
} TimerDriver;

static TimerDriver timer_drv;

// Timer IRQ handler — rearms, requests preemption
static void timer_irq_handler_cb(uint32_t intid, void* ctx) {
    (void)intid;
    (void)ctx;
    // Rearm the timer
    __asm__ volatile("msr CNTP_TVAL_EL0, %0" : : "r"((uint64_t)timer_drv.quantum_ticks));
    __asm__ volatile("isb" ::: "memory");
    // Update uptime and wake sleeping threads
    scheduler_tick();
    // Blink the framebuffer cursor
    extern void fb_console_blink_tick(void);
    fb_console_blink_tick();
    // Set per-CPU preempt flag
    cpulocal_get()->preempt_requested = 1;
}

static int timer_probe(IDriver* self) {
    (void)self;
    return 0;  // Timer is always present
}

static int timer_start(IDriver* self) {
    TimerDriver* td = (TimerDriver*)self;

    // Read the counter frequency
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(td->frequency));
    td->quantum_ticks = TIMER_QUANTUM_TICKS;

    // Disable the timer before configuration
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)0));
    __asm__ volatile("isb" ::: "memory");

    // Set the compare value
    __asm__ volatile("msr CNTP_TVAL_EL0, %0" : : "r"((uint64_t)td->quantum_ticks));
    __asm__ volatile("isb" ::: "memory");

    // Enable the timer with interrupt unmasked
    uint64_t ctrl = TIMER_CTRL_ENABLE;
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"(ctrl));
    __asm__ volatile("isb" ::: "memory");

    // Register IRQ handler
    self->intid = TIMER_PPI_ID;
    irq_register(TIMER_PPI_ID, timer_irq_handler_cb, self);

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

// Initialize the timer on a secondary CPU. Arms the per-CPU EL1 physical timer
// and registers the PPI handler. Called from kmain_secondary().
void timer_init_cpu(void) {
    // Disable timer
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)0));
    __asm__ volatile("isb" ::: "memory");

    // Set the compare value
    __asm__ volatile("msr CNTP_TVAL_EL0, %0" : : "r"((uint64_t)TIMER_QUANTUM_TICKS));
    __asm__ volatile("isb" ::: "memory");

    // Enable timer with interrupt unmasked
    __asm__ volatile("msr CNTP_CTL_EL0, %0" : : "r"((uint64_t)TIMER_CTRL_ENABLE));
    __asm__ volatile("isb" ::: "memory");

    // Register PPI handler (idempotent — same handler for all CPUs)
    irq_register(TIMER_PPI_ID, timer_irq_handler_cb, NULL);
}

void timer_rearm(void) {
    __asm__ volatile("msr CNTP_TVAL_EL0, %0" : : "r"((uint64_t)timer_drv.quantum_ticks));
    __asm__ volatile("isb" ::: "memory");
}

uint64_t timer_get_frequency(void) {
    return timer_drv.frequency;
}

// Expose the driver instance for registration
IDriver* timer_get_driver(void) {
    object_init_typed(&timer_drv.driver.base,
                      (const INevaObjectVTable*)&timer_driver_vtable,
                      NEVA_OBJECT_DRIVER);
    return &timer_drv.driver;
}
