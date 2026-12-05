app_c_args = [
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-O2',
    '-Wall',
    '-std=c2x',
    '-fstack-protector-strong',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + build_root + '=build',
    '-I' + source_root / 'apps',
    '-I' + source_root / 'apps/libsilt',
    '-I' + source_root / 'ports',
    '-I' + source_root / 'services/initd/include',
]
app_c_args += ['-DNEVA_SILT_RAM=' + (silt_ram ? '1' : '0'),
               '-DNEVA_USB_SERVICE=' + (usb_service ? '1' : '0')]
app_c_args += ['-DNEVA_SILT_SD=' + (silt_sd ? '1' : '0'),
               '-DNEVA_SILT_MINIMAL=' + (silt_minimal ? '1' : '0')]
app_asm_args = ['-march=armv8-a', '-ffreestanding']
app_link_args = [
    '-z', 'max-page-size=4096',
    '-T', source_root / 'apps/user.ld',
    '-nostdlib',
    '-static',
]

if silt_ram and get_option('silt_rootfs') != ''
    ram_image_object = custom_target('silt-ram-image-object',
        input: get_option('silt_rootfs'), output: 'silt_ram_image.o',
        command: [python, files('../tools/embed_ram_image.py'), cross_cc,
                  '@INPUT@', '@OUTPUT@'],
    )
endif

app_names = [
    'sysinfo',
    'named',
    'init',
    'ps',
    'meminfo',
    'echo',
    'cp',
    'rm',
    'test',
    'test_fault',
    'test_vm_faults',
    'test_vm_failures',
    'test_signal',
    'test_sigsegv',
    'test_sigkill',
    'test_sleep',
    'test_user_access',
    'test_console_rights',
    'test_handle_close',
    'test_page_ownership',
    'test_shm_allocator',
    'test_spawn_rollback',
    'test_lifecycle_stress',
    'test_authority',
    'authority_peer',
    'ipc_parent',
    'ipc_child',
    'test_isolation',
    'test_asid_isolation',
    'test_mmap',
    'test_munmap',
    'test_mprotect',
    'test_sbrk',
    'test_demand_paging',
    'test_cow_fork',
    'test_events_wait',
    'test_service_abi',
    'test_b1_server',
    'test_b3_catalog',
    'test_item_b_baseline',
    'item_b_baseline_peer',
    'test_fork',
    'test_exec',
    'test_cloexec_helper',
    'ipc_buf_parent',
    'ipc_buf_child',
    'async_server',
    'async_client',
    'revoke_test',
    'nettest',
    'tcpipd',
    'netd',
    'blockd',
    'usbcheck',
    'fsd',
    'test_block_service',
    'vfsd',
    'test_vfs_service',
    'nettest2',
    'kmsg',
    'shell',
    'login',
    'sessiond',
    'ttyd',
    'authd',
    'provisiond',
    'rescue',
    'passwd',
    'su',
    'id',
    'whoami',
    'adduser',
    'uname',
    'sleep',
    'mv',
    'touch',
    'hostname',
    'ln',
    'true',
    'false',
    'fastfetch',
    'wc',
    'head',
    'grep',
    'sort',
    'yes',
    'rev',
    'vi',
    'test_silt',
    'tcc',
    'compositord',
    'guitest',
    'terminal',
    'wm',
]

# Custom compile/link targets keep the freestanding ELF layout identical to the
# former direct-ld build. Meson's normal executable rule deliberately places a
# target's object files before dependency objects, which changes userspace load
# addresses and exposed an address-sensitive fork regression.
crt0_object = custom_target(
    'user-crt0',
    input: 'crt0.S',
    output: 'crt0.o',
    command: [cross_cc] + app_asm_args + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
)

