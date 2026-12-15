#include "dtb.h"
#include "early_console.h"
#include "debug.h"
#include "high_boot.h"
#include "physical_access.h"
#include "boot_irq.h"
#include "thread.h"
#include "pmm.h"
#include "boot_pmm.h"
#include "arch/arm64/psci.h"

#include <stddef.h>
#include <stdint.h>

// This bootstrap profile has no scheduler, heap or user capabilities yet.
// Keep stack guards active even before random entropy becomes available.
uintptr_t __stack_chk_guard = 0x9E3779B97F4A7C15ULL;

extern char __diagnostic_secondary_stacks[], __diagnostic_image_end[], diagnostic_secondary_entry[];
extern char _start[], __diagnostic_text_end[], __diagnostic_rodata_end[];
extern char __diagnostic_rw_end[], __diagnostic_stack_bottom[], __diagnostic_stack_top[];
extern char __diagnostic_exception_stack_bottom[], __diagnostic_exception_stack_top[];
extern char diagnostic_load_fault[], diagnostic_load_resume[];
extern char diagnostic_store_fault[], diagnostic_store_resume[], diagnostic_exec_resume[];
extern int diagnostic_probe_load(uintptr_t address);
extern int diagnostic_probe_store(uintptr_t address);
extern int diagnostic_probe_exec(uintptr_t address);
static uint32_t g_nx_code[2] = {0xD65F03C0, 0xD503201F}; // RET, NOP in writable, NX data.
static uintptr_t g_probe_pc[BOOT_IRQ_CPUS], g_probe_resume[BOOT_IRQ_CPUS], g_probe_far[BOOT_IRQ_CPUS];
static uint64_t g_probe_ec[BOOT_IRQ_CPUS], g_probe_fsc_class[BOOT_IRQ_CPUS], g_probe_write[BOOT_IRQ_CPUS];
static BootMemoryMap g_memory;
static DtbInfo g_info;
static uintptr_t g_image_physical, g_metadata, g_empty_root;
static size_t g_metadata_bytes;
static BootIrqResources g_irq;
static uint64_t g_affinities[BOOT_IRQ_CPUS];
static uint32_t g_cpu_count;
static uint64_t g_faults[BOOT_IRQ_CPUS], g_stacks[BOOT_IRQ_CPUS], g_vectors[BOOT_IRQ_CPUS];
static uint64_t g_upper_roots[BOOT_IRQ_CPUS];
static uint32_t g_ready[BOOT_IRQ_CPUS], g_run, g_done[BOOT_IRQ_CPUS];
static _Alignas(4096) uint64_t g_user_tables[4][512];
static_assert(sizeof(TrapFrame) == 272, "diagnostic assembly frame size");

static _Noreturn void halt(void) {
    for (;;) __asm__ volatile("wfe");
}

static void putc_checked(char value) {
    if (early_console_putc(value) < 0) halt();
}

static void print(const char* text) {
    while (*text) {
        if (*text == '\n') putc_checked('\r');
        putc_checked(*text++);
    }
}

static void print_hex(const char* label, uint64_t value) {
    const char digits[] = "0123456789abcdef";
    print(label);
    print("0x");
    for (int shift = 60; shift >= 0; shift -= 4) putc_checked(digits[(value >> shift) & 15U]);
    print("\n");
}

void kmsg_write(int level, const char* message) {
    print(kmsg_level_tag(level));
    print(message);
}

_Noreturn void __stack_chk_fail(void) {
    print("NEVA_HIGH_FAIL: stack guard\n");
    halt();
}

_Noreturn void bringup_exception(uint64_t slot, uint64_t esr, uint64_t elr, uint64_t far) {
    print("NEVA_HIGH_EXCEPTION\n");
    print_hex("CPU=", boot_irq_cpu_index());
    print_hex("vector=", slot);
    print_hex("ESR=", esr);
    print_hex("ELR=", elr);
    print_hex("FAR=", far);
    halt();
}

