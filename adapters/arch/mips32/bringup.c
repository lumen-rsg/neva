#include "asid.h"
#include "arch_cpu.h"
#include "boot_memory.h"
#include "boot_pmm.h"
#include "cpulocal.h"
#include "debug.h"
#include "early_console.h"
#include "jtlb.h"
#include "kernel_address.h"
#include "mmu.h"
#include "physical_access.h"
#include "pmm.h"
#include <stddef.h>
#include <stdint.h>

extern char _start[], __diagnostic_image_end[];
extern void mips32_install_vectors(void);
extern int mips32_safe_mmio_read32(uint32_t kseg1_addr, uint32_t* out_val);
extern int mips32_probe_load_u32(uintptr_t addr);
extern int mips32_probe_store_u32(uintptr_t addr, uint32_t val);
extern uint32_t mips32_enter_user(uintptr_t entry, uintptr_t user_sp);
extern void mips32_resume_kernel_from_user(uint32_t result);

volatile uint32_t g_mips32_mmio_guard_active;
volatile uint32_t g_mips32_mmio_faulted;
volatile uintptr_t g_mips32_mmio_resume_pc;
uint32_t g_mips32_user_return_ctx[11];

static BootPmm g_boot_pmm;
static uint8_t g_boot_bitmap[8192];
static BootMemoryMap g_boot_map;

static volatile uint32_t g_break_trapped;
static volatile uint32_t g_timer_irqs;
static volatile uint32_t g_timer_step_ticks;
volatile uint32_t g_expected_fault_active;
static volatile uint32_t g_expected_fault_exccode;
static volatile uint32_t g_expected_fault_badvaddr;
volatile uintptr_t g_expected_fault_resume_pc;
static volatile uint32_t g_expected_fault_caught;

static volatile uint32_t g_user_syscall_count;
static volatile uint32_t g_user_tls_observed;
static volatile uint32_t g_user_fault_caught;

static void putc_checked(char value) {
    (void)early_console_putc(value);
}

static void print(const char* text) {
    while (*text) {
        if (*text == '\n') {
            putc_checked('\r');
        }
        putc_checked(*text++);
    }
}

static void print_hex32(const char* label, uint32_t value) {
    const char digits[] = "0123456789abcdef";
    print(label);
    print("0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        putc_checked(digits[(value >> shift) & 15U]);
    }
    print("\n");
}

void kmsg_write(int level, const char* message) {
    print(kmsg_level_tag(level));
    print(message);
}

static _Noreturn void halt(void) {
    arch_irq_disable_all();
    for (;;) {
        arch_cpu_wait_interrupt();
    }
}

static _Noreturn void reboot_to_cassiopeia(void) {
    arch_kernel_sleep_ms(50U);
    *(volatile uint32_t*)0xB0404304U = 1U;
    *(volatile uint32_t*)0xB0404308U = 1U;
    halt();
}

static _Noreturn void fail(const char* msg) {
    print("NEVA_MIPS_DIAG_FAIL: ");
    print(msg);
    print("\n");
    reboot_to_cassiopeia();
}

