#include "dtb.h"
#include "early_console.h"
#include "debug.h"
#include "boot_mmu.h"
#include "boot_irq.h"
#include "thread.h"
#include "pmm.h"
#include "boot_pmm.h"
#include "arch/arm64/psci.h"
#include "boot_vm.h"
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
static int g_irq_ready;
static BootMemoryMap g_memory, g_production_memory;
static uintptr_t g_pmm_metadata;
static size_t g_pmm_metadata_bytes;
static BootPmm g_pmm;
// One bit per usable page; bounded capacity 32 GiB, independent of physical holes.
static uint8_t g_page_bitmap[1024 * 1024];
static int g_ram_ready;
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
    print("NEVA_DIAG_FAIL: stack guard\n");
    halt();
}

_Noreturn void bringup_exception(uint64_t slot, uint64_t esr, uint64_t elr, uint64_t far) {
    print("NEVA_DIAG_EXCEPTION\n");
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

static int map_range(uintptr_t start, uintptr_t end, BootMapKind kind) {
    if (end <= start || end > (1ULL << 48) - 4095) return -1;
    uintptr_t rounded = start & ~4095UL;
    return boot_mmu_map(rounded, ((end + 4095) & ~4095UL) - rounded, kind);
}

static int start_mmu(uintptr_t dtb, const DtbInfo* info) {
    boot_mmu_reset();
    if (map_range((uintptr_t)_start, (uintptr_t)__diagnostic_text_end, BOOT_MAP_RX) < 0
        || map_range((uintptr_t)__diagnostic_text_end, (uintptr_t)__diagnostic_rodata_end, BOOT_MAP_RO) < 0
        || map_range((uintptr_t)__diagnostic_rodata_end, (uintptr_t)__diagnostic_rw_end, BOOT_MAP_RW) < 0
        || map_range((uintptr_t)__diagnostic_stack_bottom, (uintptr_t)__diagnostic_stack_top, BOOT_MAP_RW) < 0
        || map_range((uintptr_t)__diagnostic_exception_stack_bottom,
                     (uintptr_t)__diagnostic_exception_stack_top, BOOT_MAP_RW) < 0
        || boot_mmu_map(NEVA_DIAG_UART_BASE, 4096, BOOT_MAP_DEVICE) < 0) return -1;
    if (info && (dtb > UINTPTR_MAX - info->dtb_size
                 || map_range(dtb, dtb + info->dtb_size, BOOT_MAP_RO) < 0)) return -1;
    if (info && info->gicd_size) {
        if (info->gicd_base != NEVA_DIAG_GICD_BASE || info->gicd_size != 0x10000
            || info->gicr_base != NEVA_DIAG_GICR_BASE
            || info->gicr_size < 0x20000 || info->gicr_size > 0x1000000
            || info->gicr_base > UINTPTR_MAX - info->gicr_size
            || boot_mmu_map(info->gicd_base, info->gicd_size, BOOT_MAP_DEVICE) < 0
            || boot_mmu_map(info->gicr_base, info->gicr_size, BOOT_MAP_DEVICE) < 0) return -1;
    }
    for (size_t cpu = 1; cpu < BOOT_IRQ_CPUS; cpu++) {
        uintptr_t slot = (uintptr_t)__diagnostic_secondary_stacks + (cpu - 1) * 0x8000;
        if (boot_mmu_map(slot + 0x1000, 0x4000, BOOT_MAP_RW) < 0
            || boot_mmu_map(slot + 0x6000, 0x2000, BOOT_MAP_RW) < 0) return -1;
    }
    if (g_ram_ready) {
        if (boot_mmu_map(g_pmm_metadata, g_pmm_metadata_bytes, BOOT_MAP_RW) < 0) return -1;
        for (size_t i = 0; i < g_pmm.count; i++) {
            BootRamRange r = g_pmm.usable[i];
            if (boot_mmu_map(r.base, r.size, BOOT_MAP_RW) < 0) return -1;
        }
    }
    print_hex("MMU_tables=", boot_mmu_table_count());
    if (boot_mmu_enable() < 0) return -1;
    // Even an identical mapping must be rejected once the tables are live.
    if (boot_mmu_map((uintptr_t)_start, 4096, BOOT_MAP_RX) >= 0) return -1;
    print("NEVA_DIAG_MMU_IMMUTABLE_OK\n");
    uint64_t control;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    print_hex("MMU_SCTLR_EL1=", control);
    print("NEVA_DIAG_MMU_ON\n");
    // Actual synchronous faults, qualified by exact PC, FAR, EC and fault class.
    if (probe((uintptr_t)_start, 1) < 0
        || probe((uintptr_t)__diagnostic_text_end, 1) < 0
        || probe((uintptr_t)g_nx_code, 2) < 0
        || probe(0, 0) < 0
        || probe((uintptr_t)__diagnostic_stack_bottom - 4096, 0) < 0
        || probe((uintptr_t)__diagnostic_exception_stack_bottom - 4096, 0) < 0) return -1;
    print("NEVA_DIAG_MMU_PROTECTION_OK: text-ro rodata-ro data-xn null guards\n");
    if (info) {
        DtbInfo reread;
        if (dtb_parse(dtb, &reread) < 0 || reread.dtb_size != info->dtb_size) return -1;
        print("NEVA_DIAG_DTB_AFTER_MMU_OK\n");
    }
    return 0;
}

static uint64_t counter(void) {
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

static int wait_ticks(uint64_t wanted, uint64_t duration) {
    uint64_t start = counter();
    while (counter() - start < duration) {
        if (boot_irq_unexpected_count()) return -1;
        if (wanted && boot_timer_count() >= wanted) return 0;
        __asm__ volatile("yield");
    }
    return wanted ? -1 : 0;
}

static int start_interrupts(const DtbInfo* info) {
    if (!info || !info->gicd_size || info->timer_intid != 30) return -1;
    BootIrqResources resources = {
        .distributor = info->gicd_base, .distributor_size = info->gicd_size,
        .redistributors = info->gicr_base, .redistributors_size = info->gicr_size,
        .timer_intid = info->timer_intid,
    };
    print_hex("GICD=", info->gicd_base);
    print_hex("GICR_region=", info->gicr_base);
    print_hex("timer_INTID=", info->timer_intid);
    if (boot_irq_init(&resources) < 0) return -1;
    print_hex("GICR_boot_cpu=", boot_irq_redistributor());
    print("NEVA_DIAG_GIC_READY\n");
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    boot_timer_start();
    if (wait_ticks(8, frequency) < 0) goto fail;
    boot_timer_stop();
    uint64_t stopped = boot_timer_count();
    if (wait_ticks(0, frequency / 20) < 0 || stopped != boot_timer_count()) goto fail;
    print_hex("timer_IRQs_first=", stopped);
    print("NEVA_DIAG_TIMER_MASK_OK\n");
    boot_timer_start();
    if (wait_ticks(stopped + 8, frequency) < 0) goto fail;
    print_hex("timer_IRQs_rearmed=", boot_timer_count());
    print("NEVA_DIAG_TIMER_IRQ_OK\n");
    g_irq_ready = 1;
    return 0;
fail:
    boot_timer_stop();
    __asm__ volatile("msr daifset, #2" ::: "memory");
    return -1;
}

static void show_counter(void) {
    uint64_t frequency, first, second;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(first));
    for (unsigned int i = 0; i < 10000U; i++) __asm__ volatile("nop");
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(second));
    print_hex("CNTFRQ=", frequency);
    print_hex("CNTPCT=", second);
    print(frequency && second > first ? "NEVA_DIAG_COUNTER_OK\n" : "NEVA_DIAG_COUNTER_FAIL\n");
}

