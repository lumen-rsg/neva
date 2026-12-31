host_test_args = [
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-DNEVA_ARCH_ARM64',
]
host_include_dirs = include_directories('../../ports', '../../core')
usb_descriptor_test = executable(
    'usb_descriptor_test', files('../../core/usb_descriptor.c', 'usb_descriptor_test.c'),
    native: true, c_args: host_test_args + ['-UNDEBUG'],
    include_directories: host_include_dirs, install: false,
)
test('usb-descriptor', usb_descriptor_test, suite: 'host')
usb_keyboard_test = executable('usb_keyboard_test',
    files('../../core/usb_keyboard.c', '../../core/usb_descriptor.c', 'usb_keyboard_test.c'),
    native: true, include_directories: host_include_dirs, c_args: host_test_args + ['-UNDEBUG'])
test('usb-keyboard', usb_keyboard_test, suite: 'host')
thread_dependency = dependency('threads', native: true)
usb_transport_test = executable(
    'usb_transport_test', files('../../core/usb_transport.c', '../../core/spinlock.c', 'usb_transport_test.c'),
    native: true, c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs, dependencies: thread_dependency, install: false,
)
test('usb-transport', usb_transport_test, suite: 'host')
cap_host_sources = files(
    '../../core/cap/global.c',
    '../../core/cap/rights.c',
    '../../core/cap/table.c',
    '../../core/cap/transfer.c',
    '../../core/cap/lifecycle.c',
)
vm_host_sources = files(
    '../../core/vm/pool.c',
    '../../core/vm/backing.c',
    '../../core/vm/lifetime.c',
    '../../core/vm/layout.c',
    '../../core/vm/area_map.c',
    '../../core/vm/protect.c',
    '../../core/vm/retained.c',
)
elf_host_sources = files(
    '../../core/elf/validate.c',
    '../../core/elf/load_buffer.c',
    '../../core/elf/load_vmo.c',
)
usb_service_test = executable(
    'usb_service_test', files('../../core/usb_service.c', '../../core/usb_transport.c',
                              '../../core/spinlock.c', 'usb_service_test.c') + cap_host_sources,
    native: true, c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs, dependencies: thread_dependency, install: false,
)
test('usb-service', usb_service_test, suite: 'host')

physical_access_native = static_library(
    'physical_access_native', '../../adapters/generic/linear_physical_access.c',
    native: true, include_directories: host_include_dirs,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
)

