if host_machine.cpu_family() == 'mips'
    diagnostic_ld = meson.current_source_dir() / 'bcm7231-sml482.ld'
    diagnostic = executable(
        'neva-diagnostic',
        files(
            '../../boot/mips32/diagnostic.S',
            '../../adapters/arch/mips32/bringup.c',
            '../../adapters/arch/mips32/cpu.c',
            '../../adapters/arch/mips32/jtlb.c',
            '../../adapters/arch/mips32/spinlock.c',
            '../../adapters/drivers/uart/early_brcm_16550.c',
            '../../adapters/generic/linear_physical_access.c',
            '../../core/asid.c',
            '../../core/boot_pmm.c',
            '../../core/lib.c',
            '../../core/pmm.c',
        ),
        name_suffix: 'elf',
        pie: false,
        include_directories: include_directories('../../ports', '../../core'),
        c_args: kernel_base_c_args + ['-DNEVA_PLATFORM="' + get_option('platform') + '"'],
        link_args: ['-nostdlib', '-fuse-ld=lld', '-static', '-Wl,-m,elf32ltsmip',
                    '-Wl,--hash-style=sysv', '-T' + diagnostic_ld],
        link_depends: files('bcm7231-sml482.ld'),
        install: false,
    )
    objcopy = find_program('llvm-objcopy')
    diagnostic_image = custom_target(
        'neva-image',
        input: diagnostic,
        output: 'neva-Image',
        command: [objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'],
        build_by_default: true,
    )
    boot_pmm_test = executable(
        'boot_pmm_test',
        files('../../core/boot_pmm.c', '../../tests/host/boot_pmm_test.c'),
        native: true,
        c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG'],
        include_directories: include_directories('../../ports'),
        install: false,
    )
    test('boot-pmm', boot_pmm_test)
    summary({'Platform': get_option('platform'), 'Arch': 'mips32 (mipsel)',
             'Boot profile': 'BCM7231 diagnostic', 'Image': meson.current_build_dir() / 'neva-Image'},
            section: 'Neva target')
    subdir_done()
endif

diagnostic_uart = '../../adapters/drivers/uart/early_pl011.c'
diagnostic_platform_args = ['-DNEVA_DIAG_UART_BASE=0x09000000UL', '-DNEVA_DIAG_GICD_BASE=0x08000000UL',
                           '-DNEVA_DIAG_GICR_BASE=0x080A0000UL']
if get_option('platform') == 'orangepi-5-ultra'
    diagnostic_uart = '../../adapters/drivers/uart/early_dw_apb.c'
    diagnostic_platform_args = ['-DNEVA_DIAG_UART_BASE=0xFEB50000UL',
                               '-DNEVA_DIAG_GICD_BASE=0xFE600000UL', '-DNEVA_DIAG_GICR_BASE=0xFE680000UL']
endif
diagnostic = executable(
    'neva-diagnostic',
    files('../../boot/diagnostic.S', '../../adapters/arch/arm64/bringup.c', '../../adapters/drivers/fdt/dtb.c',
          '../../core/lib.c', '../../core/boot_pmm.c', '../../core/pmm.c', '../../adapters/arch/arm64/spinlock.c',
          '../../adapters/generic/linear_physical_access.c', '../../adapters/arch/arm64/boot_mmu.c',
          '../../adapters/arch/arm64/boot_gic.c', '../../adapters/arch/arm64/psci.c', '../../adapters/arch/arm64/address_space.c',
          '../../core/asid.c', '../../adapters/arch/arm64/bringup_vm.c', diagnostic_uart),
    name_suffix: 'elf',
    pie: false,
    include_directories: include_directories('../../ports'),
    c_args: kernel_base_c_args + diagnostic_platform_args + [
        '-Os', '-mstrict-align', '-fno-pic', '-fno-pie', '-fvisibility=hidden', '-fno-jump-tables',
        '-DNEVA_PLATFORM="' + get_option('platform') + '"',
    ],
    link_args: ['-nostdlib', '-static', '-no-pie', '-Wl,--no-dynamic-linker', '-Wl,--emit-relocs',
                '-T' + meson.current_source_dir() / 'linker.ld'],
    link_depends: files('linker.ld'),
    install: false,
)
objcopy = find_program('aarch64-none-elf-objcopy')
boot_mmu_test = executable(
    'boot_mmu_test', files('../../adapters/arch/arm64/boot_mmu.c', '../../tests/host/boot_mmu_test.c'),
    native: true, c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: include_directories('../../ports'), install: false,
)
test('boot-mmu-tables', boot_mmu_test)
diagnostic_image = custom_target(
    'neva-image',
    input: diagnostic,
    output: 'neva-Image',
    command: [objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'],
    build_by_default: true,
)
test('arm64-diagnostic-image', python,
     args: [files('../../tools/check_diagnostic_image.py'), diagnostic_image, '--elf', diagnostic])
if get_option('platform') == 'qemu-virt' and qemu.found()
    test('arm64-diagnostic-boot', python,
         args: [files('../../tools/test_diagnostic_boot.py'), diagnostic_image,
                '--output', meson.current_build_dir() / 'evidence'], timeout: 180)
    test('arm64-diagnostic-tlb-negative', python,
         args: [files('../../tools/test_diagnostic_tlb_negative.py'), diagnostic_image,
                '--output', meson.current_build_dir() / 'evidence'], timeout: 60)
endif
summary({'Platform': get_option('platform'), 'Boot profile': 'MMU/GIC diagnostic (no EL0 services)',
         'Image': meson.current_build_dir() / 'neva-Image'}, section: 'Neva target')

boot_pmm_test = executable(
    'boot_pmm_test', files('../../core/boot_pmm.c', '../../tests/host/boot_pmm_test.c'),
    native: true, c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG'],
    include_directories: include_directories('../../ports'), install: false,
)
test('boot-pmm', boot_pmm_test)