static int prepare_ram(uintptr_t dtb, DtbInfo* info) {
    if (dtb_parse_memory(dtb, info->dtb_size, info, &g_memory) < 0) return -1;
    uint64_t total = 0;
    for (size_t i = 0; i < g_memory.bank_count; i++) {
        BootRamRange r = g_memory.banks[i];
        print_hex("RAM_bank_base=", r.base);
        print_hex("RAM_bank_bytes=", r.size);
        if (r.size > UINT64_MAX - total) return -1;
        total += r.size;
    }
    for (size_t i = 0; i < g_memory.reserved_count; i++) {
        print_hex("RAM_firmware_reserved_base=", g_memory.reserved[i].base);
        print_hex("RAM_firmware_reserved_bytes=", g_memory.reserved[i].size);
    }
    // U-Boot transfers ownership of all advertised, unreserved RAM at booti.
    // Retain the entire Image footprint (including guards/metadata) and FDT.
    if (boot_memory_reserve(&g_memory, (uintptr_t)_start,
                           __diagnostic_image_end - _start) < 0
        || boot_memory_reserve(&g_memory, dtb, info->dtb_size) < 0
        || boot_pmm_init(&g_pmm, &g_memory, g_page_bitmap, sizeof(g_page_bitmap)) < 0) return -1;
    g_production_memory = g_memory;
    g_pmm_metadata_bytes = pmm_metadata_size(&g_production_memory);
    if (!g_pmm_metadata_bytes) return -1;
    for (size_t i = 0; i < g_pmm.count; i++) {
        if (g_pmm.usable[i].size >= g_pmm_metadata_bytes) {
            g_pmm_metadata = g_pmm.usable[i].base;
            break;
        }
    }
    if (!g_pmm_metadata || boot_memory_reserve(&g_memory, g_pmm_metadata, g_pmm_metadata_bytes) < 0
        || boot_pmm_init(&g_pmm, &g_memory, g_page_bitmap, sizeof(g_page_bitmap)) < 0) return -1;
    print_hex("PMM_metadata_base=", g_pmm_metadata);
    print_hex("PMM_metadata_bytes=", g_pmm_metadata_bytes);
    print_hex("RAM_advertised_bytes=", total);
    print_hex("RAM_usable_bytes=", g_pmm.pages * BOOT_PAGE_SIZE);
    print_hex("RAM_excluded_bytes=", total - g_pmm.pages * BOOT_PAGE_SIZE);
    print_hex("RAM_usable_pages=", g_pmm.pages);
    for (size_t i = 0; i < g_pmm.count; i++) {
        print_hex("RAM_usable_base=", g_pmm.usable[i].base);
        print_hex("RAM_usable_extent_bytes=", g_pmm.usable[i].size);
    }
    g_ram_ready = 1;
    print("NEVA_DIAG_RAM_READY\n");
    return 0;
}

