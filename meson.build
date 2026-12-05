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
cross_cc = find_program('aarch64-none-elf-gcc')
cross_ld = find_program('aarch64-none-elf-ld')
cross_ar = find_program('aarch64-none-elf-ar')
cross_nm = find_program('aarch64-none-elf-nm')
qemu = find_program('qemu-system-aarch64', required: false)

source_root = meson.project_source_root()
build_root = meson.project_build_root()

kernel_base_c_args = [
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-mgeneral-regs-only',
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-g',
    '-fstack-protector-strong',
    '-fno-omit-frame-pointer',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + build_root + '=build',
]
kernel_c_args = kernel_base_c_args + [
    '-DLOG_LEVEL=' + get_option('kernel_log_level').to_string(),
]
kernel_link_args = [
    '-nostdlib',
    '-static',
    '-T' + source_root / 'linker.ld',
]

boot_profile = get_option('boot_profile')
if boot_profile == 'auto'
    boot_profile = get_option('platform') == 'qemu-virt' ? 'kernel' : 'diagnostic'
endif
if get_option('platform') != 'qemu-virt' and boot_profile == 'kernel'
    error('RK3588 supports boot_profile=diagnostic, high, kernel-probe or silt-ram; see docs/boards/orangepi-5-ultra.md')
endif
usb_service = boot_profile == 'usb-service'
silt_ram = boot_profile == 'silt-ram'
silt_sd = boot_profile == 'silt-sd'
silt_minimal = silt_ram or silt_sd
if silt_sd and get_option('platform') != 'orangepi-5-ultra'
    error('silt-sd requires platform=orangepi-5-ultra')
endif
if silt_ram and get_option('silt_rootfs') == '' and get_option('boot_bundle') == ''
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
    include_directories('services/initd/include'),
]

