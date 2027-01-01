project(
    'neva-microkernel',
    'c',
    version: '0.1.0',
    meson_version: '>=1.3.0',
    default_options: [
        'c_std=c2x',
        'warning_level=1',
        'b_pie=false',
        'b_staticpic=false',
    ],
)

if not meson.is_cross_build()
    error('Neva is a bare-metal target. Configure with tools/setup_meson.py.')
endif

python = find_program('python3')
source_root = meson.project_source_root()
build_root = meson.project_build_root()
target_arch = host_machine.cpu_family()
boot_profile = get_option('boot_profile')

if target_arch == 'mips'
    if get_option('platform') != 'bcm7231-sml482'
        error('MIPS32 target currently requires -Dplatform=bcm7231-sml482')
    endif
    if get_option('cpu_profile') != 'auto'
        error('cpu_profile is only supported on ARM64 targets')
    endif
    if boot_profile == 'auto'
        boot_profile = 'diagnostic'
    elif boot_profile not in ['diagnostic', 'silt-ram', 'kernel-probe']
        error('MIPS32 supports boot_profile=diagnostic, silt-ram, or kernel-probe')
    endif
    kernel_base_c_args = [
        '-march=mips32',
        '-mabi=32',
        '-msoft-float',
        '-mno-abicalls',
        '-G', '0',
        '-ffreestanding',
        '-nostdlib',
        '-fno-builtin',
        '-fno-pic',
        '-fno-pie',
        '-fno-stack-protector',
        '-O2',
        '-Wall',
        '-Wextra',
        '-Wpedantic',
        '-Werror',
        '-Wno-atomic-alignment',
        '-g',
        '-DNEVA_ARCH_MIPS32',
        '-ffile-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + build_root + '=build',
    ]
    if boot_profile == 'diagnostic'
        subdir('platforms/diagnostic')
        subdir_done()
    endif
    cross_cc = find_program('clang')
    cross_ld = find_program('ld.lld')
    cross_ar = find_program('llvm-ar')
    cross_nm = find_program('llvm-nm')
    qemu = find_program('qemu-system-mipsel', required: false)
    kernel_linker_script = 'linker-mips32.ld'
    kernel_link_args = [
        '-fuse-ld=lld',
        '-Wl,-m,elf32ltsmip',
        '-Wl,--hash-style=sysv',
        '-nostdlib',
        '-static',
        '-T' + source_root / kernel_linker_script,
    ]
else
    cross_cc = find_program('aarch64-none-elf-gcc')
    cross_ld = find_program('aarch64-none-elf-ld')
    cross_ar = find_program('aarch64-none-elf-ar')
    cross_nm = find_program('aarch64-none-elf-nm')
    qemu = find_program('qemu-system-aarch64', required: false)

    cpu_profile = get_option('cpu_profile')
    if cpu_profile == 'auto'
        cpu_profile = get_option('platform') == 'orangepi-5-ultra' ? 'rk3588' : 'cortex-a72'
    endif
    if cpu_profile == 'cortex-a72'
        kernel_cpu_c_args = [
            '-mcpu=cortex-a72',
            '-mno-outline-atomics',
            '-DNEVA_ARM64_SHA2_CE=0',
        ]
        kernel_arm64_sha256_sources = files('adapters/arch/arm64/sha256_ce.c')
    elif cpu_profile == 'armv8.2-lse'
        kernel_cpu_c_args = [
            '-march=armv8.2-a+lse+crypto',
            '-mtune=neoverse-n1',
            '-mno-outline-atomics',
            '-DNEVA_ARM64_SHA2_CE=1',
        ]
        kernel_arm64_sha256_sources = files(
            'adapters/arch/arm64/sha256_ce.c',
            'adapters/arch/arm64/sha256_ce.S',
        )
    elif cpu_profile == 'rk3588'
        kernel_cpu_c_args = [
            '-march=armv8.2-a+lse+crypto+dotprod',
            '-mtune=cortex-a76',
            '-mno-outline-atomics',
            '-DNEVA_ARM64_SHA2_CE=1',
        ]
        kernel_arm64_sha256_sources = files(
            'adapters/arch/arm64/sha256_ce.c',
            'adapters/arch/arm64/sha256_ce.S',
        )
    else
        error('Unsupported cpu_profile: ' + cpu_profile)
    endif

    kernel_base_c_args = kernel_cpu_c_args + [
        '-ffreestanding',
        '-nostdlib',
        '-mgeneral-regs-only',
        '-O2',
        '-Wall',
        '-Wextra',
        '-Wpedantic',
        '-Werror',
        '-Wno-atomic-alignment',
        '-g',
        '-fstack-protector-strong',
        '-fno-omit-frame-pointer',
        '-ffile-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + build_root + '=build',
    ]
    kernel_linker_script = 'linker.ld'
    kernel_link_args = [
        '-nostdlib',
        '-static',
        '-T' + source_root / kernel_linker_script,
    ]