static int test_production_ownership(void) {
    size_t available = pmm_free_count();
    uintptr_t page = pmm_alloc_page();
    if (!page || pmm_frame_refcount(page) != 1 || pmm_frame_set_kind(page, PMM_FRAME_SHM) < 0
        || pmm_frame_acquire(page) < 0 || pmm_frame_pin(page) < 0
        || pmm_frame_refcount(page) != 2 || pmm_frame_pincount(page) != 1
        || pmm_frame_kind(page) != PMM_FRAME_SHM
        || pmm_frame_release(page) < 0 || pmm_frame_release(page) < 0
        || pmm_free_count() != available - 1 || pmm_frame_unpin(page) < 0
        || pmm_free_count() != available) return -1;
    if (pmm_commit_pool_init(64) < 0) return -1;
    page = pmm_alloc_page();
    if (!page || pmm_commit_reserve(1) < 0 || pmm_frame_share(page, 1) < 0
        || pmm_cow_claim(page) != 0 || pmm_cow_claim(page) != 1) return -1;
    pmm_cow_claim_abort(page);
    if (pmm_commit_reserved_count() != 1 || pmm_frame_refcount(page) != 2
        || pmm_cow_claim(page) != 0) return -1;
    uintptr_t copy = pmm_alloc_committed_page();
    if (!copy || pmm_frame_mapping_release(page) < 0) return -1;
    pmm_cow_claim_commit(page);
    if (pmm_commit_reserved_count() || pmm_frame_refcount(page) != 1
        || pmm_frame_mapping_release(page) < 0 || pmm_frame_mapping_release(copy) < 0
        || pmm_free_count() != available) return -1;
    // Exercise every contiguous allocation order and merge back into the lists.
    for (int order = 0; order <= BUDDY_MAX_ORDER; order++) {
        uintptr_t block = pmm_alloc_pages(order);
        if (!block || (block & ((PAGE_SIZE << order) - 1))
            || pmm_free_count() != available - (1UL << order)) return -1;
        pmm_free_pages(block, order);
        if (pmm_free_count() != available) return -1;
    }
    if (pmm_check_invariants() < 0) return -1;
    print("NEVA_DIAG_PMM_OWNERSHIP_OK: refs pins kinds COW credits orders 0..10\n");
    return 0;
}