void bringup_sync(TrapFrame* frame) {
    uint32_t cpu = boot_irq_cpu_index();
    uint64_t esr, far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    if (cpu < BOOT_IRQ_CPUS && g_probe_pc[cpu] && frame->elr_el1 == g_probe_pc[cpu] && far == g_probe_far[cpu]
        && (esr >> 26) == g_probe_ec[cpu] && (esr & 0x3CU) == g_probe_fsc_class[cpu]
        && !(esr & (1U << 10)) && ((esr >> 6) & 1U) == g_probe_write[cpu]) {
        frame->elr_el1 = g_probe_resume[cpu];
        g_probe_pc[cpu] = 0;
        g_faults[cpu]++;
        return;
    }
    bringup_exception(4, esr, frame->elr_el1, far);
}

static int probe(uintptr_t address, int kind) {
    uint32_t cpu = boot_irq_cpu_index();
    if (cpu >= BOOT_IRQ_CPUS) return -1;
    g_probe_far[cpu] = address;
    g_probe_ec[cpu] = kind == 2 ? 0x21 : 0x25;
    g_probe_write[cpu] = kind == 1;
    g_probe_fsc_class[cpu] = kind == 0 ? 4 : 12;
    g_probe_pc[cpu] = kind == 0 ? (uintptr_t)diagnostic_load_fault
        : kind == 1 ? (uintptr_t)diagnostic_store_fault : address;
    g_probe_resume[cpu] = kind == 0 ? (uintptr_t)diagnostic_load_resume
        : kind == 1 ? (uintptr_t)diagnostic_store_resume : (uintptr_t)diagnostic_exec_resume;
    __asm__ volatile("dsb sy" ::: "memory");
    int result = kind == 0 ? diagnostic_probe_load(address)
        : kind == 1 ? diagnostic_probe_store(address) : diagnostic_probe_exec(address);
    int trapped = !g_probe_pc[cpu];
    g_probe_pc[cpu] = 0;
    return result == -1 && trapped ? 0 : -1;
}

static _Noreturn void fail(const char* stage) {
    print("NEVA_HIGH_FAIL: "); print(stage); print("\n"); halt();
}

static uintptr_t image_physical(const void* pointer) {
    return g_image_physical + (uintptr_t)pointer - KERNEL_IMAGE_BASE;
}