void mips32_trap_dispatch(TrapFrame* frame, uint32_t is_tlb_refill) {
    uint32_t exccode = (frame->cp0_cause >> 2) & 0x1FU;
    uint32_t is_user = (frame->cp0_status & 0x18U) != 0U;

    if (is_tlb_refill != 0U && (exccode == 2U || exccode == 3U)) {
        uintptr_t exec_pc = ((frame->cp0_cause & 0x80000000U) != 0U)
            ? ((uintptr_t)frame->cp0_epc + 4U)
            : (uintptr_t)frame->cp0_epc;
        int is_exec = (exccode == 2U)
            && ((frame->cp0_badvaddr & ~3U) == (exec_pc & ~3U));
        int is_write = (exccode == 3U);
        if (mips32_jtlb_refill_checked((uintptr_t)frame->cp0_badvaddr,
                                       is_write, is_exec) == 0) {
            return;
        }
    }

    if (exccode == 0U && ((frame->cp0_cause >> 15) & 1U) != 0U) {
        uint32_t count;
        __asm__ volatile("mfc0 %0, $9" : "=r"(count));
        uint32_t next = count + g_timer_step_ticks;
        __asm__ volatile("mtc0 %0, $11" :: "r"(next) : "memory");
        g_timer_irqs++;
        return;
    }

    if (exccode == 7U && g_mips32_mmio_guard_active != 0U) {
        g_mips32_mmio_faulted = 1U;
        g_mips32_mmio_guard_active = 0U;
        frame->cp0_epc = (uint32_t)g_mips32_mmio_resume_pc;
        return;
    }

    if (exccode == 9U && is_user == 0U) {
        g_break_trapped++;
        frame->cp0_epc += 4U;
        return;
    }

    if (g_expected_fault_active != 0U && exccode == g_expected_fault_exccode) {
        g_expected_fault_caught = 1U;
        g_expected_fault_badvaddr = frame->cp0_badvaddr;
        g_expected_fault_active = 0U;
        frame->cp0_epc = (uint32_t)g_expected_fault_resume_pc;
        return;
    }

    if (is_user != 0U && exccode == 8U) {
        uint32_t nr = frame->regs[2];
        if (nr == 1U) {
            g_user_syscall_count++;
            g_user_tls_observed = frame->regs[5];
            frame->regs[2] = 0x55AA1234U;
            frame->cp0_epc += 4U;
            return;
        }
        if (nr == 4U) {
            uint32_t ok = (g_user_syscall_count == 1U
                && g_user_tls_observed == 0x12345678U
                && g_user_fault_caught == 1U
                && frame->regs[4] == (0x12345678U ^ 0xDEAD0004U)) ? 1U : 0U;
            frame->regs[4] = ok;
            frame->cp0_status &= ~0x18U;
            frame->cp0_epc = (uint32_t)(uintptr_t)mips32_resume_kernel_from_user;
            return;
        }
    }

    if (is_user != 0U && exccode == 4U && frame->cp0_badvaddr == 0x80000000U) {
        g_user_fault_caught = 1U;
        frame->regs[6] = 0xDEAD0004U;
        frame->cp0_epc += 4U;
        return;
    }

    print("NEVA_MIPS_UNHANDLED_TRAP\n");
    print_hex32("  ExcCode=", exccode);
    print_hex32("  Cause=", frame->cp0_cause);
    print_hex32("  Status=", frame->cp0_status);
    print_hex32("  EPC=", frame->cp0_epc);
    print_hex32("  BadVAddr=", frame->cp0_badvaddr);
    reboot_to_cassiopeia();
}

static AddressSpace* create_space(void) {
    static AddressSpace spaces[2];
    static uint32_t next_space;
    if (next_space >= 2U) {
        return NULL;
    }
    AddressSpace* as = &spaces[next_space++];
    uintptr_t pgd_phys = pmm_alloc_page();
    if (pgd_phys == 0U) {
        return NULL;
    }
    (void)pmm_frame_set_kind(pgd_phys, PMM_FRAME_PAGE_TABLE);
    uint32_t* pgd = (uint32_t*)physical_to_kernel(pgd_phys);
    for (size_t i = 0; i < 1024U; i++) {
        pgd[i] = 0U;
    }
    as->pgd = (uint64_t*)pgd;
    as->pgd_physical = pgd_phys;
    as->asid = 0ULL;
    as->user_base = 0x00400000UL;
    as->user_size = 0x00100000UL;
    if (asid_allocate(as) != NEVA_STATUS_OK) {
        return NULL;
    }
    return as;
}