endif

kernel_lto_c_args = []
kernel_lto_link_args = []
if target_arch != 'mips'
    kernel_lto_c_args = [
        '-flto=1',
        '-flto-partition=one',
        '-fno-fat-lto-objects',
        '-frandom-seed=neva',
    ]
    kernel_lto_link_args = [
        '-flto=1',
        '-flto-partition=one',
        '-fuse-linker-plugin',
        '-frandom-seed=neva',
        '-ffile-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + build_root + '=build',
    ]
endif

kernel_c_args = kernel_base_c_args + kernel_lto_c_args + [
    '-DLOG_LEVEL=' + get_option('kernel_log_level').to_string(),
]
kernel_link_args += kernel_lto_link_args

if boot_profile == 'auto'
    boot_profile = get_option('platform') == 'qemu-virt' ? 'kernel' : 'diagnostic'
endif
if target_arch != 'mips' and get_option('platform') != 'qemu-virt' and boot_profile == 'kernel'
    error('RK3588 supports boot_profile=diagnostic, high, kernel-probe or silt-ram; see docs/boards/orangepi-5-ultra.md')
endif
usb_service = boot_profile == 'usb-service'
silt_ram = boot_profile == 'silt-ram'
silt_sd = boot_profile == 'silt-sd'
silt_minimal = silt_ram or silt_sd
if silt_sd and get_option('platform') != 'orangepi-5-ultra'
    error('silt-sd requires platform=orangepi-5-ultra')
endif
if target_arch != 'mips' and silt_ram and get_option('silt_rootfs') == '' and get_option('boot_bundle') == ''
    error('silt-ram requires -Dsilt_rootfs=/absolute/path/to/silt-rootfs.img or -Dboot_bundle=/absolute/path/to/boot-bundle.bin')
endif
kernel_platform_c_args = ['-DNEVA_KERNEL_PROBE=' + (boot_profile == 'kernel-probe' ? '1' : '0')]
usb_hid_test = get_option('usb_hid_test')
if usb_hid_test and not usb_service
    error('usb_hid_test requires boot_profile=usb-service')
endif
usb_probe = get_option('usb_probe')
if usb_probe and (boot_profile != 'kernel-probe' or get_option('platform') != 'orangepi-5-ultra')
    error('usb_probe requires orangepi-5-ultra with boot_profile=kernel-probe')
endif
kernel_platform_c_args += ['-DNEVA_USB_PROBE=' + (usb_probe ? '1' : '0'),
                          '-DNEVA_USB_SERVICE=' + (usb_service ? '1' : '0')]
if usb_service and get_option('platform') != 'orangepi-5-ultra'
    error('usb-service currently requires orangepi-5-ultra')
endif
if get_option('platform') == 'orangepi-5-ultra'
    kernel_platform_c_args += ['-DNEVA_BOARD_RK3588', '-mstrict-align']
    kernel_link_args += ['-Wl,--defsym=__platform_phys_base=0x02000000']
