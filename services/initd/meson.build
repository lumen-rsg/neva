initd_include_dirs = [
    include_directories('include'),
    include_directories('../../ports'),
]
initd_native_args = [
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
]

initd_unit_sources = files(
    'units/auth.endpoint.unit',
    'units/auth.service.unit',
    'units/blockd.service.unit',
    'units/block-client.service.unit',
    'units/compositor.endpoint.unit',
    'units/compositor.service.unit',
    'units/default.target.unit',
    'units/ext4fs.service.unit',
    'units/fat32fs.service.unit',
    'units/named.service.unit',
    'units/netd.service.unit',
    'units/nevfsfs.service.unit',
    'units/provision.service.unit',
    'units/root.mount.unit',
    'units/shell.service.unit',
    'units/tcpip.endpoint.unit',
    'units/tcpip.service.unit',
    'units/terminal.service.unit',
    'units/tty.endpoint.unit',
    'units/ttyd.service.unit',
    'units/vfs-client.service.unit',
    'units/vfsd.service.unit',
    'units/vm-failure.service.unit',
)
initd_test_unit_sources = initd_unit_sources
if silt_minimal
    initd_unit_sources = files(
        'units/auth.endpoint.unit', 'units/auth.service.unit',
        'units/netd.service.unit', 'units/nevfsfs.service.unit',
        'units/provision.service.unit', 'units/root.mount.unit',
        'units/tcpip.endpoint.unit', 'units/tcpip.service.unit',
        'units/tty.endpoint.unit', 'units/ttyd.service.unit',
        'units-silt-ram/default.target.unit',
        'units-silt-ram/vfsd.service.unit', 'units-silt-ram/named.service.unit',
        'units-silt-ram/sshd.service.unit',
        'units-silt-ram/shell.service.unit',
    )
    initd_unit_sources += silt_sd ? files('units-silt-sd/blockd.service.unit') : files('units-silt-ram/blockd.service.unit')
endif
if usb_service
    initd_unit_sources = files('units-usb/default.target.unit', 'units-usb/usbcheck.service.unit')
endif
initd_unitc = files('tools/unitc.py')
initd_manifest = custom_target(
    'initd.manifest',
    input: initd_unit_sources,
    output: 'initd.manifest',
    command: [python, initd_unitc, '--output', '@OUTPUT@', '@INPUT@'],
    build_by_default: true,
)

initd_test_manifest = initd_manifest
if silt_minimal or usb_service
    initd_test_manifest = custom_target('initd-test.manifest',
        input: initd_test_unit_sources, output: 'initd-test.manifest',
        command: [python, initd_unitc, '--output', '@OUTPUT@', '@INPUT@'],
    )
endif

initd_core_source_names = ['manifest', 'transaction', 'supervisor']
initd_core_sources = files(
    'src/manifest.c',
    'src/transaction.c',
    'src/supervisor.c',
)

initd_cross_args = app_c_args + [
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-I' + source_root / 'services/initd/include',
]
initd_core_objects = []
foreach source_name : initd_core_source_names
    output_name = 'initd_' + source_name + '.o'
    core_object = custom_target(
        'initd-' + source_name + '-object',
        input: 'src/' + source_name + '.c',
        output: output_name,
        depfile: output_name + '.d',
        command: [
            cross_cc,
        ] + initd_cross_args + [
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )
    initd_core_objects += [core_object]
endforeach

initd_app_objects = []
foreach source_name : ['capability_backend', 'main']
    output_name = 'initd_' + source_name + '.o'
    app_object = custom_target(
        'initd-' + source_name + '-object',
        input: 'app/' + source_name + '.c',
        output: output_name,
        depfile: output_name + '.d',
        command: [
            cross_cc,
        ] + initd_cross_args + [
            '-I' + source_root / 'services/initd/app',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )
    initd_app_objects += [app_object]
endforeach

initd_app = custom_target(
    'initd-app',
    input: [crt0_object, libneva_object] + initd_core_objects + initd_app_objects,
    output: 'initd.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)

initd_core_test = executable(
    'initd_core_test',
    initd_core_sources + files('tests/initd_core_test.c'),
    native: true,
    c_args: initd_native_args,
    include_directories: initd_include_dirs,
    install: false,
)
test(
    'initd-core',
    initd_core_test,
    args: [initd_test_manifest],
    suite: ['host', 'initd'],
)
test(
    'initd-unitc',
    python,
    args: [files('tests/test_unitc.py'), initd_unitc,
           source_root / 'services/initd/units'],
    suite: ['host', 'initd'],
)
