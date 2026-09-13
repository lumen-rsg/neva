#include "boot_irq.h"

static uintptr_t g_redistributor;
static uint32_t g_timer_intid;
static uint64_t g_period;
static volatile uint64_t g_timer_count;
static volatile uint64_t g_unexpected_count;

static uint32_t read32(uintptr_t address) {
    return *(volatile uint32_t*)address;
}

static void write32(uintptr_t address, uint32_t value) {
    *(volatile uint32_t*)address = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static int wait_clear(uintptr_t address, uint32_t mask) {
    for (uint32_t i = 0; i < 1000000U; i++) {
        if (!(read32(address) & mask)) return 0;
        __asm__ volatile("yield");
    }
    return -1;
}

int boot_irq_init(const BootIrqResources* resources) {
    uint64_t mpidr, frequency, sre;
    if (!resources || resources->distributor_size < 0x10000
        || resources->redistributors_size < 0x20000 || resources->redistributors_size > 0x1000000
        || resources->timer_intid != 30) return -1;
    __asm__ volatile("msr daifset, #2\nmsr cntp_ctl_el0, xzr\nisb" ::: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency < 100 || frequency / 100 > 0x7FFFFFFF) return -1;
    g_period = frequency / 100;
    g_timer_intid = resources->timer_intid;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    uint32_t affinity = (uint32_t)(mpidr & 0xFFFFFFU) | (uint32_t)((mpidr >> 8) & 0xFF000000U);
    for (size_t offset = 0; offset + 0x20000 <= resources->redistributors_size;) {
        uintptr_t rd = resources->redistributors + offset;
        uint64_t typer = *(volatile uint64_t*)(rd + 8);
        if ((uint32_t)(typer >> 32) == affinity) {
            g_redistributor = rd;
            break;
        }
        if (typer & (1U << 4)) break;
        offset += (typer & (1U << 1)) ? 0x40000 : 0x20000;
    }
    if (!g_redistributor) return -1;

    __asm__ volatile("mrs %0, ICC_SRE_EL1" : "=r"(sre));
    sre |= 7;
    __asm__ volatile("msr ICC_SRE_EL1, %0\nisb" : : "r"(sre) : "memory");
    __asm__ volatile("mrs %0, ICC_SRE_EL1" : "=r"(sre));
    if (!(sre & 1U)) return -1;
    __asm__ volatile("msr ICC_IGRPEN1_EL1, xzr\nisb" ::: "memory");

    uintptr_t dist = resources->distributor;
    // Own only non-secure Group 1 interrupts; do not enable secure Group 0.
    write32(dist, 0);
    if (wait_clear(dist, 1U << 31) < 0) return -1;
    uint32_t lines = ((read32(dist + 4) & 31U) + 1U) * 32U;
    if (lines > 1020) lines = 1020;
    for (uint32_t id = 32; id < lines; id += 32) {
        write32(dist + 0x180 + (id / 32) * 4, UINT32_MAX);
    }
    if (wait_clear(dist, 1U << 31) < 0) return -1;
    write32(dist, (1U << 4)); // Affinity routing before Group 1 delivery.
    if (wait_clear(dist, 1U << 31) < 0) return -1;
    write32(dist, (1U << 4) | 3U);
    if (wait_clear(dist, 1U << 31) < 0) return -1;

    uintptr_t rd = g_redistributor;
    write32(rd + 0x14, read32(rd + 0x14) & ~2U);
    if (wait_clear(rd + 0x14, 4U) < 0) return -1;
    uintptr_t sgi = rd + 0x10000;
    write32(sgi + 0x180, UINT32_MAX);
    if (wait_clear(rd, 1U << 3) < 0) return -1;
    uint32_t mask = 1U << g_timer_intid;
    write32(sgi + 0x80, read32(sgi + 0x80) | mask);
    // Timer is level-sensitive; deassert its source before EOI in the handler.
    uint32_t shift = (g_timer_intid - 16U) * 2U;
    write32(sgi + 0xC04, read32(sgi + 0xC04) & ~(3U << shift));
    *(volatile uint8_t*)(sgi + 0x400 + g_timer_intid) = 0xA0;
    write32(sgi + 0x280, mask);
    write32(sgi + 0x380, mask);
    write32(sgi + 0x100, mask);
    if (wait_clear(rd, 1U << 3) < 0) return -1;
    __asm__ volatile(
        "msr ICC_CTLR_EL1, xzr\nmsr ICC_BPR1_EL1, xzr\n"
        "msr ICC_PMR_EL1, %0\nmsr ICC_IGRPEN1_EL1, %1\nisb"
        : : "r"((uint64_t)0xFF), "r"((uint64_t)1) : "memory");
    return 0;
}

void boot_timer_start(void) {
    __asm__ volatile("msr cntp_tval_el0, %0\nmsr cntp_ctl_el0, %1\nisb\nmsr daifclr, #2"
                     : : "r"(g_period), "r"((uint64_t)1) : "memory");
}

void boot_timer_stop(void) {
    // Leave CPU IRQs enabled to prove that masking the source stops delivery.
    __asm__ volatile("msr cntp_ctl_el0, xzr\nisb" ::: "memory");
}

void boot_irq_dispatch(void) {
    uint64_t id;
    __asm__ volatile("mrs %0, ICC_IAR1_EL1\nisb" : "=r"(id) : : "memory");
    if (id >= 1020) return;
    if (id == g_timer_intid) {
        __asm__ volatile("msr cntp_tval_el0, %0\nisb" : : "r"(g_period) : "memory");
        g_timer_count++;
    } else {
        g_unexpected_count++;
        __asm__ volatile("msr ICC_IGRPEN1_EL1, xzr\nisb" ::: "memory");
    }
    __asm__ volatile("dsb sy\nmsr ICC_EOIR1_EL1, %0\nisb" : : "r"(id) : "memory");
}

uint64_t boot_timer_count(void) { return g_timer_count; }
uint64_t boot_irq_unexpected_count(void) { return g_unexpected_count; }
uintptr_t boot_irq_redistributor(void) { return g_redistributor; }
