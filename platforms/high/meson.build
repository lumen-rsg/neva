high_uart = '../../adapters/drivers/uart/early_pl011.c'
high_platform_args = ['-DNEVA_DIAG_UART_BASE=0x09000000UL', '-DNEVA_DIAG_GICD_BASE=0x08000000UL',
                      '-DNEVA_DIAG_GICR_BASE=0x080A0000UL']
if get_option('platform') == 'orangepi-5-ultra'
    high_uart = '../../adapters/drivers/uart/early_dw_apb.c'
    high_platform_args = ['-DNEVA_DIAG_UART_BASE=0xFEB50000UL', '-DNEVA_DIAG_GICD_BASE=0xFE600000UL',
                          '-DNEVA_DIAG_GICR_BASE=0xFE680000UL']
endif
high_kernel = executable(
    'neva-high',
    files('../../boot/diagnostic.S', '../../boot/high.S', '../../adapters/arch/arm64/bringup_high.c',
          '../../adapters/drivers/fdt/dtb.c', '../../core/lib.c', '../../core/boot_pmm.c', '../../core/pmm.c',
          '../../adapters/arch/arm64/spinlock.c', '../../adapters/generic/linear_physical_access.c',
          '../../adapters/arch/arm64/high_boot.c', '../../adapters/arch/arm64/boot_gic.c',
          '../../adapters/arch/arm64/psci.c', high_uart),
    name_suffix: 'elf', pie: false,
    include_directories: include_directories('../../ports'),
    c_args: kernel_base_c_args + high_platform_args + [
        '-Os', '-mstrict-align', '-fno-pic', '-fno-pie', '-fvisibility=hidden', '-fno-jump-tables',
        '-DNEVA_PLATFORM="' + get_option('platform') + '"',
    ],
    link_args: ['-nostdlib', '-static', '-no-pie', '-Wl,--no-dynamic-linker', '-Wl,--emit-relocs',
                '-T' + meson.current_source_dir() / '../diagnostic/linker.ld'],
    link_depends: files('../diagnostic/linker.ld'), install: false,
)
objcopy = find_program('aarch64-none-elf-objcopy')
high_image = custom_target(
    'neva-image', input: high_kernel, output: 'neva-Image',
    command: [objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'], build_by_default: true,
)
test('arm64-high-image', python,
     args: [files('../../tools/check_diagnostic_image.py'), high_image, '--elf', high_kernel])
summary({'Platform': get_option('platform'), 'Boot profile': 'High-address bring-up (no EL0 services)',
         'Image': meson.current_build_dir() / 'neva-Image'}, section: 'Neva target')
high_boot_test = executable(
    'high_boot_test', files('../../adapters/arch/arm64/high_boot.c', '../../tests/host/high_boot_test.c'),
    native: true, c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: include_directories('../../ports'), install: false,
)
test('high-boot-tables', high_boot_test)
if get_option('platform') == 'qemu-virt' and qemu.found()
    test('arm64-high-boot', python,
         args: [files('../../tools/test_high_boot.py'), high_image,
                '--output', meson.current_build_dir() / 'evidence'], timeout: 180)
endif