static BootIrqResources g_smp_irq;
static uint64_t g_cpu_mpidr[BOOT_IRQ_CPUS], g_cpu_midr[BOOT_IRQ_CPUS], g_cpu_sctlr[BOOT_IRQ_CPUS];
static uintptr_t g_shared_pages[BOOT_IRQ_CPUS];
static uint32_t g_cpu_state[BOOT_IRQ_CPUS], g_cpu_stage[BOOT_IRQ_CPUS];
static uint32_t g_cpu_count = 1, g_epoch, g_vm_work;
static_assert(BOOT_IRQ_CPUS == 8, "secondary stack layout and entry bounds");

static uint32_t load_word(uint32_t* value) { return __atomic_load_n(value, __ATOMIC_ACQUIRE); }
static void store_word(uint32_t* value, uint32_t next) { __atomic_store_n(value, next, __ATOMIC_RELEASE); }

static int stage_barrier(uint32_t stage) {
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    uint64_t start = counter();
    for (;;) {
        int ready = 1;
        for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
            if (load_word(&g_cpu_state[cpu]) == 3) return -1;
            if (load_word(&g_cpu_stage[cpu]) < stage) ready = 0;
        }
        if (ready) return 0;
        if (counter() - start > frequency * 10) return -1;
        __asm__ volatile("yield");
    }
}

static int smp_work(uint32_t cpu) {
    // Hold several independently allocated blocks concurrently on every CPU.
    for (uint32_t round = 0; round < 2000; round++) {
        uintptr_t held[4] = {0};
        for (uint32_t slot = 0; slot < 4; slot++) {
            held[slot] = pmm_alloc_pages(slot);
            if (!held[slot]) return -1;
            uint64_t pattern = ((uint64_t)cpu << 56) ^ ((uint64_t)round << 24) ^ held[slot];
            volatile uint64_t* words = (volatile uint64_t*)held[slot];
            for (size_t word = 0; word < (PAGE_SIZE / 8U) << slot; word++) words[word] = pattern ^ word;
        }
        for (uint32_t slot = 0; slot < 4; slot++) {
            uint64_t pattern = ((uint64_t)cpu << 56) ^ ((uint64_t)round << 24) ^ held[slot];
            volatile uint64_t* words = (volatile uint64_t*)held[slot];
            for (size_t word = 0; word < (PAGE_SIZE / 8U) << slot; word++)
                if (words[word] != (pattern ^ word)) return -1;
            pmm_free_pages(held[slot], slot);
        }
    }
    // Release/acquire handoff makes each CPU verify its neighbour's cache lines.
    for (uint32_t round = 0; round < 32; round++) {
        volatile uint64_t* own = (volatile uint64_t*)g_shared_pages[cpu];
        for (size_t word = 0; word < PAGE_SIZE / 8U; word++)
            own[word] = ((uint64_t)cpu << 48) | ((uint64_t)round << 16) | word;
        store_word(&g_cpu_stage[cpu], round * 2 + 1);
        if (stage_barrier(round * 2 + 1) < 0) return -1;
        uint32_t neighbour = (cpu + 1) % g_cpu_count;
        volatile uint64_t* other = (volatile uint64_t*)g_shared_pages[neighbour];
        for (size_t word = 0; word < PAGE_SIZE / 8U; word++) {
            uint64_t expected = ((uint64_t)neighbour << 48) | ((uint64_t)round << 16) | word;
            if (other[word] != expected) return -1;
        }
        store_word(&g_cpu_stage[cpu], round * 2 + 2);
        if (stage_barrier(round * 2 + 2) < 0) return -1;
    }
    return 0;
}