kernel_sources = files(
    'boot/boot.S',
    'boot/vectors.S',
    'core/boot/kmain.c',
    'core/boot/smp.c',
    'core/boot/init_spawn.c',
    'core/proc/image.c',
    'core/proc/construct.c',
    'core/kernel_probe.c',
    'core/boot_pmm.c',
    'adapters/platform/kernel_platform.c',
    'core/boot_bundle_format.c',
    'core/boot_bundle.c',
    'services/initd/src/manifest.c',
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
    'adapters/drivers/uart/pl011.c',
    'adapters/arch/arm64/fault_access.c',
    'adapters/arch/arm64/fp_context.c',
    'adapters/arch/arm64/cpu.c',
    'adapters/arch/arm64/irq_controller.c',
    'adapters/arch/arm64/mmio_decode.c',
    'adapters/arch/arm64/mmu_hw.c',
    'adapters/arch/arm64/spinlock.c',
    'adapters/arch/arm64/trap_frame.c',
    'adapters/platform/device_discovery.c',
    'adapters/drivers/virtio/virtio_rng.c',
    'core/sched/registry.c',
    'core/sched/wait.c',
    'core/sched/event.c',
    'core/sched/child_wait.c',
    'core/sched/signal.c',
    'core/sched/reap.c',
    'core/sched/switch.c',
    'core/timekeeping.c',
    'core/lib.c',
    'core/memory.c',
    'core/system.c',
    'core/audit_metrics.c',
    'adapters/arch/arm64/gicv3.c',
    'adapters/arch/arm64/generic_timer.c',
    'adapters/arch/arm64/psci.c',
    'core/pmm.c',
    'adapters/generic/linear_physical_access.c',
    'adapters/arch/arm64/kernel_address.c',
    'core/mmu.c',
    'core/asid.c',
    'adapters/arch/arm64/address_space.c',
    'core/vm.c',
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
    'core/elf.c',
    'adapters/drivers/virtio/virtio_mmio.c',
    'core/irq.c',
    'adapters/drivers/fdt/dtb.c',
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
subdir('services/initd')

usb_bundle_inputs = usb_service ? [app_target_by_name['usbcheck']] : []
usb_bundle_args = usb_service ? ['--artifact', 'usbcheck', 'executable', 'required,recovery', '@INPUT19@'] : []

boot_bundle_fixture = custom_target(
    'item-b-boot-bundle-fixture',
    input: [initd_app, initd_manifest,
            app_target_by_name['authd'], app_target_by_name['compositord'],
            app_target_by_name['blockd'],
            app_target_by_name['test_block_service'],
            app_target_by_name['fsd'], app_target_by_name['vfsd'],
            app_target_by_name['test_vfs_service'],
            app_target_by_name['test_vm_failures'],
            app_target_by_name['named'], app_target_by_name['provisiond'],
            app_target_by_name['rescue'], app_target_by_name['shell'],
            app_target_by_name['sessiond'], app_target_by_name['tcpipd'],
            app_target_by_name['netd'], app_target_by_name['ttyd'],
            app_target_by_name['terminal']] + usb_bundle_inputs,
    output: 'item-b-boot-bundle.bin',
    command: [
        python,
        files('tools/mkbootbundle.py'),
        '--output', '@OUTPUT@',
        '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
        '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
        '--artifact', 'authd', 'executable', 'required,recovery', '@INPUT2@',
        '--artifact', 'compositord', 'executable', 'required,recovery', '@INPUT3@',
        '--artifact', 'blockd', 'executable', 'required,recovery', '@INPUT4@',
        '--artifact', 'test_block_service', 'executable', 'required,recovery', '@INPUT5@',
        '--artifact', 'fsd', 'executable', 'required,recovery', '@INPUT6@',
        '--artifact', 'vfsd', 'executable', 'required,recovery', '@INPUT7@',
        '--artifact', 'test_vfs_service', 'executable', 'required,recovery', '@INPUT8@',
        '--artifact', 'test_vm_failures', 'executable', 'required,recovery', '@INPUT9@',
        '--artifact', 'named', 'executable', 'required,recovery', '@INPUT10@',
        '--artifact', 'provisiond', 'executable', 'required,recovery', '@INPUT11@',
        '--artifact', 'rescue', 'executable', 'recovery', '@INPUT12@',
        '--artifact', 'shell', 'executable', 'required,recovery', '@INPUT13@',
        '--artifact', 'sessiond', 'executable', 'required,recovery', '@INPUT14@',
        '--artifact', 'tcpipd', 'executable', 'required,recovery', '@INPUT15@',
        '--artifact', 'netd', 'executable', 'required,recovery', '@INPUT16@',
        '--artifact', 'ttyd', 'executable', 'required,recovery', '@INPUT17@',
        '--artifact', 'terminal', 'executable', 'required,recovery', '@INPUT18@',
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
    input: [initd_app, initd_manifest],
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
    'core/mmu.c',
    'core/boot/kmain.c',
    'core/boot/smp.c',
    'core/boot/init_spawn.c',
    'core/proc/image.c',
    'core/proc/construct.c',
    'core/cap/global.c',
    'core/cap/rights.c',
    'core/cap/table.c',
    'core/cap/transfer.c',
    'core/cap/lifecycle.c',
)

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
    link_depends: files('linker.ld'),
    install: false,
)

if boot_profile == 'kernel-probe' or silt_minimal or usb_service
    kernel_objcopy = find_program('aarch64-none-elf-objcopy')
    kernel_image = custom_target('kernel-probe-image', input: kernel, output: 'neva-Image',
        command: [kernel_objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'], build_by_default: true)
endif

debug_kernel = executable(
    'neva-debug',
    kernel_sources,
    name_prefix: '',
    name_suffix: 'elf',
    include_directories: kernel_include_dirs,
    c_args: kernel_base_c_args + kernel_platform_c_args + ['-DLOG_LEVEL=0'],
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
        '--extra-app', 'initd', initd_app,
        '--init-manifest', initd_manifest,
        '--populate', source_root / 'tools/tcc_test',
    ],
    depends: app_targets + tcc_runtime_targets + [initd_app, initd_manifest],
    build_by_default: not silt_minimal,
)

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

if qemu.found()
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
        'Kernel': kernel.full_path(),
        'Init service': initd_app.full_path(),
        'Userspace applications': app_names.length(),
        'QEMU run targets': qemu.found(),
    },
    section: 'Neva build',
)