endif
kernel_platform_c_args += ['-DNEVA_SILT_SD=' + (silt_sd ? '1' : '0')]
kernel_c_args += kernel_platform_c_args
if boot_profile == 'high'
    subdir('platforms/high')
    subdir_done()
endif
if boot_profile == 'diagnostic'
    subdir('platforms/diagnostic')
    subdir_done()
endif

kernel_include_dirs = [
    include_directories('ports', 'core', 'adapters', 'apps'),
]

kernel_sources = files(
    'core/boot/kmain.c',
    'core/boot/smp.c',
    'core/boot/init_spawn.c',
    'core/init_manifest_format.c',
    'core/proc/image.c',
    'core/proc/construct.c',
    'core/kernel_probe.c',
    'core/boot_pmm.c',
    'core/boot_bundle_format.c',
    'core/boot_bundle_ed25519.c',
    'core/boot_bundle.c',
    'core/filesystem_service_format.c',
    'core/device/mapping.c',
    'core/device/irq.c',
    'core/device/mmio.c',
    'core/device/dma.c',
    'core/device/device.c',
    'core/device/catalog.c',
    'core/service_format.c',
    'core/service/service_runtime.c',
    'core/service/port.c',
    'core/service/remote.c',
    'core/service/binding.c',
    'core/service/call/cleanup.c',
    'core/service/call/pager_fault.c',
    'core/service/call/cancel.c',
    'core/service/syscall/call.c',
    'core/service/syscall/recv.c',
    'core/service/syscall/reply.c',
    'core/service/syscall/wait.c',
    'core/proc/process_domain.c',
    'core/proc/process/object.c',
    'core/proc/process/fork.c',
    'core/proc/process/rpc.c',
    'core/proc/factory/bootstrap.c',
    'core/proc/factory/spawn.c',
    'core/proc/factory/rpc.c',
    'core/proc/job/orphans.c',
    'core/proc/job/membership.c',
    'core/proc/job/rpc.c',
    'core/proc/group/move.c',
    'core/proc/group/rpc.c',
    'core/service_queue.c',
    'core/cap/global.c',
    'core/cap/rights.c',
    'core/cap/table.c',
    'core/cap/transfer.c',
    'core/cap/lifecycle.c',
    'core/event.c',
    'core/byte_stream.c',
    'core/event_state.c',
    'core/trap/entry.c',
    'core/trap/fault.c',
    'core/trap/irq.c',
    'core/trap/dispatch.c',
    'core/trap/rpc.c',
    'core/trap/signal.c',
    'core/trap/cap.c',
    'core/trap/cred.c',
    'core/trap/sync.c',
    'core/trap/proc/wait.c',
    'core/trap/proc/fork.c',
    'core/trap/proc/exec.c',
    'core/trap/proc/thread.c',
    'core/trap/ipc/call.c',
    'core/trap/ipc/recv.c',
    'core/trap/ipc/reply.c',
    'core/trap/ipc/wait.c',
    'core/trap/vm/map.c',
    'core/trap/vm/pager.c',
    'core/ipc_console.c',
    'core/ipc_buffer.c',
    'core/ipc_endpoint.c',
    'adapters/generic/uart_console.c',
    'core/sched/registry.c',
    'core/sched/wait.c',
    'core/sched/event.c',
    'core/sched/child_wait.c',
    'core/sched/signal.c',
    'core/sched/reap.c',
    'core/sched/switch.c',
    'core/sched/futex.c',
    'core/timekeeping.c',
    'core/lib.c',
    'core/memory.c',
    'core/system.c',
    'core/audit_metrics.c',
    'core/pmm.c',
    'adapters/generic/linear_physical_access.c',
    'core/asid.c',
    'core/vm/pool.c',
    'core/vm/backing.c',
    'core/vm/lifetime.c',
    'core/vm/layout.c',
    'core/vm/area_map.c',
    'core/vm/protect.c',
    'core/vm/retained.c',
    'core/vm_quota.c',
    'core/vm_failure.c',
    'core/vm_fault.c',
    'core/vm_writeback.c',
    'core/vm_object.c',
    'core/vm_object_truncate.c',
    'core/pager_object.c',
    'core/pager_dependency.c',
    'core/frame_grant.c',
    'core/pager_request.c',
    'core/pager_wait.c',
    'core/sys_vm.c',
    'core/user_access.c',
    'core/elf/validate.c',
    'core/elf/load_buffer.c',
    'core/elf/load_vmo.c',
    'core/irq.c',
    'core/stack_protector.c',
    'core/signal.c',
    'core/cpulocal.c',
    'core/credential.c',
    'core/process_authority.c',
    'core/prng.c',
    'core/kmsg.c',
    'core/panic.c',
    'core/shm.c',
)