_Noreturn void bringup_secondary(uint64_t cpu) {
    // No shared-state atomics until translation/cacheability matches the primary.
    if (cpu == 0 || cpu >= BOOT_IRQ_CPUS || boot_mmu_join() < 0) halt();
    uint64_t affinity;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(g_cpu_midr[cpu]));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(g_cpu_sctlr[cpu]));
    uintptr_t stack = (uintptr_t)__diagnostic_secondary_stacks + (cpu - 1) * 0x8000;
    if ((g_cpu_sctlr[cpu] & 0x81005) != 0x81005
        || probe((uintptr_t)_start, 1) < 0 || probe((uintptr_t)__diagnostic_text_end, 1) < 0
        || probe((uintptr_t)g_nx_code, 2) < 0 || probe(0, 0) < 0
        || probe(stack, 0) < 0 || probe(stack + 0x5000, 0) < 0) {
        store_word(&g_cpu_state[cpu], 3);
        halt();
    }
    if ((affinity & 0xFF00FFFFFFULL) != g_cpu_mpidr[cpu] || boot_irq_init(&g_smp_irq) < 0) {
        store_word(&g_cpu_state[cpu], 3);
        halt();
    }
    boot_timer_start();
    store_word(&g_cpu_state[cpu], 1);
    uint32_t epoch = 0;
    uint64_t last_sgi = 0;
    for (;;) {
        uint32_t next = load_word(&g_epoch);
        if (next != epoch) {
            epoch = next;
            int result = g_vm_work ? boot_vm_run((uint32_t)cpu, probe) : smp_work(cpu);
            store_word(&g_cpu_state[cpu], result < 0 ? 3 : 2);
        }
        uint64_t received = boot_irq_cpu_sgis((uint32_t)cpu);
        if (received != last_sgi) {
            last_sgi = received;
            if (boot_irq_send_sgi(g_cpu_mpidr[0]) < 0) store_word(&g_cpu_state[cpu], 3);
        }
        __asm__ volatile("yield");
    }
}

static int test_smp(void) {
    g_vm_work = 0;
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    // Serialize round trips: SGIs are notifications and may coalesce, so do not
    // mistake one pending interrupt for an exact counter of concurrent sends.
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        uint64_t before_target = boot_irq_cpu_sgis(cpu), before_primary = boot_irq_cpu_sgis(0);
        if (boot_irq_send_sgi(g_cpu_mpidr[cpu]) < 0) return -1;
        uint64_t begin = counter();
        while (boot_irq_cpu_sgis(cpu) <= before_target || boot_irq_cpu_sgis(0) <= before_primary) {
            if (counter() - begin > frequency) return -1;
            __asm__ volatile("yield");
        }
    }
    print("NEVA_DIAG_SMP_SGI_OK\n");
    size_t before = pmm_free_count();
    uint64_t ticks[BOOT_IRQ_CPUS];
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (load_word(&g_cpu_state[cpu]) == 3) return -1;
        ticks[cpu] = boot_irq_cpu_ticks(cpu);
        g_shared_pages[cpu] = pmm_alloc_page();
        if (!g_shared_pages[cpu]) return -1;
        store_word(&g_cpu_stage[cpu], 0);
        store_word(&g_cpu_state[cpu], 1);
    }
    uint64_t begin = counter();
    store_word(&g_epoch, load_word(&g_epoch) + 1);
    if (smp_work(0) < 0) { store_word(&g_cpu_state[0], 3); return -1; }
    store_word(&g_cpu_state[0], 2);
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        while (load_word(&g_cpu_state[cpu]) != 2 || boot_irq_cpu_ticks(cpu) < ticks[cpu] + 8) {
            if (load_word(&g_cpu_state[cpu]) == 3 || counter() - begin > frequency * 20) return -1;
            __asm__ volatile("yield");
        }
        if (boot_irq_cpu_unexpected(cpu)) return -1;
        if (pmm_frame_release(g_shared_pages[cpu]) < 0) return -1;
        print_hex("SMP_CPU=", cpu);
        print_hex("SMP_timer_IRQs=", boot_irq_cpu_ticks(cpu));
        print_hex("SMP_SGIs=", boot_irq_cpu_sgis(cpu));
    }
    if (pmm_free_count() != before || pmm_check_invariants() < 0) return -1;
    print_hex("SMP_free_pages=", before);
    print_hex("SMP_test_counter_ticks=", counter() - begin);
    print("NEVA_DIAG_SMP_TEST_OK: concurrent buddy allocation, cache handoff, timers\n");
    return 0;
}