asid_test = executable(
    'asid_test',
    files('../../core/asid.c', '../../core/spinlock.c', 'asid_test.c'),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('asid-lifetime', asid_test, suite: 'host')

session_transition_test = executable(
    'session_transition_test',
    files('session_transition_test.c'),
    native: true,
    c_args: host_test_args + ['-UNDEBUG', '-ffunction-sections', '-fdata-sections'],
    link_args: ['-Wl,--gc-sections'],
    include_directories: host_include_dirs,
    install: false,
)
test('session-transition', session_transition_test, suite: 'host')

process_exit_notification_test = executable(
    'process_exit_notification_test',
    files('process_exit_notification_test.c'),
    native: true,
    c_args: host_test_args + ['-UNDEBUG', '-ffunction-sections', '-fdata-sections'],
    link_args: ['-Wl,--gc-sections'],
    include_directories: host_include_dirs,
    install: false,
)
test('process-exit-notification', process_exit_notification_test, suite: 'host')

item_c_abi_test = executable(
    'item_c_abi_test',
    files('item_c_abi_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('item-c-abi', item_c_abi_test, suite: 'host')

item_b_abi_test = executable(
    'item_b_abi_test',
    files('item_b_abi_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('item-b-abi', item_b_abi_test, suite: 'host')

logical_device_test = executable(
    'logical_device_test',
    files('logical_device_test.c'),
    native: true,
    c_args: host_test_args + ['-UNDEBUG'],
    include_directories: host_include_dirs,
    install: false,
)
test('logical-device', logical_device_test, suite: 'host')

driver_host_include_dirs = [
    host_include_dirs,
    include_directories(
        '../../adapters/drivers/common',
        '../../adapters/drivers/block/ram_blk',
    ),
]

net_port_test = executable(
    'net_port_test',
    files(
        '../../adapters/drivers/common/net_port/net_port.c',
        'net_port_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: driver_host_include_dirs,
    install: false,
)
test('net-port', net_port_test, suite: 'host')

block_port_test = executable(
    'block_port_test',
    files(
        '../../adapters/drivers/common/block_port/block_port.c',
        '../../adapters/drivers/block/ram_blk/ram_blk_core.c',
        'block_port_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: driver_host_include_dirs,
    install: false,
)
test('block-port', block_port_test, suite: 'host')

devd_test = executable(
    'devd_test',
    files(
        '../../adapters/drivers/devd/devd_core.c',
        'devd_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: [
        host_include_dirs,
        include_directories('../../adapters/drivers/devd'),
    ],
    install: false,
)
test('devd-core', devd_test, suite: 'host')

dw_sd_test = executable(
    'dw_sd_test',
    files(
        '../../adapters/drivers/block/dw_sd/dw_sd.c',
        'dw_sd_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-UNDEBUG'],
    include_directories: include_directories('../../adapters/drivers/block/dw_sd'),
    install: false,
)
test('dw-sd-protocol', dw_sd_test, suite: 'host')

filesystem_service_format_test = executable(
    'filesystem_service_format_test',
    files(
        '../../core/filesystem_service_format.c',
        'filesystem_service_format_test.c',
    ),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test(
    'filesystem-service-format',
    filesystem_service_format_test,
    suite: 'host',
)

service_format_test = executable(
    'service_format_test',
    files('../../core/service_format.c', 'service_format_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('service-format', service_format_test, suite: 'host')

service_queue_test = executable(
    'service_queue_test',
    files(
        '../../core/service_queue.c',
        'service_queue_test.c',
    ),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('service-queue', service_queue_test, suite: 'host')

boot_bundle_test = executable(
    'boot_bundle_test',
    files(
        '../../core/boot_bundle_format.c',
        '../../adapters/arch/mips32/sha256_stub.c',
        'boot_bundle_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_USB_SERVICE=' + (usb_service ? '1' : '0')],
    include_directories: host_include_dirs,
    install: false,
)
test(
    'boot-bundle',
    boot_bundle_test,
    args: [boot_bundle_fixture, boot_bundle_external_fixture],
    suite: 'host',
)

sha256_dispatch_test = executable(
    'sha256_dispatch_test',
    files('../../core/boot_bundle_format.c', 'sha256_dispatch_test.c'),
    native: true,
    c_args: host_test_args + ['-UNDEBUG'],
    include_directories: host_include_dirs,
    install: false,
)
test('sha256-dispatch', sha256_dispatch_test, suite: 'host')

event_state_test = executable(
    'event_state_test',
    files('../../core/event_state.c', 'event_state_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('event-state', event_state_test, suite: 'host')

pager_dependency_test = executable(
    'pager_dependency_test',
    files(
        '../../core/pager_dependency.c',
        '../../core/spinlock.c',
        'pager_dependency_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('pager-dependency', pager_dependency_test, suite: 'host')

signal_return_test = executable(
    'signal_return_test',
    files('../../core/signal.c', '../../adapters/arch/arm64/trap_frame.c',
          'signal_return_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('signal-return', signal_return_test, suite: 'host')

vm_test = executable(
    'vm_test',
    files(
        '../../core/vm_quota.c',
        '../../core/spinlock.c',
        'vm_test.c',
    ) + vm_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('vm', vm_test, suite: 'host')

vm_quota_test = executable(
    'vm_quota_test',
    files(
        '../../core/vm_quota.c',
        '../../core/spinlock.c',
        'vm_quota_test.c',
    ) + vm_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('vm-quota', vm_quota_test, suite: 'host')

vm_object_test = executable(
    'vm_object_test',
    files(
        '../../core/vm_object.c',
        '../../core/spinlock.c',
        'vm_object_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('vm-object', vm_object_test, suite: 'host')

pager_object_test = executable(
    'pager_object_test',
    files(
        '../../core/pager_object.c',
        '../../core/vm_object.c',
        '../../core/spinlock.c',
        'pager_object_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('pager-object', pager_object_test, suite: 'host')

frame_grant_test = executable(
    'frame_grant_test',
    files(
        '../../core/frame_grant.c',
        '../../core/pager_request.c',
        '../../core/pager_dependency.c',
        '../../core/pager_wait.c',
        '../../core/pager_object.c',
        '../../core/vm_object.c',
        '../../core/vm_object_truncate.c',
        '../../core/vm_quota.c',
        '../../core/spinlock.c',
        'frame_grant_test.c',
    ) + vm_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    dependencies: thread_dependency,
    install: false,
)
test('frame-grant', frame_grant_test, suite: 'host')

user_access_test = executable(
    'user_access_test',
    files(
        '../../core/user_access.c',
        '../../core/block_user_access.c',
        'user_access_test.c',
    ),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    install: false,
)
test('user-access', user_access_test, suite: 'host')

handle_test = executable(
    'handle_test',
    files(
        '../../core/spinlock.c',
        '../../core/vm_object.c',
        'handle_test.c',
    ) + cap_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('handles', handle_test, suite: 'host')

elf_text_only_fixture_object = custom_target(
    'elf-text-only-fixture-object',
    input: 'elf_text_only_fixture.c',
    output: 'elf_text_only_fixture.o',
    depfile: 'elf_text_only_fixture.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-Wextra', '-Wpedantic', '-Werror',
        '-ffunction-sections', '-fdata-sections',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

elf_text_only_gc_fixture = custom_target(
    'elf-text-only-gc-fixture',
    input: [crt0_object, elf_text_only_fixture_object],
    depend_files: files('../../apps/user.ld'),
    output: 'elf_text_only_gc_fixture.elf',
    command: [cross_ld, '-S', '--gc-sections'] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
)

elf_text_only_nogc_fixture = custom_target(
    'elf-text-only-nogc-fixture',
    input: [crt0_object, elf_text_only_fixture_object],
    depend_files: files('../../apps/user.ld'),
    output: 'elf_text_only_nogc_fixture.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
)

elf_test = executable(
    'elf_test',
    files(
        '../../core/vm_quota.c',
        '../../core/spinlock.c',
        'elf_test.c',
    ) + elf_host_sources + vm_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    install: false,
)
test(
    'elf',
    elf_test,
    args: [
        '--expect-two-page-text-only', elf_text_only_gc_fixture,
        '--expect-two-page-text-only', elf_text_only_nogc_fixture,
    ],
    depends: [elf_text_only_gc_fixture, elf_text_only_nogc_fixture],
    suite: 'host',
)

pmm_test = executable(
    'pmm_test',
    files(
        '../../core/pmm.c',
        '../../core/spinlock.c',
        'pmm_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    dependencies: thread_dependency,
    install: false,
)
test('pmm', pmm_test, suite: 'host')

memory_test = executable(
    'memory_test',
    files(
        '../../core/memory.c',
        '../../core/spinlock.c',
        'memory_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    dependencies: thread_dependency,
    install: false,
)
test('memory', memory_test, suite: 'host')

irq_test = executable(
    'irq_test',
    files(
        '../../core/irq.c',
        '../../core/spinlock.c',
        'irq_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('irq', irq_test, suite: 'host')

virtio_mmio_test = executable(
    'virtio_mmio_test',
    files(
        '../../adapters/drivers/virtio/virtio_mmio.c',
        'virtio_mmio_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: [host_include_dirs, include_directories('../../adapters')],
    install: false,
)
test('virtio-mmio', virtio_mmio_test, suite: 'host')

fs_journal_test = executable(
    'fs_journal_test',
    files(
        '../../core/fs_journal.c',
        'fs_journal_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('fs-journal', fs_journal_test, suite: 'host')

timekeeping_test = executable(
    'timekeeping_test',
    files('../../core/timekeeping.c', 'timekeeping_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('timekeeping', timekeeping_test, suite: 'host')

dtb_test = executable(
    'dtb_test',
    files('../../adapters/drivers/fdt/dtb.c', 'dtb_test.c'),
    native: true,
    c_args: host_test_args + ['-DLOG_LEVEL=4'],
    include_directories: host_include_dirs,
    install: false,
)
test('dtb', dtb_test, suite: 'host')

process_authority_test = executable(
    'process_authority_test',
    files('../../core/process_authority.c', 'process_authority_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('process-authority', process_authority_test, suite: 'host')

credential_test = executable(
    'credential_test',
    files('../../core/credential.c', 'credential_test.c'),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('credential', credential_test, suite: 'host')

logging_test = executable(
    'logging_test',
    files(
        '../../core/kmsg.c',
        '../../core/spinlock.c',
        'logging_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('logging', logging_test, suite: 'host')

parser_boundary_test = executable(
    'parser_boundary_test',
    files(
        '../../core/fs_format.c',
        'parser_boundary_test.c',
    ),
    native: true,
    c_args: host_test_args,
    include_directories: host_include_dirs,
    install: false,
)
test('parser-boundaries', parser_boundary_test, suite: 'host')

byte_stream_test = executable(
    'byte_stream_test',
    files('byte_stream_test.c'),
    link_with: physical_access_native,
    native: true,
    c_args: host_test_args + ['-UNDEBUG'],
    include_directories: host_include_dirs,
    install: false,
)
test('byte-stream', byte_stream_test, suite: 'host')

gic_distributor_test = executable(
    'gic_distributor_test',
    files('gic_distributor_test.c'),
    native: true,
    c_args: host_test_args + ['-UNDEBUG'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    dependencies: thread_dependency,
    install: false,
)
test('gic-distributor', gic_distributor_test, suite: 'host')

cow_copyout_test = executable(
    'cow_copyout_test',
    files('cow_copyout_test.c', '../../core/user_access.c',
          '../../core/vm_quota.c', '../../core/spinlock.c') + vm_host_sources,
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG', '-ffunction-sections', '-fdata-sections'],
    link_args: ['-Wl,--gc-sections'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    install: false,
)
test('cow-copyout', cow_copyout_test, suite: 'host')

wave2_abi_test = executable(
    'wave2_abi_test',
    files(
        'wave2_abi_test.c',
        '../../core/shm.c',
        '../../core/service/port.c',
        '../../core/cap/rights.c',
        '../../core/spinlock.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs,
    link_with: physical_access_native,
    install: false,
)
test('wave2-abi', wave2_abi_test, suite: 'host')

smmuv3_test = executable(
    'smmuv3_test',
    files(
        'smmuv3_test.c',
        '../../adapters/arch/arm64/smmuv3.c',
        '../../core/spinlock.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs,
    install: false,
)
test('smmuv3', smmuv3_test, suite: 'host')

waitset_test = executable(
    'waitset_test',
    files(
        'waitset_test.c',
        '../../core/event.c',
        '../../core/event_state.c',
        '../../core/spinlock.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST', '-UNDEBUG'],
    include_directories: host_include_dirs,
    install: false,
)
test('waitset', waitset_test, suite: 'host')