if target_arch == 'mips'
    kernel_sources += files(
        'boot/mips32/boot.S',
        'boot/mips32/vectors.S',
        'adapters/platform/bcm7231/kernel_platform.c',
        'adapters/drivers/uart/early_brcm_16550.c',
        'adapters/drivers/uart/brcm_16550.c',
        'adapters/arch/mips32/cpu.c',
        'adapters/arch/mips32/fault_access.c',
        'adapters/arch/mips32/fp_context.c',
        'adapters/arch/mips32/generic_timer.c',
        'adapters/arch/mips32/irq_controller.c',
        'adapters/arch/mips32/kernel_address.c',
        'adapters/arch/mips32/mmio_decode.c',
        'adapters/arch/mips32/mmu.c',
        'adapters/arch/mips32/rt_div64.c',
        'adapters/arch/mips32/sha256_stub.c',
        'adapters/arch/mips32/spinlock.c',
        'adapters/arch/mips32/tls_context.c',
        'adapters/arch/mips32/trap_frame.c',
    )
else
    kernel_sources += files(
        'boot/boot.S',
        'boot/vectors.S',
        'adapters/platform/kernel_platform.c',
        'adapters/drivers/uart/pl011.c',
        'adapters/arch/arm64/fault_access.c',
        'adapters/arch/arm64/fp_context.c',
        'adapters/arch/arm64/tls_context.c',
        'adapters/arch/arm64/cpu.c',
        'adapters/arch/arm64/irq_controller.c',
        'adapters/arch/arm64/mmio_decode.c',
        'adapters/arch/arm64/mmu_hw.c',
        'adapters/arch/arm64/spinlock.c',
        'adapters/arch/arm64/trap_frame.c',
        'adapters/platform/device_discovery.c',
        'adapters/platform/pci_ecam.c',
        'adapters/drivers/rtc/pl031.c',
        'adapters/drivers/virtio/virtio_rng.c',
        'adapters/arch/arm64/gicv3.c',
        'adapters/arch/arm64/smmuv3.c',
        'adapters/arch/arm64/generic_timer.c',
        'adapters/arch/arm64/psci.c',
        'adapters/arch/arm64/kernel_address.c',
        'core/mmu.c',
        'adapters/arch/arm64/address_space.c',
        'adapters/drivers/virtio/virtio_mmio.c',
        'adapters/drivers/fdt/dtb.c',
    ) + kernel_arm64_sha256_sources
endif

if get_option('platform') == 'orangepi-5-ultra'
    kernel_sources += files('adapters/drivers/uart/early_dw_apb.c', 'adapters/drivers/uart/dw_apb.c')
endif
if usb_probe or usb_service
    kernel_sources += files('adapters/platform/rk3588/usb_transport.c', 'core/usb_transport.c')
endif
if usb_probe
    kernel_sources += files('core/usb_probe.c', 'core/usb_descriptor.c')
else
    kernel_sources += files('adapters/generic/usb_probe_stub.c')
endif
if usb_service
    kernel_sources += files('core/usb_service.c')
endif

subdir('apps')
subdir('adapters/drivers')