static int test_vm(void) {
    if (!g_ram_ready || !g_irq_ready || boot_vm_prepare(g_cpu_count) < 0) return -1;
    uint64_t ticks[BOOT_IRQ_CPUS], frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (load_word(&g_cpu_state[cpu]) == 3) return -1;
        ticks[cpu] = boot_irq_cpu_ticks(cpu);
        store_word(&g_cpu_state[cpu], 1);
    }
    g_vm_work = 1;
    uint64_t begin = counter();
    print("NEVA_DIAG_VM_TEST_BEGIN\n");
    store_word(&g_epoch, load_word(&g_epoch) + 1);
    if (boot_vm_run(0, probe) < 0) return -1;
    store_word(&g_cpu_state[0], 2);
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        while (load_word(&g_cpu_state[cpu]) != 2 || boot_irq_cpu_ticks(cpu) < ticks[cpu] + 8) {
            if (load_word(&g_cpu_state[cpu]) == 3 || counter() - begin > frequency * 20) return -1;
            __asm__ volatile("yield");
        }
        if (boot_irq_cpu_unexpected(cpu)) return -1;
        print_hex("VM_CPU=", cpu);
        print_hex("VM_timer_IRQs=", boot_irq_cpu_ticks(cpu));
    }
    if (boot_vm_finish() < 0) return -1;
    print_hex("VM_rounds=", boot_vm_rounds());
    print_hex("VM_reused_ASIDs=", boot_vm_reused_tags());
    print_hex("VM_retirement_reused_ASIDs=", boot_vm_retire_reused_tags());
    print_hex("VM_free_pages=", pmm_free_count());
    print_hex("VM_counter_ticks=", counter() - begin);
    print("NEVA_DIAG_VM_TEST_OK: ASIDs, remote BBM, permissions, unmap, global TLBI, retirement\n");
    return 0;
}

static int start_smp(const DtbInfo* info) {
    if (!info || !g_irq_ready || !info->cpu_count || info->cpu_count > BOOT_IRQ_CPUS) return -1;
    uint64_t primary;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(primary));
    g_cpu_mpidr[0] = primary & 0xFF00FFFFFFULL;
    g_smp_irq = (BootIrqResources){info->gicd_base, info->gicd_size,
        info->gicr_base, info->gicr_size, info->timer_intid};
    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpu_mpidr[i] == g_cpu_mpidr[0]) continue;
        if (info->cpu_enable_method[i] != DTB_CPU_ENABLE_PSCI || g_cpu_count >= BOOT_IRQ_CPUS) return -1;
        g_cpu_mpidr[g_cpu_count++] = info->cpu_mpidr[i];
    }
    if (g_cpu_count != info->cpu_count) return -1;
    store_word(&g_cpu_state[0], 1);
    // CPU_ON begins with caches disabled. Publish every dirty Image cache line,
    // including the immutable tables and startup topology, before releasing CPUs.
    uint64_t ctr, frequency;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    size_t line = 4UL << ((ctr >> 16) & 15U);
    for (uintptr_t address = (uintptr_t)_start; address < (uintptr_t)__diagnostic_image_end; address += line) {
        if (boot_mmu_descriptor(address)) __asm__ volatile("dc cvac, %0" : : "r"(address) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t cpu = 1; cpu < g_cpu_count; cpu++) {
        int64_t result = psci_cpu_on((PsciConduit)info->psci_conduit, g_cpu_mpidr[cpu],
                                     (uintptr_t)diagnostic_secondary_entry, cpu);
        print_hex("SMP_CPU_ON_MPIDR=", g_cpu_mpidr[cpu]);
        print_hex("SMP_CPU_ON_result=", (uint64_t)result);
        if (result != PSCI_SUCCESS) return -1;
        uint64_t begin = counter();
        while (load_word(&g_cpu_state[cpu]) == 0) {
            if (counter() - begin > frequency * 3) return -1;
            __asm__ volatile("yield");
        }
        if (load_word(&g_cpu_state[cpu]) != 1) return -1;
        print_hex("SMP_MIDR=", g_cpu_midr[cpu]);
        print_hex("SMP_SCTLR=", g_cpu_sctlr[cpu]);
        print("NEVA_DIAG_SECONDARY_PROTECTION_OK\n");
    }
    print_hex("SMP_online_CPUs=", g_cpu_count);
    if (test_smp() < 0) return -1;
    return test_vm();
}

