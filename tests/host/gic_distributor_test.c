#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include "spinlock.h"
#include "kernel_platform.h"

#if defined(__aarch64__)
#ifndef GIC_TEST_SOURCE
#define GIC_TEST_SOURCE "../../adapters/arch/arm64/gicv3.c"
#endif
#include GIC_TEST_SOURCE

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t g_barrier;
static unsigned g_iterations = 4000;

uint64_t spinlock_acquire_irqsave(SpinLock* lock) {
    (void)lock;
    assert(pthread_mutex_lock(&g_mutex) == 0);
    return 0;
}
void spinlock_release(SpinLock* lock) { (void)lock; assert(pthread_mutex_unlock(&g_mutex) == 0); }
void spinlock_irq_restore(uint64_t flags) { (void)flags; }

static void* configure(void* opaque) {
    uint32_t irq = (uint32_t)(uintptr_t)opaque;
    for (unsigned i = 0; i < g_iterations; i++) {
        (void)pthread_barrier_wait(&g_barrier);
        gic_enable_spi(irq, 0xa0);
        (void)pthread_barrier_wait(&g_barrier);
    }
    return NULL;
}

int main(void) {
    // Only distributor MMIO accesses execute. Privileged CPU-interface helpers
    // remain uncalled; DSB is legal at EL0 on this AArch64 host.
    void* mapping = mmap((void*)GICD_BASE, 0x10000, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(mapping == (void*)GICD_BASE);
    volatile uint32_t* group = (volatile uint32_t*)(GICD_BASE + 0x84);
    volatile uint32_t* config = GICD_ICFGR(3);
    assert(pthread_barrier_init(&g_barrier, NULL, 6) == 0);
    pthread_t workers[5];
    for (uint32_t i = 0; i < 5; i++) assert(pthread_create(&workers[i], NULL, configure,
        (void*)(uintptr_t)(59U + i)) == 0);
    unsigned lost = 0;
    for (unsigned i = 0; i < g_iterations; i++) {
        *group = 0;
        *config = 0;
        (void)pthread_barrier_wait(&g_barrier);
        (void)pthread_barrier_wait(&g_barrier);
        if (*group != 0xf8000000U || *config != 0xaa800000U) lost++;
    }
    for (unsigned i = 0; i < 5; i++) assert(pthread_join(workers[i], NULL) == 0);
#ifndef GIC_TEST_OLD
    volatile uint32_t* pending_clear = (volatile uint32_t*)(GICD_BASE + 0x284);
    *pending_clear = 0x12345678;
    gic_unmask_spi(61);
    assert(*pending_clear == 0x12345678 && *group == 0xf8000000U && *config == 0xaa800000U);
#endif
#ifndef GIC_TEST_OLD
    // A UART level source must not change adjacent sources' trigger bits.
    volatile uint32_t* uart_config = GICD_ICFGR(365U / 16U);
    *uart_config = 0xaaaaaaaaU;
    gic_enable_spi_level(365, 0x80);
    assert(*uart_config == (0xaaaaaaaaU & ~(3U << ((365U % 16U) * 2U))));
    assert(*GICD_IPRIORITYR(365) == 0x80);
#endif
    assert(munmap(mapping, 0x10000) == 0);
    printf("GIC distributor: %u lost shared-word updates in %u rounds\n", lost, g_iterations);
    return lost ? 1 : 0;
}
#else
int main(void) { puts("GIC distributor native MMIO test requires AArch64"); return 77; }
#endif

const KernelPlatform* kernel_platform(void) {
    static const KernelPlatform platform = {.gicd = 0x08000000, .gicr = 0x080a0000, .gicr_size = 0x100000};
    return &platform;
}