static void stage1_boot_and_mmio(void) {
    uint32_t prid = 0U, cfg0 = 0U, cfg1 = 0U;
    __asm__ volatile("mfc0 %0, $15" : "=r"(prid));
    __asm__ volatile("mfc0 %0, $16" : "=r"(cfg0));
    __asm__ volatile("mfc0 %0, $16, 1" : "=r"(cfg1));
    print_hex32("CP0_PRId=", prid);
    print_hex32("CP0_Config0=", cfg0);
    print_hex32("CP0_Config1=", cfg1);

    mips32_install_vectors();
    mips32_jtlb_init();

    uint32_t prod_id = 0U, genet_val = 0U;
    if (mips32_safe_mmio_read32(0xB0404000U, &prod_id) != 0 || prod_id != 0x72310012U) {
        fail("SUN_TOP_PROD_ID mismatch");
    }
    if (mips32_safe_mmio_read32(0xB0430800U, &genet_val) == 0) {
        fail("gated GENET read did not raise DBE");
    }
    print_hex32("SUN_TOP_PROD_ID=", prod_id);
    print("NEVA_MIPS_BOOT_OK\n");
}

static void stage2_vectors(void) {
    g_break_trapped = 0U;
    __asm__ volatile("break 0" ::: "memory");
    if (g_break_trapped != 1U) {
        fail("break 0 trap count mismatch");
    }
    print("NEVA_MIPS_VECTORS_OK\n");
}

static void stage3_pmm(void) {
    physical_access_init(KERNEL_DIRECT_BASE);
    mmio_access_init(KERNEL_MMIO_BASE);

    g_boot_map = (BootMemoryMap){0};
    g_boot_map.banks[0] = (BootRamRange){0x00000000ULL, 0x10000000ULL};
    g_boot_map.bank_count = 1U;

    uintptr_t img_start = (uintptr_t)_start & 0x1FFFFFFFUL;
    uintptr_t img_end = ((uintptr_t)__diagnostic_image_end & 0x1FFFFFFFUL) + 4096U;
    if (boot_memory_reserve(&g_boot_map, 0x00000000ULL, 0x00004000ULL) != 0
        || boot_memory_reserve(&g_boot_map, img_start, img_end - img_start) != 0
        || boot_memory_reserve(&g_boot_map, 0x07000000ULL, 0x00200000ULL) != 0) {
        fail("boot_memory_reserve failed");
    }

    if (boot_pmm_init(&g_boot_pmm, &g_boot_map, g_boot_bitmap, sizeof(g_boot_bitmap)) != 0) {
        fail("boot_pmm_init failed");
    }
    uintptr_t bpage = boot_pmm_alloc(&g_boot_pmm);
    if (bpage == 0U || boot_pmm_free(&g_boot_pmm, bpage) != 0) {
        fail("boot_pmm alloc/free failed");
    }

    size_t meta_bytes = pmm_metadata_size(&g_boot_map);
    uintptr_t meta_phys = 0x01000000UL;
    if (meta_bytes == 0U
        || pmm_init_mapped(&g_boot_map, meta_phys, physical_to_kernel(meta_phys), meta_bytes) != 0) {
        fail("pmm_init_mapped failed");
    }

    uintptr_t p0 = pmm_alloc_page();
    uintptr_t p4 = pmm_alloc_pages(4);
    if (p0 == 0U || p4 == 0U || pmm_frame_acquire(p0) != 0 || pmm_frame_pin(p0) != 0
        || pmm_frame_unpin(p0) != 0 || pmm_frame_release(p0) != 0) {
        fail("pmm page ops failed");
    }
    pmm_free_page(p0);
    pmm_free_pages(p4, 4);
    if (pmm_check_invariants() != 0) {
        fail("pmm_check_invariants failed");
    }
    print_hex32("PMM_free_pages=", (uint32_t)pmm_free_count());
    print("NEVA_MIPS_PMM_OK\n");
}

