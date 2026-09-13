#include "dtb.h"
#include "early_console.h"
#include "boot_mmu.h"
#include "boot_irq.h"
#include "thread.h"
#include <stddef.h>
#include <stdint.h>

// This bootstrap profile has no scheduler, heap or user capabilities yet.
// Keep stack guards active even before random entropy becomes available.
uintptr_t __stack_chk_guard = 0x9E3779B97F4A7C15ULL;

extern char _start[], __diagnostic_text_end[], __diagnostic_rodata_end[];
extern char __diagnostic_rw_end[], __diagnostic_stack_bottom[], __diagnostic_stack_top[];
extern char __diagnostic_exception_stack_bottom[], __diagnostic_exception_stack_top[];
extern char diagnostic_load_fault[], diagnostic_load_resume[];
extern char diagnostic_store_fault[], diagnostic_store_resume[], diagnostic_exec_resume[];
extern int diagnostic_probe_load(uintptr_t address);
extern int diagnostic_probe_store(uintptr_t address);
extern int diagnostic_probe_exec(uintptr_t address);
static uint32_t g_nx_code[2] = {0xD65F03C0, 0xD503201F}; // RET, NOP in writable, NX data.
static uintptr_t g_probe_pc, g_probe_resume, g_probe_far;
static uint64_t g_probe_ec, g_probe_fsc_class, g_probe_write;
static int g_irq_ready;
static BootMemoryMap g_memory;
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
    (void)level;
    print(message);
}

_Noreturn void __stack_chk_fail(void) {
    print("NEVA_DIAG_FAIL: stack guard\n");
    halt();
}

_Noreturn void bringup_exception(uint64_t slot, uint64_t esr, uint64_t elr, uint64_t far) {
    print("NEVA_DIAG_EXCEPTION\n");
    print_hex("vector=", slot);
    print_hex("ESR=", esr);
    print_hex("ELR=", elr);
    print_hex("FAR=", far);
    halt();
}

void bringup_sync(TrapFrame* frame) {
    uint64_t esr, far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    if (g_probe_pc && frame->elr_el1 == g_probe_pc && far == g_probe_far
        && (esr >> 26) == g_probe_ec && (esr & 0x3CU) == g_probe_fsc_class
        && !(esr & (1U << 10)) && ((esr >> 6) & 1U) == g_probe_write) {
        frame->elr_el1 = g_probe_resume;
        g_probe_pc = 0;
        return;
    }
    bringup_exception(4, esr, frame->elr_el1, far);
}

static int probe(uintptr_t address, int kind) {
    g_probe_far = address;
    g_probe_ec = kind == 2 ? 0x21 : 0x25;
    g_probe_write = kind == 1;
    g_probe_fsc_class = kind == 0 ? 4 : 12;
    g_probe_pc = kind == 0 ? (uintptr_t)diagnostic_load_fault
        : kind == 1 ? (uintptr_t)diagnostic_store_fault : address;
    g_probe_resume = kind == 0 ? (uintptr_t)diagnostic_load_resume
        : kind == 1 ? (uintptr_t)diagnostic_store_resume : (uintptr_t)diagnostic_exec_resume;
    __asm__ volatile("dsb sy" ::: "memory");
    int result = kind == 0 ? diagnostic_probe_load(address)
        : kind == 1 ? diagnostic_probe_store(address) : diagnostic_probe_exec(address);
    int trapped = !g_probe_pc;
    g_probe_pc = 0;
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
    if (g_ram_ready) {
        for (size_t i = 0; i < g_pmm.count; i++) {
            BootRamRange r = g_pmm.usable[i];
            if (boot_mmu_map(r.base, r.size, BOOT_MAP_RW) < 0) return -1;
        }
    }
    print_hex("MMU_tables=", boot_mmu_table_count());
    if (boot_mmu_enable() < 0) return -1;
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
                           __diagnostic_exception_stack_top - _start) < 0
        || boot_memory_reserve(&g_memory, dtb, info->dtb_size) < 0
        || boot_pmm_init(&g_pmm, &g_memory, g_page_bitmap, sizeof(g_page_bitmap)) < 0) return -1;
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

static int test_ram(void) {
    if (!g_ram_ready || g_pmm.free_pages != g_pmm.pages) return -1;
    uint64_t started = counter(), interrupts = boot_timer_count();
    print("NEVA_DIAG_RAM_TEST_BEGIN\n");
    for (size_t i = 0; i < g_pmm.pages; i++) {
        if (boot_pmm_alloc(&g_pmm) != boot_pmm_address(&g_pmm, i)) return -1;
    }
    if (boot_pmm_alloc(&g_pmm) || g_pmm.free_pages) return -1;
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
        if (boot_pmm_free(&g_pmm, boot_pmm_address(&g_pmm, i)) < 0) return -1;
    }
    if (g_pmm.free_pages != g_pmm.pages
        || boot_pmm_free(&g_pmm, boot_pmm_address(&g_pmm, 0)) == 0
        || boot_pmm_free(&g_pmm, (uintptr_t)_start) == 0) return -1;
    // Reset next-fit order by returning the first page, then exhaust a second time.
    uintptr_t first = boot_pmm_alloc(&g_pmm);
    if (!first || boot_pmm_free(&g_pmm, first) < 0) return -1;
    for (size_t i = 0; i < g_pmm.pages; i++) if (!boot_pmm_alloc(&g_pmm)) return -1;
    if (boot_pmm_alloc(&g_pmm)) return -1;
    for (size_t i = g_pmm.pages; i-- > 0;)
        if (boot_pmm_free(&g_pmm, boot_pmm_address(&g_pmm, i)) < 0) return -1;
    print_hex("RAM_test_counter_ticks=", counter() - started);
    print_hex("RAM_test_timer_IRQs=", boot_timer_count() - interrupts);
    print_hex("RAM_free_pages=", g_pmm.free_pages);
    if (g_pmm.free_pages != g_pmm.pages || boot_irq_unexpected_count()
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
    if (start_interrupts(dtb_valid ? &info : NULL) < 0) print("NEVA_DIAG_GIC_TIMER_FAIL\n");
    print("NEVA_DIAG_READY: h=help, m=all-RAM test, t=counter, e=exception test; other bytes echo\n");
    for (;;) {
        int value = early_console_getc();
        if (value < 0) {
            __asm__ volatile("yield");
        } else if (value == 'h' || value == '?') {
            print("MMU active; m=all-RAM test, t=counter, i=IRQ count, e=BRK and halt; reset returns to U-Boot\n");
        } else if (value == 't') {
            show_counter();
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