minimal_manifest = custom_target(
    'minimal.manifest',
    output: 'minimal.manifest',
    command: [python, files('tools/mk_minimal_manifest.py'), '--output', '@OUTPUT@'],
    build_by_default: true,
)

usb_bundle_inputs = usb_service ? [app_target_by_name['usbcheck']] : []
usb_bundle_args = usb_service ? ['--artifact', 'usbcheck', 'executable', 'required,recovery', '@INPUT2@'] : []

boot_bundle_fixture = custom_target(
    'item-b-boot-bundle-fixture',
    input: [app_target_by_name['neva_init_stub'], minimal_manifest] + usb_bundle_inputs,
    output: 'item-b-boot-bundle.bin',
    command: [
        python,
        files('tools/mkbootbundle.py'),
        '--output', '@OUTPUT@',
        '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
        '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
        '--artifact', 'rescue', 'executable', 'recovery', '@INPUT0@',
    ] + usb_bundle_args,
    build_by_default: true,
)
external_boot_bundle = get_option('boot_bundle')
boot_bundle_input = external_boot_bundle != '' ? files(external_boot_bundle) : boot_bundle_fixture
boot_bundle_blob_header = custom_target(
    'item-b-boot-bundle-header',
    input: boot_bundle_input,
    output: 'boot_bundle_blob.h',
    command: [python, files('tools/embed_blob.py'),
              '--symbol', 'neva_boot_bundle_blob', '@INPUT@', '@OUTPUT@'],
)
boot_bundle_external_fixture = custom_target(
    'item-b-external-boot-bundle-fixture',
    input: [app_target_by_name['neva_init_stub'], minimal_manifest],
    output: 'item-b-external-boot-bundle.bin',
    command: [
        python,
        files('tools/mkbootbundle.py'),
        '--output', '@OUTPUT@',
        '--external-key-id',
        '1111111111111111111111111111111111111111111111111111111111111111',
        '--external-signature',
        '2222222222222222222222222222222222222222222222222222222222222222'
        + '2222222222222222222222222222222222222222222222222222222222222222',
        '--rollback-index', '7',
        '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
        '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
    ],
    build_by_default: false,
)

core_hexagonal_stamp = custom_target(
    'core-hexagonal-check',
    output: 'core-hexagonal-check.stamp',
    command: [
        python,
        files('tools/check_core_hexagonal.py'),
        '--root', meson.project_source_root(),
        '--output', '@OUTPUT@',
    ],
    build_always_stale: true,
)

core_platformless_sources = files(
    'core/device/mapping.c',
    'core/device/irq.c',
    'core/device/mmio.c',
    'core/device/dma.c',
    'core/device/device.c',
    'core/device/catalog.c',
    'core/sched/registry.c',
    'core/sched/wait.c',
    'core/sched/event.c',
    'core/sched/child_wait.c',
    'core/sched/signal.c',
    'core/sched/reap.c',
    'core/sched/switch.c',
    'core/sched/futex.c',
    'core/trap/entry.c',
    'core/trap/fault.c',
    'core/trap/irq.c',
    'core/trap/dispatch.c',
    'core/trap/rpc.c',
    'core/trap/signal.c',
    'core/trap/cap.c',
    'core/trap/cred.c',
    'core/trap/sync.c',
    'core/trap/proc/wait.c',
    'core/trap/proc/fork.c',
    'core/trap/proc/exec.c',
    'core/trap/proc/thread.c',
    'core/trap/ipc/call.c',
    'core/trap/ipc/recv.c',
    'core/trap/ipc/reply.c',
    'core/trap/ipc/wait.c',
    'core/trap/vm/map.c',
    'core/trap/vm/pager.c',
    'core/signal.c',
    'core/cpulocal.c',
    'core/kmsg.c',
    'core/panic.c',
    'core/kernel_probe.c',
    'core/prng.c',
    'core/boot/kmain.c',
    'core/boot/smp.c',
    'core/boot/init_spawn.c',
    'core/boot_bundle_format.c',
    'core/boot_bundle_ed25519.c',
    'core/init_manifest_format.c',
    'core/proc/image.c',
    'core/proc/construct.c',
    'core/cap/global.c',
    'core/cap/rights.c',
    'core/cap/table.c',
    'core/cap/transfer.c',
    'core/cap/lifecycle.c',
)
if target_arch != 'mips'
    core_platformless_sources += files('core/mmu.c')