static void stage4_timer_irq(void) {
    g_timer_irqs = 0U;
    g_timer_step_ticks = 3710000U; // 10 ms @ 371 MHz

    uint32_t count;
    __asm__ volatile("mfc0 %0, $9" : "=r"(count));
    uint32_t cmp = count + g_timer_step_ticks;
    __asm__ volatile("mtc0 %0, $11" :: "r"(cmp) : "memory");

    uint32_t status;
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    status = (status & ~0xFF00U) | (1U << 15) | 1U; // IM7 (IP7 timer) + IE
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(status) : "memory"
    );

    uint64_t t0 = arch_counter_read();
    while (g_timer_irqs < 10U) {
        arch_cpu_wait_interrupt();
    }
    uint64_t elapsed = arch_counter_read() - t0;
    arch_irq_disable_all();

    if (elapsed < 30000000ULL || elapsed > 50000000ULL) {
        fail("timer IRQ elapsed ticks out of expected range");
    }
    print_hex32("TIMER_10_IRQ_TICKS=", (uint32_t)elapsed);
    print("NEVA_MIPS_TIMER_IRQ_OK\n");
}

static void stage5_jtlb_asid(AddressSpace** out_as1) {
    static AddressSpace kernel_as;
    asid_pool_init(&kernel_as);

    AddressSpace* as1 = create_space();
    AddressSpace* as2 = create_space();
    if (!as1 || !as2 || as1->asid == as2->asid) {
        fail("ASID allocation failed");
    }

    uintptr_t p1 = pmm_alloc_page();
    if (p1 == 0U) {
        fail("p1 alloc failed");
    }
    // Map same VA 0x00400000 in as1 (Bank 0) and as2 (Bank 1 PA 0x20100000).
    if (mips32_jtlb_map_page(as1, 0x00400000UL, p1, PTE_USER_PRIVATE_RW) != 0
        || mips32_jtlb_map_page(as2, 0x00400000UL, 0x20100000UL, PTE_USER_PRIVATE_RW) != 0) {
        fail("jtlb map failed");
    }

    mips32_jtlb_set_active_space(0U, as1);
    asid_arch_activate(0U, (uint16_t)as1->asid, as1->pgd_physical);
    *(volatile uint32_t*)0x00400000UL = 0xA11CE001U;

    mips32_jtlb_set_active_space(0U, as2);
    asid_arch_activate(0U, (uint16_t)as2->asid, as2->pgd_physical);
    *(volatile uint32_t*)0x00400000UL = 0xB0B20002U;

    mips32_jtlb_set_active_space(0U, as1);
    asid_arch_activate(0U, (uint16_t)as1->asid, as1->pgd_physical);
    if (*(volatile uint32_t*)0x00400000UL != 0xA11CE001U) {
        fail("ASID1 value corrupted");
    }

    mips32_jtlb_set_active_space(0U, as2);
    asid_arch_activate(0U, (uint16_t)as2->asid, as2->pgd_physical);
    if (*(volatile uint32_t*)0x00400000UL != 0xB0B20002U) {
        fail("ASID2 Bank-1 value mismatch");
    }

    // Negative check 1: write to RO page raises TLBM (ExcCode=1).
    uintptr_t p_ro = pmm_alloc_page();
    if (p_ro == 0U || mips32_jtlb_map_page(as1, 0x00404000UL, p_ro, PTE_USER_PRIVATE_RO) != 0) {
        fail("RO map failed");
    }
    mips32_jtlb_set_active_space(0U, as1);
    asid_arch_activate(0U, (uint16_t)as1->asid, as1->pgd_physical);
    g_expected_fault_caught = 0U;
    g_expected_fault_exccode = 1U; // TLBM
    if (mips32_probe_store_u32(0x00404000UL, 0x12345678U) != -1
        || g_expected_fault_caught != 1U || g_expected_fault_badvaddr != 0x00404000UL) {
        fail("TLBM write-protect fault not caught");
    }

    // Negative check 2: unmapped VA raises TLBL (ExcCode=2).
    g_expected_fault_caught = 0U;
    g_expected_fault_exccode = 2U; // TLBL
    if (mips32_probe_load_u32(0x00408000UL) != -1
        || g_expected_fault_caught != 1U || g_expected_fault_badvaddr != 0x00408000UL) {
        fail("TLBL unmapped fault not caught");
    }

    asid_arch_invalidate((uint16_t)as2->asid, 0U, 1);
    if (asid_retire(as2) != NEVA_STATUS_OK) {
        fail("asid_retire(as2) failed");
    }
    *out_as1 = as1;
    print("NEVA_MIPS_JTLB_ASID_OK\n");
}