libneva_object = custom_target(
    'libneva-object',
    input: 'libneva.c',
    output: 'libneva.o',
    depfile: 'libneva.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-ffunction-sections', '-fdata-sections',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

libsilt_objects = []
libsilt_process_object = []
foreach source_name : ['heap', 'string', 'stdio', 'stdlib', 'ctype', 'process']
    libsilt_object = custom_target(
        'libsilt-' + source_name + '-object',
        input: 'libsilt/' + source_name + '.c',
        output: 'libsilt_' + source_name + '.o',
        depfile: 'libsilt_' + source_name + '.o.d',
        command: [
            cross_cc,
        ] + app_c_args + [
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )
    libsilt_objects += [libsilt_object]
    if source_name == 'process'
        libsilt_process_object = libsilt_object
    endif
endforeach
libsilt_setjmp_object = custom_target(
    'libsilt-setjmp-object',
    input: 'libsilt/setjmp.S',
    output: 'libsilt_setjmp.o',
    command: [cross_cc] + app_asm_args + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
)
libsilt_objects += [libsilt_setjmp_object]

net_packet_object = custom_target(
    'net-packet-object',
    input: 'net_packet.c',
    output: 'net_packet.o',
    depfile: 'net_packet.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

compositor_devices_object = custom_target(
    'compositor-devices-object',
    input: 'compositor_devices.c',
    output: 'compositor_devices.o',
    depfile: 'compositor_devices.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

vfsd_manifest_object = custom_target(
    'vfsd-manifest-object',
    input: '../services/initd/src/manifest.c',
    output: 'vfsd_manifest.o',
    depfile: 'vfsd_manifest.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-I' + source_root / 'services/initd/include',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

fsd_tree_object = custom_target('fsd-tree-object',
    input: 'fsd_tree.c', output: 'fsd_tree.o', depfile: 'fsd_tree.o.d',
    command: [cross_cc] + app_c_args + ['-Wextra', '-Wpedantic', '-Werror',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@', '-c', '@INPUT@', '-o', '@OUTPUT@'],
)

app_targets = []
app_target_by_name = {}
if silt_sd
    dw_sd_object = custom_target('dw-sd-object',
        input: 'dw_sd.c', output: 'dw_sd.o', depfile: 'dw_sd.o.d',
        command: [cross_cc] + app_c_args + ['-Wextra', '-Wpedantic', '-Werror',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@'],
    )
endif

usb_descriptor_object = custom_target('usb-descriptor-app-object',
    input: '../core/usb_descriptor.c', output: 'usb_descriptor.o', depfile: 'usb_descriptor.o.d',
    command: [cross_cc] + app_c_args + ['-Wextra', '-Wpedantic', '-Werror',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@', '-c', '@INPUT@', '-o', '@OUTPUT@'],
)

usb_keyboard_object = custom_target('usb-keyboard-app-object',
    input: '../core/usb_keyboard.c', output: 'usb_keyboard.o', depfile: 'usb_keyboard.o.d',
    command: [cross_cc] + app_c_args + ['-Wextra', '-Wpedantic', '-Werror',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@', '-c', '@INPUT@', '-o', '@OUTPUT@'],
)

foreach app_name : app_names
    if app_name == 'test_silt' or app_name == 'tcc'
        continue
    endif
    extra_warnings = []
    if app_name == 'usbcheck'
        extra_warnings = ['-Wextra', '-Wpedantic', '-Werror',
            '-DNEVA_USB_HID_TEST=' + (usb_hid_test ? '1' : '0')]
    endif
    app_object = custom_target(
        app_name + '-object',
        input: app_name + '.c',
        output: app_name + '.o',
        depfile: app_name + '.o.d',
        command: [
            cross_cc,
        ] + app_c_args + extra_warnings + [
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )
    target_id = app_name == 'test' ? 'neva-test-app' : app_name + '-app'
    app_inputs = [crt0_object, libneva_object, app_object]
    if app_name == 'usbcheck'
        app_inputs += [usb_descriptor_object, usb_keyboard_object]
    endif
    if app_name == 'fsd'
        app_inputs += [fsd_tree_object]
    endif
    if app_name == 'blockd' and silt_ram and get_option('silt_rootfs') != ''
        app_inputs += [ram_image_object]
    endif
    if app_name == 'blockd' and silt_sd
        app_inputs += [dw_sd_object]
    endif
    if app_name == 'shell'
        app_inputs += [libsilt_process_object]
    endif
    if app_name == 'tcpipd'
        app_inputs += [net_packet_object]
    endif
    if app_name == 'compositord'
        app_inputs += [compositor_devices_object]
    endif
    if app_name == 'vfsd'
        app_inputs += [vfsd_manifest_object]
    endif
    app_target = custom_target(
        target_id,
        input: app_inputs,
        output: app_name + '.elf',
        command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    )
    app_targets += [app_target]
    app_target_by_name += {app_name: app_target}
endforeach

test_silt_object = custom_target(
    'test-silt-object',
    input: 'test_silt.c',
    output: 'test_silt.o',
    depfile: 'test_silt.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)
test_silt_app = custom_target(
    'test-silt-app',
    input: [crt0_object, libneva_object] + libsilt_objects + [test_silt_object],
    output: 'test_silt.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
)
app_targets += [test_silt_app]
app_target_by_name += {'test_silt': test_silt_app}

tcc_c_args = [
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-O2',
    '-std=c2x',
    '-fstack-protector-strong',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + build_root + '=build',
    '-DTCC_TARGET_ARM64',
    '-DCONFIG_TCC_STATIC',
    '-DCONFIG_TCC_BACKTRACE=0',
    '-DCONFIG_TCC_BCHECK=0',
    '-DCONFIG_TCC_ASM=0',
    '-DCONFIG_TCC_SEMLOCK=0',
    '-DONE_SOURCE=1',
    '-I' + source_root / 'apps',
    '-I' + source_root / 'apps/libsilt',
    '-I' + source_root / 'apps/tcc',
    '-I' + source_root / 'ports',
    '-I' + source_root / 'ports/tcc',
    '-isystem', source_root / 'ports/tcc/silt-includes',
    '-include', source_root / 'apps/tcc/tcc_config.h',
    '-Wno-all',
    '-Wno-extra',
    '-Wno-pedantic',
    '-Wno-implicit-function-declaration',
]

tcc_adapter_object = custom_target(
    'tcc-adapter-object',
    input: 'tcc/tcc_adapter.c',
    output: 'tcc_adapter.o',
    depfile: 'tcc_adapter.o.d',
    command: [
        cross_cc,
    ] + tcc_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)
tcc_core_object = custom_target(
    'tcc-core-object',
    input: '../ports/tcc/tcc.c',
    output: 'tcc.o',
    depfile: 'tcc.o.d',
    command: [
        cross_cc,
    ] + tcc_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)
libgcc = meson.get_external_property('libgcc')
tcc_app = custom_target(
    'tcc-app',
    input: [
        crt0_object,
        libneva_object,
    ] + libsilt_objects + [
        tcc_adapter_object,
        tcc_core_object,
    ],
    output: 'tcc.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', libgcc, '-o', '@OUTPUT@'],
)
app_targets += [tcc_app]
app_target_by_name += {'tcc': tcc_app}

silt_crti = custom_target(
    'silt-crti',
    input: 'tcc/silt_crtn.S',
    output: 'silt_crti.o',
    command: [cross_cc] + app_asm_args + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
)
silt_crtn = custom_target(
    'silt-crtn',
    input: 'tcc/silt_crtn.S',
    output: 'silt_crtn.o',
    command: [cross_cc] + app_asm_args + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
)
silt_libtcc1_object = custom_target(
    'silt-libtcc1-object',
    input: 'tcc/silt_libtcc1.c',
    output: 'silt_libtcc1.o',
    depfile: 'silt_libtcc1.o.d',
    command: [
        cross_cc,
    ] + app_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

libtcc1_runtime = custom_target(
    'tcc1-runtime',
    input: silt_libtcc1_object,
    output: 'libtcc1.a',
    command: [cross_ar, 'rcsD', '@OUTPUT@', '@INPUT@'],
)
libsilt_runtime = custom_target(
    'silt-runtime',
    input: libsilt_objects,
    output: 'libsilt.a',
    command: [cross_ar, 'rcsD', '@OUTPUT@', '@INPUT@'],
)
libneva_runtime = custom_target(
    'neva-runtime',
    input: libneva_object,
    output: 'libneva.a',
    command: [cross_ar, 'rcsD', '@OUTPUT@', '@INPUT@'],
)
libc_runtime = custom_target(
    'libc-runtime',
    input: libsilt_objects + [libneva_object],
    output: 'libc.a',
    command: [cross_ar, 'rcsD', '@OUTPUT@', '@INPUT@'],
)

tcc_runtime_targets = [
    crt0_object,
    silt_crti,
    silt_crtn,
    libtcc1_runtime,
    libneva_runtime,
    libsilt_runtime,
    libc_runtime,
]