endif

neva_core_platformless_check = static_library(
    'neva_core_platformless_check',
    core_platformless_sources,
    include_directories: include_directories('ports', 'core'),
    c_args: kernel_base_c_args + ['-DLOG_LEVEL=1', '-DNEVA_KERNEL_PROBE=0', '-DNEVA_USB_PROBE=0', '-DNEVA_USB_SERVICE=0', '-DNEVA_CORE_PLATFORMLESS=1'],
    build_by_default: true,
    install: false,
)

kernel_sources += [boot_bundle_blob_header, core_hexagonal_stamp]

kernel = executable(
    'neva',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args,
    link_args: kernel_link_args,
    link_depends: files(kernel_linker_script),
    install: false,
)

if target_arch != 'mips' and (boot_profile == 'kernel-probe' or silt_minimal or usb_service)
    kernel_objcopy = find_program('aarch64-none-elf-objcopy')
    kernel_image = custom_target('kernel-probe-image', input: kernel, output: 'neva-Image',
        command: [kernel_objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'], build_by_default: true)
endif

if target_arch != 'mips'
debug_kernel = executable(
    'neva-debug',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_base_c_args + kernel_lto_c_args + kernel_platform_c_args + ['-DLOG_LEVEL=0'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

fault_access_kernel = executable(
    'neva-fault-access',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args + ['-DNEVA_FAULT_ACCESS_SELF_TEST'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

panic_kernel = executable(
    'neva-panic',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args + ['-DNEVA_PANIC_SELF_TEST'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

vm_failure_kernel = executable(
    'neva-vm-failure',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args + ['-DNEVA_VM_FAILURE_TEST'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

b2_recovery_kernel = executable(
    'neva-b2-recovery',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args + ['-DNEVA_B2_RECOVERY_TEST'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

b2_init_death_kernel = executable(
    'neva-b2-init-death',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_c_args + ['-DNEVA_B2_INIT_DEATH_TEST'],
    link_args: kernel_link_args,
    link_depends: files('linker.ld'),
    build_by_default: false,
    install: false,
)

fat32_image = custom_target(
    'fat32-image',
    output: 'disk.img',
    command: [python, files('tools/mkfat32.py'), '@OUTPUT@'],
    build_by_default: not silt_minimal,
)

ext4_image = custom_target(
    'ext4-image',
    output: 'ext4.img',
    command: [python, files('tools/mkext4.py'), '@OUTPUT@'],
    build_by_default: not silt_minimal,
)

nevfs_image = custom_target(
    'nevfs-image',
    output: 'nevfs.img',
    command: [
        python,
        files('tools/mknevfs.py'),
        '@OUTPUT@',
        '8',
        '--bin-dir', build_root / 'apps',
        '--apps', ' '.join(app_names),
    ],
    depends: app_targets,
    build_by_default: not silt_minimal,
)

if target_arch != 'mips'
subdir('tests/host')

test(
    'kernel-layout',
    python,
    args: [files('tools/check_kernel_layout.py'), kernel, '--physical-base',
           get_option('platform') == 'qemu-virt' ? '0x40000000' : '0x02000000'],
    depends: kernel,
    suite: 'host',
)

test(
    'kernel-service-boundary',
    python,
    args: [files('tools/check_kernel_service_boundary.py'),
           '--nm', cross_nm.full_path(), kernel],
    depends: kernel,
    suite: 'host',
)

test(
    'hexagonal-core-boundary',
    python,
    args: [files('tools/check_core_hexagonal.py'),
           '--root', meson.project_source_root()],
    suite: 'host',
)

run_target(
    'reproducible-build-test',
    command: [python, files('tools/check_reproducible_build.py')],
)
run_target(
    'host-fuzz-test',
    command: [python, files('tools/run_host_fuzz.py')],
)
endif
endif

if target_arch != 'mips' and qemu.found()
    qemu_runner = files('tools/run_qemu.py')
    run_target(
        'run',
        command: [
            python, qemu_runner,
            '--kernel', kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--smp', '4',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'run-smp1',
        command: [
            python, qemu_runner,
            '--kernel', kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--smp', '1',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'run-gui',
        command: [
            python, qemu_runner,
            '--kernel', kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--smp', '4',
            '--gui',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'debug',
        command: [
            python, qemu_runner,
            '--kernel', debug_kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--smp', '4',
            '--debug',
        ],
        depends: [debug_kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'fault-access-test',
        command: [
            python,
            files('tools/run_fault_access_test.py'),
            fault_access_kernel,
        ],
        depends: fault_access_kernel,
    )
    run_target(
        'panic-test',
        command: [
            python,
            files('tools/run_panic_test.py'),
            panic_kernel,
        ],
        depends: panic_kernel,
    )
    run_target(
        'fs-corruption-test',
        command: [
            python,
            files('tools/run_fs_corruption_test.py'),
            '--kernel', kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'b2-recovery-test',
        command: [
            python,
            files('tools/run_b2_recovery_test.py'),
            '--kernel', b2_recovery_kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
        ],
        depends: [b2_recovery_kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'b2-init-death-test',
        command: [
            python,
            files('tools/run_b2_recovery_test.py'),
            '--kernel', b2_init_death_kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--marker', 'B2_RESCUE_MODE: initd death recovered',
            '--interactive',
        ],
        depends: [b2_init_death_kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'qemu-test',
        command: [
            python,
            files('tools/test_runner.py'),
            build_root,
            '--skip-build',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'b7-device-test',
        command: [
            python,
            files('tools/run_b7_device_test.py'),
            '--kernel', kernel,
            '--disk', fat32_image,
            '--ext4', ext4_image,
            '--nevfs', nevfs_image,
            '--smp', '4',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'qemu-test-smp4',
        command: [
            python,
            files('tools/test_runner.py'),
            build_root,
            '--skip-build',
            '--smp=4',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    run_target(
        'qemu-test-smp8',
        command: [
            python,
            files('tools/test_runner.py'),
            build_root,
            '--skip-build',
            '--smp=8',
        ],
        depends: [kernel, fat32_image, ext4_image, nevfs_image],
    )
    foreach vm_failure_smp : [1, 4, 8]
        vm_failure_suffix = ''
        if vm_failure_smp != 1
            vm_failure_suffix = '-smp' + vm_failure_smp.to_string()
        endif
        run_target(
            'vm-failure-test' + vm_failure_suffix,
            command: [
                python,
                files('tools/test_runner.py'),
                build_root,
                '--skip-build',
                '--kernel=neva-vm-failure.elf',
                '--vm-failure-test',
                '--only=vm_failure_injection',
                '--smp=' + vm_failure_smp.to_string(),
            ],
            depends: [
                vm_failure_kernel, fat32_image, ext4_image, nevfs_image,
            ],
        )
    endforeach
endif

summary(
    {
        'Cross compiler': meson.get_compiler('c').get_id(),
        'CPU profile': target_arch == 'mips' ? 'mips32' : cpu_profile,
        'Kernel LTO': target_arch != 'mips' ? 'deterministic (-flto=1 -flto-partition=one)' : 'disabled',
        'Kernel': kernel.full_path(),
        'Boot bundle': external_boot_bundle != '' ? external_boot_bundle : 'minimal-fixture',
        'Userspace applications': app_names.length(),
        'QEMU run targets': qemu.found(),
    },
    section: 'Neva build',
)