static uint64_t counter(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

static uint64_t frequency(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static int map_image(uintptr_t start, uintptr_t end, BootMapKind kind) {
    if (end <= start) return -1;
    if (high_boot_identity(start, end - start, kind) < 0
        || high_boot_map(KERNEL_IMAGE_BASE + start - g_image_physical, start, end - start, kind) < 0
        || high_boot_map(KERNEL_DIRECT_BASE + start, start, end - start,
                         kind == BOOT_MAP_RX ? BOOT_MAP_RO : kind) < 0) return -1;
    return 0;
}

static int map_ram(uintptr_t begin, uintptr_t end) {
    return begin == end ? 0 : high_boot_map(KERNEL_DIRECT_BASE + begin, begin, end - begin, BOOT_MAP_RW);
}

static int prepare_tables(void) {
    uintptr_t end = (uintptr_t)__diagnostic_image_end;
    high_boot_reset();
    if (map_image(g_image_physical, (uintptr_t)__diagnostic_text_end, BOOT_MAP_RX) < 0
        || map_image((uintptr_t)__diagnostic_text_end, (uintptr_t)__diagnostic_rodata_end, BOOT_MAP_RO) < 0
        || map_image((uintptr_t)__diagnostic_rodata_end, (uintptr_t)__diagnostic_rw_end, BOOT_MAP_RW) < 0
        || map_image((uintptr_t)__diagnostic_stack_bottom, (uintptr_t)__diagnostic_stack_top, BOOT_MAP_RW) < 0
        || map_image((uintptr_t)__diagnostic_exception_stack_bottom,
                     (uintptr_t)__diagnostic_exception_stack_top, BOOT_MAP_RW) < 0) return -1;
    for (uint32_t cpu = 0; cpu < BOOT_IRQ_CPUS - 1; cpu++) {
        uintptr_t slot = (uintptr_t)__diagnostic_secondary_stacks + cpu * 0x8000;
        if (map_image(slot + 0x1000, slot + 0x5000, BOOT_MAP_RW) < 0
            || map_image(slot + 0x6000, slot + 0x8000, BOOT_MAP_RW) < 0) return -1;
    }
    int image_contained = 0;
    for (size_t i = 0; i < g_memory.bank_count; i++) {
        uintptr_t begin = g_memory.banks[i].base, limit = begin + g_memory.banks[i].size;
        if ((begin | limit) & 4095UL || begin >= limit || limit > KERNEL_DIRECT_LIMIT) return -1;
        if (begin <= g_image_physical && end <= limit) image_contained = 1;
        if (begin < end && limit > g_image_physical) {
            if (begin < g_image_physical && map_ram(begin, g_image_physical) < 0) return -1;
            if (limit > end && map_ram(end, limit) < 0) return -1;
        } else if (map_ram(begin, limit) < 0) return -1;
    }
    // UART is selected by the board adapter, as in the original diagnostic.
    // DtbInfo.uart_base is a legacy name-based hint, not a chosen/alias resolver.
    if (!image_contained
        || g_info.gicd_base != NEVA_DIAG_GICD_BASE || g_info.gicd_size != 0x10000
        || g_info.gicr_base != NEVA_DIAG_GICR_BASE || g_info.gicr_size < 0x20000
        || g_info.gicr_size > 0x1000000 || (g_info.gicr_size & 4095U)
        || g_info.timer_intid != 30) return -1;
    if (high_boot_map(KERNEL_MMIO_BASE + NEVA_DIAG_UART_BASE, NEVA_DIAG_UART_BASE, 4096, BOOT_MAP_DEVICE) < 0
        || high_boot_map(KERNEL_MMIO_BASE + g_info.gicd_base, g_info.gicd_base,
                         g_info.gicd_size, BOOT_MAP_DEVICE) < 0
        || high_boot_map(KERNEL_MMIO_BASE + g_info.gicr_base, g_info.gicr_base,
                         g_info.gicr_size, BOOT_MAP_DEVICE) < 0) return -1;
    return 0;
}

static int prepare_memory(uintptr_t dtb) {
    if (dtb_parse(dtb, &g_info) < 0
        || dtb_parse_memory(dtb, g_info.dtb_size, &g_info, &g_memory) < 0) return -1;
    // Validate banks/reservations before arithmetic or page-table construction.
    if (!pmm_metadata_size(&g_memory)
        || boot_memory_reserve(&g_memory, g_image_physical, __diagnostic_image_end - _start) < 0
        || boot_memory_reserve(&g_memory, dtb, g_info.dtb_size) < 0) return -1;
    g_metadata_bytes = pmm_metadata_size(&g_memory);
    if (!g_metadata_bytes) return -1;
    for (size_t bank = 0; bank < g_memory.bank_count && !g_metadata; bank++) {
        uintptr_t candidate = g_memory.banks[bank].base;
        uintptr_t end = candidate + g_memory.banks[bank].size;
        while (candidate < end && g_metadata_bytes <= end - candidate) {
            uintptr_t next = candidate;
            for (size_t i = 0; i < g_memory.reserved_count; i++) {
                BootRamRange r = g_memory.reserved[i];
                if (candidate < r.base + r.size && candidate + g_metadata_bytes > r.base) {
                    if (r.base + r.size > UINTPTR_MAX - 4095) return -1;
                    uintptr_t limit = (r.base + r.size + 4095) & ~4095UL;
                    if (limit > next) next = limit;
                }
            }
            if (next == candidate) { g_metadata = candidate; break; }
            candidate = next;
        }
    }
    return g_metadata ? 0 : -1;
}

static int protections(void) {
    uint64_t ttbr0, sp, vbar, ttbr1;
    __asm__ volatile("mrs %0, ttbr0_el1\nmov %1, sp\nmrs %2, vbar_el1"
                     : "=r"(ttbr0), "=r"(sp), "=r"(vbar));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
    uint32_t cpu = boot_irq_cpu_index();
    if (cpu >= BOOT_IRQ_CPUS || ttbr0 != g_empty_root || sp < KERNEL_IMAGE_BASE
        || vbar < KERNEL_IMAGE_BASE || !ttbr1 || ttbr1 == ttbr0 || (ttbr1 >> 48)) return -1;
    g_stacks[cpu] = sp; g_vectors[cpu] = vbar; g_upper_roots[cpu] = ttbr1;
    if (cpu && ttbr1 != g_upper_roots[0]) return -1;
    if (probe(g_image_physical, 0) < 0 || probe(NEVA_DIAG_UART_BASE, 0) < 0
        || probe((uintptr_t)_start, 1) < 0 || probe((uintptr_t)__diagnostic_text_end, 1) < 0
        || probe(KERNEL_DIRECT_BASE + g_image_physical, 1) < 0
        || probe(KERNEL_DIRECT_BASE + image_physical(__diagnostic_text_end), 1) < 0
        || probe((uintptr_t)g_nx_code, 2) < 0
        || probe(KERNEL_DIRECT_BASE + g_image_physical, 2) < 0) return -1;
    uintptr_t guard = cpu ? (uintptr_t)__diagnostic_secondary_stacks + (cpu - 1) * 0x8000
        : (uintptr_t)__diagnostic_stack_bottom - 4096;
    if (probe(guard, 0) < 0 || probe(KERNEL_DIRECT_BASE + image_physical((void*)guard), 0) < 0) return -1;
    if (probe(KERNEL_DIRECT_BASE + NEVA_DIAG_UART_BASE, 0) < 0) return -1;
    for (size_t i = 0; i < g_memory.bank_count; i++) {
        uintptr_t end = g_memory.banks[i].base + g_memory.banks[i].size;
        int another_bank = 0;
        for (size_t j = 0; j < g_memory.bank_count; j++) {
            if (end >= g_memory.banks[j].base && end < g_memory.banks[j].base + g_memory.banks[j].size)
                another_bank = 1;
        }
        if (!another_bank && probe(KERNEL_DIRECT_BASE + end, 0) < 0) return -1;
    }
    return 0;
}

static int allocator_rounds(uint32_t cpu) {
    for (size_t i = 0; i < 256; i++) {
        int order = (int)(i % 6);
        uintptr_t pa = pmm_alloc_pages(order);
        if (!pa) return -1;
        volatile uint64_t* words = physical_to_kernel(pa);
        size_t last = ((PAGE_SIZE << order) / 8) - 1;
        uint64_t expected = pa ^ ((uint64_t)cpu << 56) ^ i;
        words[0] = expected; words[last] = ~expected;
        __asm__ volatile("dmb ish" ::: "memory");
        if (words[0] != expected || words[last] != ~expected || kernel_to_physical((const void*)words) != pa)
            return -1;
        pmm_free_pages(pa, order);
    }
    return 0;
}

static int collision_test(void) {
    // The exact RK3588 Image load VA can belong to a process while the kernel
    // executes high. The root is CPU-local here; no address-space lifetime claim.
    uintptr_t pa = pmm_alloc_page();
    if (!pa) return -1;
    uintptr_t va = 0x02000000UL;
    for (size_t i = 0; i < 4; i++) for (size_t j = 0; j < 512; j++) g_user_tables[i][j] = 0;
    g_user_tables[0][0] = image_physical(g_user_tables[1]) | 3;
    g_user_tables[1][0] = image_physical(g_user_tables[2]) | 3;
    g_user_tables[2][va >> 21] = image_physical(g_user_tables[3]) | 3;
    g_user_tables[3][0] = pa | 3 | (1UL << 6) | (3UL << 8) | (1UL << 10)
        | (1UL << 11) | (1UL << 53) | (1UL << 54);
    uintptr_t root = image_physical(g_user_tables[0]);
    __asm__ volatile("dsb ishst\nmsr ttbr0_el1, %0\nisb\ntlbi vmalle1\ndsb ish\nisb"
                     : : "r"(root) : "memory");
    *(volatile uint64_t*)va = 0x4e45564148494748UL;
    int matched = *(volatile uint64_t*)physical_to_kernel(pa) == 0x4e45564148494748UL;
    __asm__ volatile("msr ttbr0_el1, %0\nisb\ntlbi vmalle1\ndsb ish\nisb"
                     : : "r"(g_empty_root) : "memory");
    pmm_free_page(pa);
    return matched && probe(va, 0) == 0 ? 0 : -1;
}

static void allocation_exhaustion(void) {
    size_t before = pmm_free_count(), pages = 0, blocks = 0;
    uintptr_t head = 0, highest = 0;
    uint64_t banks_seen = 0;
    print("NEVA_HIGH_RAM_BEGIN: allocate all free pages, sample block boundaries\n");
    for (int order = BUDDY_MAX_ORDER; order >= 0; order--) {
        uintptr_t pa;
        while ((pa = pmm_alloc_pages(order)) != 0) {
            size_t bytes = PAGE_SIZE << order;
            volatile uint64_t* words = physical_to_kernel(pa);
            words[0] = head;
            words[1] = (uint64_t)order;
            words[2] = pa ^ 0x4e45564152414dUL;
            words[bytes / 8 - 1] = ~words[2];
            head = pa;
            pages += 1UL << order;
            blocks++;
            if (pa + bytes > highest) highest = pa + bytes;
            for (size_t i = 0; i < g_memory.bank_count; i++) {
                if (pa >= g_memory.banks[i].base
                    && pa < g_memory.banks[i].base + g_memory.banks[i].size) banks_seen |= 1UL << i;
            }
        }
    }
    if (pages != before || pmm_free_count() || pmm_alloc_page()) fail("RAM exhaustion accounting");
    while (head) {
        volatile uint64_t* words = physical_to_kernel(head);
        uintptr_t next = words[0];
        int order = (int)words[1];
        if (order < 0 || order > BUDDY_MAX_ORDER || words[2] != (head ^ 0x4e45564152414dUL)
            || words[(PAGE_SIZE << order) / 8 - 1] != ~words[2]) fail("RAM block contents");
        pmm_free_pages(head, order);
        head = next;
    }
    if (pmm_free_count() != before || pmm_check_invariants() < 0) fail("RAM restoration");
    print_hex("allocated_pages=", pages);
    print_hex("sampled_blocks=", blocks);
    print_hex("banks_seen=", banks_seen);
    print_hex("highest_allocated_end=", highest);
    print("NEVA_HIGH_RAM_OK\n");
}

_Noreturn void high_main(uint64_t cpu) {
    if (!cpu) early_console_set_base(KERNEL_MMIO_BASE + NEVA_DIAG_UART_BASE);
    if (protections() < 0) fail("high/low permissions");
    if (!cpu) {
        if (high_boot_map(KERNEL_DIRECT_BASE, 0, 4096, BOOT_MAP_RW) == 0) fail("mutable boot tables");
        size_t tables = high_boot_table_count();
        high_boot_reset();
        if (high_boot_table_count() != tables) fail("mutable table reset");
        print("NEVA_HIGH_IMMUTABLE_OK\n");
    }
    if (!cpu) {
        print("NEVA_HIGH_ACTIVE\n");
        print_hex("Image_PA=", g_image_physical);
        print_hex("Image_VA=", (uintptr_t)_start);
        print_hex("empty_TTBR0_PA=", g_empty_root);
        print_hex("table_count=", high_boot_table_count());
        physical_access_init(KERNEL_DIRECT_BASE);
        if (pmm_init_mapped(&g_memory, g_metadata, physical_to_kernel(g_metadata), g_metadata_bytes) < 0
            || pmm_check_invariants() < 0) fail("mapped PMM");
        pmm_enable_smp();
        g_irq = (BootIrqResources){KERNEL_MMIO_BASE + g_info.gicd_base, g_info.gicd_size,
            KERNEL_MMIO_BASE + g_info.gicr_base, g_info.gicr_size, g_info.timer_intid};
    }
    if (boot_irq_init(&g_irq) < 0) fail("high GIC");
    boot_timer_start();
    __asm__ volatile("msr daifclr, #2" ::: "memory");
    __atomic_store_n(&g_ready[cpu], 1, __ATOMIC_RELEASE);
    if (cpu) {
        while (!__atomic_load_n(&g_run, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
        if (allocator_rounds((uint32_t)cpu) < 0) fail("secondary PMM");
        __atomic_store_n(&g_done[cpu], 1, __ATOMIC_RELEASE);
        halt();
    }
    uint64_t primary;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(primary));
    g_affinities[0] = primary & 0xff00ffffffUL;
    g_cpu_count = 1;
    for (uint32_t i = 0; i < g_info.cpu_count; i++) {
        if (g_info.cpu_mpidr[i] == g_affinities[0]) continue;
        if (g_cpu_count == BOOT_IRQ_CPUS || g_info.cpu_enable_method[i] != DTB_CPU_ENABLE_PSCI)
            fail("CPU topology");
        g_affinities[g_cpu_count++] = g_info.cpu_mpidr[i];
    }
    if (g_cpu_count != g_info.cpu_count) fail("CPU count");
    // Publish Image state/tables to CPUs entering with caches disabled. Guards
    // are unmapped in both Image and direct views and must not be cache-cleaned.
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4UL << ((ctr >> 16) & 15U);
    for (uintptr_t p = (uintptr_t)_start; p < (uintptr_t)__diagnostic_image_end; p += line) {
        int guard = (p >= (uintptr_t)__diagnostic_rw_end && p < (uintptr_t)__diagnostic_stack_bottom)
            || (p >= (uintptr_t)__diagnostic_stack_top && p < (uintptr_t)__diagnostic_exception_stack_bottom);
        if (p >= (uintptr_t)__diagnostic_secondary_stacks) {
            size_t offset = (p - (uintptr_t)__diagnostic_secondary_stacks) % 0x8000;
            guard = offset < 0x1000 || (offset >= 0x5000 && offset < 0x6000);
        }
        if (!guard) __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        if (psci_cpu_on((PsciConduit)g_info.psci_conduit, g_affinities[i],
                         image_physical(diagnostic_secondary_entry), i) != PSCI_SUCCESS) fail("CPU_ON");
        uint64_t begin = counter();
        while (!__atomic_load_n(&g_ready[i], __ATOMIC_ACQUIRE)) {
            if (counter() - begin > frequency() * 3) fail("secondary timeout");
        }
    }
    size_t before = pmm_free_count();
    __atomic_store_n(&g_run, 1, __ATOMIC_RELEASE);
    if (allocator_rounds(0) < 0) fail("primary PMM");
    uint64_t begin = counter();
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        while (!__atomic_load_n(&g_done[i], __ATOMIC_ACQUIRE)) {
            if (counter() - begin > frequency() * 5) fail("PMM timeout");
        }
    }
    if (before != pmm_free_count() || pmm_check_invariants() < 0) fail("PMM accounting");
    if (collision_test() < 0) fail("low VA collision");
    print("NEVA_HIGH_COLLISION_OK: low 0x02000000 maps an independent frame\n");
    begin = counter();
    while (counter() - begin < frequency() / 10) __asm__ volatile("yield");
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        print_hex("CPU=", i);
        print_hex("SP=", g_stacks[i]);
        print_hex("VBAR=", g_vectors[i]);
        print_hex("TTBR1_PA=", g_upper_roots[i]);
        print_hex("protection_faults=", g_faults[i]);
        print_hex("timer_IRQs=", boot_irq_cpu_ticks(i));
        if (!boot_irq_cpu_ticks(i) || boot_irq_cpu_unexpected(i)) fail("timer progress");
    }
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        uint64_t sgis = boot_irq_cpu_sgis(i);
        if (boot_irq_send_sgi(g_affinities[i]) < 0) fail("SGI send");
        begin = counter();
        while (boot_irq_cpu_sgis(i) == sgis) {
            if (counter() - begin > frequency()) fail("SGI delivery");
        }
    }
    print("NEVA_HIGH_SGI_OK\n");
    print_hex("online_CPUs=", g_cpu_count);
    print_hex("PMM_free_pages=", pmm_free_count());
    print("NEVA_HIGH_READY: high Image/direct RAM/MMIO, empty TTBR0, SMP PMM\n");
    for (;;) {
        int ch = early_console_getc();
        if (ch >= 0) {
            if (ch == 'h') print("NEVA_HIGH_READY: m=allocate all free RAM, h=status\n");
            else if (ch == 'm') allocation_exhaustion();
            else early_console_putc((char)ch);
        }
        __asm__ volatile("yield");
    }
}

_Noreturn void bringup_secondary(uint64_t cpu) {
    // All values read here are physical scalars, never high C pointers.
    if (high_boot_enable() < 0) halt();
    high_boot_enter(g_image_physical, g_empty_root, cpu);
}

_Noreturn void bringup_main(uintptr_t dtb, uint64_t entry_el, uintptr_t image) {
    early_console_init();
    print("NEVA_HIGH_ENTRY: " NEVA_PLATFORM "\n");
    print_hex("entry_EL=", entry_el);
    g_image_physical = image;
    if (prepare_memory(dtb) < 0) fail("DTB/memory");
    if (prepare_tables() < 0 || high_boot_seal() < 0) fail("table construction");
    g_empty_root = high_boot_empty_root();
    print("NEVA_HIGH_SWITCH\n");
    if (high_boot_enable() < 0) fail("MMU feature contract");
    high_boot_enter(image, g_empty_root, 0);
}