static int test_ram(void) {
    if (!g_ram_ready || pmm_free_count() != g_pmm.pages) return -1;
    uint64_t started = counter(), interrupts = boot_timer_count();
    print("NEVA_DIAG_RAM_TEST_BEGIN\n");
    for (size_t i = 0; i < g_pmm.pages; i++) {
        if (!pmm_alloc_page()) return -1;
    }
    if (pmm_alloc_page() || pmm_free_count()) return -1;
    print_hex("PMM_exhaustion_counter_ticks=", counter() - started);
    if (pmm_check_invariants() < 0) return -1;
    print_hex("RAM_held_pages=", g_pmm.pages);
    print("NEVA_DIAG_RAM_EXHAUSTION_OK\n");
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4UL << ((ctr >> 16) & 15U);
    // All pages remain allocated for both passes. Address-dependent words
    // distinguish physical aliases; complement pass toggles every tested bit.
    for (unsigned int pass = 0; pass < 2; pass++) {
        uint64_t salt = pass ? 0x5A5AA5A596966969ULL : 0xA5A55A5A69699696ULL;
        for (size_t extent = 0; extent < g_pmm.count; extent++) {
            BootRamRange r = g_pmm.usable[extent];
            for (uintptr_t address = r.base; address < r.base + r.size; address += 8) {
                *(volatile uint64_t*)address = address ^ salt;
            }
            // Force writeback and invalidate CPU cache copies before readback.
            for (uintptr_t address = r.base; address < r.base + r.size; address += line)
                __asm__ volatile("dc civac, %0" : : "r"(address) : "memory");
            __asm__ volatile("dsb sy" ::: "memory");
            print_hex("RAM_written_extent=", r.base);
        }
        // Verify only after writing ALL banks so aliases across banks fail.
        for (size_t extent = 0; extent < g_pmm.count; extent++) {
            BootRamRange r = g_pmm.usable[extent];
            for (uintptr_t address = r.base; address < r.base + r.size; address += 8) {
                uint64_t actual = *(volatile uint64_t*)address;
                if (actual != (address ^ salt)) {
                    print_hex("RAM_bad_address=", address);
                    print_hex("RAM_expected=", address ^ salt);
                    print_hex("RAM_actual=", actual);
                    return -1;
                }
            }
            print_hex("RAM_verified_extent=", r.base);
            print_hex("RAM_verified_end=", r.base + r.size);
        }
        print_hex("RAM_pattern_pass=", pass + 1);
    }
    for (size_t i = g_pmm.pages; i-- > 0;) {
        if (pmm_frame_release(boot_pmm_address(&g_pmm, i)) < 0) return -1;
    }
    if (pmm_free_count() != g_pmm.pages
        || pmm_frame_release(boot_pmm_address(&g_pmm, 0)) == 0
        || pmm_frame_release((uintptr_t)_start) == 0) return -1;
    // Exercise another allocation/release before the second exhaustion.
    uintptr_t first = pmm_alloc_page();
    if (!first || pmm_frame_release(first) < 0) return -1;
    for (size_t i = 0; i < g_pmm.pages; i++) if (!pmm_alloc_page()) return -1;
    if (pmm_alloc_page()) return -1;
    for (size_t i = g_pmm.pages; i-- > 0;)
        if (pmm_frame_release(boot_pmm_address(&g_pmm, i)) < 0) return -1;
    if (pmm_check_invariants() < 0) return -1;
    print_hex("RAM_test_counter_ticks=", counter() - started);
    print_hex("RAM_test_timer_IRQs=", boot_timer_count() - interrupts);
    print_hex("RAM_free_pages=", pmm_free_count());
    if (pmm_free_count() != g_pmm.pages || boot_irq_unexpected_count()
        || (g_irq_ready && boot_timer_count() == interrupts)) return -1;
    print("NEVA_DIAG_RAM_TEST_OK: two full-byte patterns, exhaustion, free, reallocation\n");
    return 0;
}

