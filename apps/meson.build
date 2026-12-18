if host_machine.cpu_family() == 'mips'
    app_c_args = [
        '--target=mipsel-none-elf',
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
        '-std=c2x',
        '-ffile-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + source_root + '=.',
        '-fdebug-prefix-map=' + build_root + '=build',
        '-I' + source_root / 'apps',
        '-I' + source_root / 'ports',
    ]
    app_asm_args = [
        '--target=mipsel-none-elf',
        '-march=mips32',
        '-mabi=32',
        '-msoft-float',
        '-mno-abicalls',
        '-G', '0',
        '-ffreestanding',
    ]
    app_link_args = [
        '-m', 'elf32ltsmip',
        '--hash-style=sysv',
        '-z', 'max-page-size=4096',
        '-T', source_root / 'apps/user_mips32.ld',
        '-nostdlib',
        '-static',
    ]
    app_crt0_src = 'crt0_mips32.S'
else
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
        '-I' + source_root / 'ports',
    ]
    app_asm_args = ['-march=armv8-a', '-ffreestanding']
    app_link_args = [
        '-z', 'max-page-size=4096',
        '-T', source_root / 'apps/user.ld',
        '-nostdlib',
        '-static',
    ]
    app_crt0_src = 'crt0.S'
endif
app_c_args += ['-DNEVA_SILT_RAM=' + (silt_ram ? '1' : '0'),
               '-DNEVA_USB_SERVICE=' + (usb_service ? '1' : '0')]
app_c_args += ['-DNEVA_SILT_SD=' + (silt_sd ? '1' : '0'),
               '-DNEVA_SILT_MINIMAL=' + (silt_minimal ? '1' : '0')]

if host_machine.cpu_family() == 'mips'
    app_names = [
        'neva_init_stub',
    ]
else
    app_names = [
        'neva_init_stub',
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
        'nettest2',
        'test_block_service',
        'test_vfs_service',
        'usbcheck',
    ]
endif

# Custom compile/link targets keep the freestanding ELF layout identical to the
# former direct-ld build. Meson's normal executable rule deliberately places a
# target's object files before dependency objects, which changes userspace load
# addresses and exposed an address-sensitive fork regression.
crt0_object = custom_target(
    'user-crt0',
    input: app_crt0_src,
    output: 'crt0.o',
    command: [cross_cc] + app_asm_args + ['-c', '@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)

libneva_shards = [
    'string',
    'format',
    'tty',
    'console',
    'exec_vmo',
    'benchmark',
    'stack_chk',
    'crypto',
]

libneva_arch_map = {
    'aarch64': 'arm64',
    'mips': 'mips32',
}
if not libneva_arch_map.has_key(host_machine.cpu_family())
    error('Unsupported userspace architecture: ' + host_machine.cpu_family())
endif
libneva_arch = libneva_arch_map[host_machine.cpu_family()]

libneva_arch_units = [
    'user_syscall',
    'user_primitives',
]
if host_machine.cpu_family() == 'mips'
    libneva_arch_units += ['rt_div64']
endif

libneva_pic_flag = host_machine.cpu_family() == 'mips' ? [] : ['-fPIC']

libneva_objects = []
libneva_pic_objects = []
foreach unit : libneva_arch_units
    src = '../adapters/arch/' + libneva_arch + '/' + unit + '.c'
    libneva_objects += [custom_target(
        'libneva-arch-' + unit + '-object',
        input: src,
        output: 'libneva_arch_' + unit + '.o',
        depfile: 'libneva_arch_' + unit + '.o.d',
        command: [
            cross_cc,
        ] + app_c_args + [
            '-fno-stack-protector',
            '-Wextra', '-Wpedantic', '-Werror',
            '-ffunction-sections', '-fdata-sections',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )]
    libneva_pic_objects += [custom_target(
        'libneva-arch-' + unit + '-pic-object',
        input: src,
        output: 'libneva_arch_' + unit + '_pic.o',
        depfile: 'libneva_arch_' + unit + '_pic.o.d',
        command: [
            cross_cc,
        ] + app_c_args + [
            '-fno-stack-protector',
            '-Wextra', '-Wpedantic', '-Werror',
        ] + libneva_pic_flag + [
            '-ffunction-sections', '-fdata-sections',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
        build_by_default: true,
    )]
endforeach

foreach shard : libneva_shards
    libneva_objects += [custom_target(
        'libneva-' + shard + '-object',
        input: 'libc/' + shard + '.c',
        output: 'libneva_' + shard + '.o',
        depfile: 'libneva_' + shard + '.o.d',
        command: [
            cross_cc,
        ] + app_c_args + [
            '-Wextra', '-Wpedantic', '-Werror',
            '-ffunction-sections', '-fdata-sections',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )]
    libneva_pic_objects += [custom_target(
        'libneva-' + shard + '-pic-object',
        input: 'libc/' + shard + '.c',
        output: 'libneva_' + shard + '_pic.o',
        depfile: 'libneva_' + shard + '_pic.o.d',
        command: [
            cross_cc,
        ] + app_c_args + [
            '-Wextra', '-Wpedantic', '-Werror',
        ] + libneva_pic_flag + [
            '-ffunction-sections', '-fdata-sections',
            '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
            '-c', '@INPUT@', '-o', '@OUTPUT@',
        ],
    )]
endforeach

libneva_runtime = custom_target(
    'neva-runtime',
    input: libneva_objects,
    output: 'libneva.a',
    command: [
        'sh', '-c',
        'ar="$1"; out="$2"; shift 2; rm -f "$out" && exec "$ar" rcsD "$out" "$@"',
        '_', cross_ar, '@OUTPUT@', '@INPUT@',
    ],
    build_by_default: true,
)

libneva_pic_runtime = custom_target(
    'neva-pic-runtime',
    input: libneva_pic_objects,
    output: 'libneva_pic.a',
    command: [
        'sh', '-c',
        'ar="$1"; out="$2"; shift 2; rm -f "$out" && exec "$ar" rcsD "$out" "$@"',
        '_', cross_ar, '@OUTPUT@', '@INPUT@',
    ],
    build_by_default: true,
)

app_targets = []
app_target_by_name = {}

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
    app_inputs = [crt0_object] + libneva_objects + [app_object]
    if app_name == 'usbcheck'
        app_inputs += [usb_descriptor_object, usb_keyboard_object]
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
