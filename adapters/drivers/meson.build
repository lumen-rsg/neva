driver_c_args = app_c_args + [
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-I' + source_root / 'adapters/drivers/common',
]

if host_machine.cpu_family() != 'mips'
net_port_object = custom_target(
    'drv-common-net-port-object',
    input: 'common/net_port/net_port.c',
    output: 'drv_common_net_port.o',
    depfile: 'drv_common_net_port.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)
endif

block_port_object = custom_target(
    'drv-common-block-port-object',
    input: 'common/block_port/block_port.c',
    output: 'drv_common_block_port.o',
    depfile: 'drv_common_block_port.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

if host_machine.cpu_family() != 'mips'
virtio_net_object = custom_target(
    'drv-virtio-net-object',
    input: 'net/virtio_net/virtio_net.c',
    output: 'drv_virtio_net.o',
    depfile: 'drv_virtio_net.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_net_elf = custom_target(
    'drv-virtio-net',
    input: [crt0_object, virtio_net_object, net_port_object, libneva_runtime],
    output: 'drv-virtio-net.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)
endif

if host_machine.cpu_family() != 'mips'
virtio_blk_object = custom_target(
    'drv-virtio-blk-object',
    input: 'block/virtio_blk/virtio_blk.c',
    output: 'drv_virtio_blk.o',
    depfile: 'drv_virtio_blk.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_blk_elf = custom_target(
    'drv-virtio-blk',
    input: [crt0_object, virtio_blk_object, block_port_object, libneva_runtime],
    output: 'drv-virtio-blk.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)
endif

ram_blk_core_object = custom_target(
    'drv-ram-blk-core-object',
    input: 'block/ram_blk/ram_blk_core.c',
    output: 'drv_ram_blk_core.o',
    depfile: 'drv_ram_blk_core.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

ram_blk_main_object = custom_target(
    'drv-ram-blk-main-object',
    input: 'block/ram_blk/main.c',
    output: 'drv_ram_blk_main.o',
    depfile: 'drv_ram_blk_main.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-I' + source_root / 'adapters/drivers/block/ram_blk',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

ram_blk_elf = custom_target(
    'drv-ram-blk',
    input: [
        crt0_object,
        ram_blk_main_object,
        ram_blk_core_object,
        block_port_object,
        libneva_runtime,
    ],
    output: 'drv-ram-blk.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)

if host_machine.cpu_family() != 'mips'
virtio_gpu_object = custom_target(
    'drv-virtio-gpu-object',
    input: 'display/virtio_gpu/virtio_gpu.c',
    output: 'drv_virtio_gpu.o',
    depfile: 'drv_virtio_gpu.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-I' + source_root / 'adapters/drivers/display/virtio_gpu',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_gpu_3d_object = custom_target(
    'drv-virtio-gpu-3d-object',
    input: 'display/virtio_gpu/virtio_gpu_3d.c',
    output: 'drv_virtio_gpu_3d.o',
    depfile: 'drv_virtio_gpu_3d.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-I' + source_root / 'adapters/drivers/display/virtio_gpu',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_gpu_elf = custom_target(
    'drv-virtio-gpu',
    input: [crt0_object, virtio_gpu_object, virtio_gpu_3d_object, libneva_runtime],
    output: 'drv-virtio-gpu.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)

virtio_input_object = custom_target(
    'drv-virtio-input-object',
    input: 'input/virtio_input/virtio_input.c',
    output: 'drv_virtio_input.o',
    depfile: 'drv_virtio_input.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_input_elf = custom_target(
    'drv-virtio-input',
    input: [crt0_object, virtio_input_object, libneva_runtime],
    output: 'drv-virtio-input.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)

virtio_snd_object = custom_target(
    'drv-virtio-snd-object',
    input: 'audio/virtio_snd/virtio_snd.c',
    output: 'drv_virtio_snd.o',
    depfile: 'drv_virtio_snd.o.d',
    command: [
        cross_cc,
    ] + driver_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
)

virtio_snd_elf = custom_target(
    'drv-virtio-snd',
    input: [crt0_object, virtio_snd_object, libneva_runtime],
    output: 'drv-virtio-snd.elf',
    command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
    build_by_default: true,
)
endif

neva_driver_targets = {
    'devd': custom_target(
        'devd',
        input: [
            crt0_object,
            custom_target(
                'devd-main-object',
                input: 'devd/main.c',
                output: 'devd_main.o',
                depfile: 'devd_main.o.d',
                command: [
                    cross_cc,
                ] + driver_c_args + [
                    '-I' + source_root / 'adapters/drivers/devd',
                    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
                    '-c', '@INPUT@', '-o', '@OUTPUT@',
                ],
            ),
            custom_target(
                'devd-core-object',
                input: 'devd/devd_core.c',
                output: 'devd_core.o',
                depfile: 'devd_core.o.d',
                command: [
                    cross_cc,
                ] + driver_c_args + [
                    '-I' + source_root / 'adapters/drivers/devd',
                    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
                    '-c', '@INPUT@', '-o', '@OUTPUT@',
                ],
            ),
            libneva_runtime,
        ],
        output: 'devd.elf',
        command: [cross_ld] + app_link_args + ['@INPUT@', '-o', '@OUTPUT@'],
        build_by_default: true,
    ),
    'ram-blk': ram_blk_elf,
}
if host_machine.cpu_family() != 'mips'
    neva_driver_targets += {
        'virtio-net': virtio_net_elf,
        'virtio-blk': virtio_blk_elf,
        'virtio-gpu': virtio_gpu_elf,
        'virtio-input': virtio_input_elf,
        'virtio-snd': virtio_snd_elf,
    }
endif