_Noreturn void bringup_main(uintptr_t dtb, uint64_t entry_el, uintptr_t image_base) {
    early_console_init();
    uint64_t current_el, midr, mpidr, sctlr;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(current_el));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    print("\nNEVA_DIAG_ENTRY: " NEVA_PLATFORM "\n");
    print_hex("entry_EL=", entry_el);
    print_hex("current_EL=", current_el >> 2);
    print_hex("Image=", image_base);
    print_hex("MIDR=", midr);
    print_hex("MPIDR=", mpidr);
    print_hex("SCTLR_EL1=", sctlr);
    print_hex("DTB=", dtb);
    if (current_el != 4 || (sctlr & 1U)) {
        print("NEVA_DIAG_FAIL: expected EL1 with MMU off\n");
        halt();
    }
    show_counter();

    DtbInfo info;
    int dtb_valid = 0;
    if (!dtb || (dtb & 7U) || dtb_parse(dtb, &info) < 0) {
        print("NEVA_DIAG_DTB_FAIL: absent, unaligned or unsupported FDT\n");
    } else {
        dtb_valid = 1;
        print("model="); print(info.model); print("\n");
        print("compatible="); print(info.primary_compatible); print("\n");
        print("stdout-path="); print(info.stdout_path); print("\n");
        print_hex("DTB_size=", info.dtb_size);
        // Legacy kernel fields describe the first tuple; allocation uses the full map.
        print_hex("RAM_first_bank_base=", info.ram_base);
        print_hex("RAM_first_bank_size=", info.ram_size);
        print_hex("PSCI_conduit=", info.psci_conduit);
        for (uint32_t i = 0; i < info.cpu_count; i++) {
            print_hex("CPU_MPIDR=", info.cpu_mpidr[i]);
        }
        print("NEVA_DIAG_DTB_OK\n");
    }
    if (dtb_valid && prepare_ram(dtb, &info) < 0) {
        print("NEVA_DIAG_RAM_MAP_FAIL\n");
        halt();
    }
    if (start_mmu(dtb, dtb_valid ? &info : NULL) < 0) {
        print("NEVA_DIAG_MMU_FAIL\n");
        halt();
    }
    if (g_ram_ready) {
        if (pmm_init_map(&g_production_memory, g_pmm_metadata, g_pmm_metadata_bytes) < 0
            || pmm_free_count() != g_pmm.pages || pmm_check_invariants() < 0) {
            print("NEVA_DIAG_PRODUCTION_PMM_FAIL\n");
            halt();
        }
        pmm_enable_smp(); // Enable the real IRQ-safe lock; only the boot CPU runs here.
        print("NEVA_DIAG_PRODUCTION_PMM_READY\n");
    }
    if (start_interrupts(dtb_valid ? &info : NULL) < 0) print("NEVA_DIAG_GIC_TIMER_FAIL\n");
    if (g_ram_ready && test_production_ownership() < 0) {
        print("NEVA_DIAG_PMM_OWNERSHIP_FAIL\n");
        halt();
    }
    if (g_ram_ready && start_smp(&info) < 0) {
        print("NEVA_DIAG_SMP_FAIL\n");
        halt();
    }
    print("NEVA_DIAG_READY: h=help, s=SMP test, v=VM test, m=all-RAM test, "
          "t=counter, e=exception test; other bytes echo\n");
    for (;;) {
        int value = early_console_getc();
        if (value < 0) {
            __asm__ volatile("yield");
        } else if (value == 'h' || value == '?') {
            print("MMU active; s=SMP test, v=VM test, m=all-RAM test, t=counter, i=IRQ count, "
                  "e=BRK and halt; reset returns to U-Boot\n");
        } else if (value == 't') {
            show_counter();
        } else if (value == 's') {
            if (test_smp() < 0) { print("NEVA_DIAG_SMP_FAIL\n"); halt(); }
        } else if (value == 'v') {
            if (test_vm() < 0) { print("NEVA_DIAG_VM_TEST_FAIL\n"); halt(); }
        } else if (value == 'm') {
            if (test_ram() < 0) {
                print("NEVA_DIAG_RAM_TEST_FAIL\n");
                halt();
            }
        } else if (value == 'e') {
            __asm__ volatile("brk #0x3588");
        } else if (value == 'i') {
            print_hex("timer_IRQs=", boot_timer_count());
            print_hex("unexpected_IRQs=", boot_irq_unexpected_count());
            print(g_irq_ready ? "NEVA_DIAG_IRQ_LIVE\n" : "NEVA_DIAG_IRQ_UNAVAILABLE\n");
        } else {
            if (value == '\r' || value == '\n') print("\n");
            else putc_checked((char)value);
        }
    }
}