static void stage6_el0_user_syscall_tls(AddressSpace* as1) {
    uintptr_t code_pa = pmm_alloc_page();
    uintptr_t stack_pa = pmm_alloc_page();
    if (code_pa == 0U || stack_pa == 0U) {
        fail("user page alloc failed");
    }
    if (mips32_jtlb_map_page(as1, 0x00410000UL, code_pa, PTE_USER_PRIVATE_RX) != 0
        || mips32_jtlb_map_page(as1, 0x00412000UL, stack_pa, PTE_USER_PRIVATE_RW) != 0) {
        fail("user page map failed");
    }

    // Raw MIPS32r1 user program:
    //   rdhwr $a1, $29         (0x7c05e83b) -> read hardware TLS
    //   addiu $v0, $zero, 1    (0x24020001) -> syscall 1
    //   lui   $a0, 0xcafe      (0x3c04cafe)
    //   ori   $a0, $a0, 0xbabe (0x3484babe)
    //   syscall                (0x0000000c)
    //   lui   $t0, 0x8000      (0x3c088000) -> forbidden KSEG0 load (AdEL)
    //   lw    $t1, 0($t0)      (0x8d090000) -> kernel advances EPC, sets $a2=0xdead0004
    //   xor   $a0, $a1, $a2    (0x00a62026)
    //   addiu $v0, $zero, 4    (0x24020004) -> exit syscall
    //   syscall                (0x0000000c)
    static const uint32_t user_code[] = {
        0x7C05E83BU,
        0x24020001U,
        0x3C04CAFEU,
        0x3484BABEU,
        0x0000000CU,
        0x3C088000U,
        0x8D090000U,
        0x00A62026U,
        0x24020004U,
        0x0000000CU,
    };
    volatile uint32_t* dst = (volatile uint32_t*)physical_to_kernel(code_pa);
    for (size_t i = 0; i < sizeof(user_code) / sizeof(user_code[0]); i++) {
        dst[i] = user_code[i];
    }
    mips32_cache_sync_range((uintptr_t)dst, sizeof(user_code));

    // Enable hardware UserLocal (rdhwr $29) in EL0 via HWREna ($7) & UserLocal ($4, 2).
    uint32_t tls_val = 0x12345678U;
    uint32_t hwrena_mask = (1U << 29);
    __asm__ volatile("mtc0 %0, $4, 2" :: "r"(tls_val) : "memory");
    __asm__ volatile("mtc0 %0, $7, 0" :: "r"(hwrena_mask) : "memory");

    mips32_jtlb_set_active_space(0U, as1);
    asid_arch_activate(0U, (uint16_t)as1->asid, as1->pgd_physical);
    g_user_syscall_count = 0U;
    g_user_tls_observed = 0U;
    g_user_fault_caught = 0U;

    uint32_t res = mips32_enter_user(0x00410000UL, 0x00412FF0UL);
    if (res != 1U) {
        fail("EL0 user syscall/TLS/fault test failed");
    }
    print("NEVA_MIPS_EL0_SYSCALL_TLS_OK\n");
}

void mips32_diagnostic_main(void) {
    early_console_init();
    print("\nNEVA_MIPS32_DIAGNOSTIC_START\n");

    stage1_boot_and_mmio();
    stage2_vectors();
    stage3_pmm();
    stage4_timer_irq();

    AddressSpace* as1 = NULL;
    stage5_jtlb_asid(&as1);
    stage6_el0_user_syscall_tls(as1);

    print("NEVA_MIPS_DIAGNOSTIC_PASS\n");
    reboot_to_cassiopeia();
}
