host_test_args = [
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
]
host_include_dirs = include_directories('../../ports', '../../core')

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
    install: false,
)
test('user-access', user_access_test, suite: 'host')

thread_dependency = dependency('threads', native: true)
handle_test = executable(
    'handle_test',
    files(
        '../../core/handle.c',
        '../../core/spinlock.c',
        'handle_test.c',
    ),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    dependencies: thread_dependency,
    install: false,
)
test('handles', handle_test, suite: 'host')

elf_test = executable(
    'elf_test',
    files('../../core/elf.c', 'elf_test.c'),
    native: true,
    c_args: host_test_args + ['-DNEVA_HOST_TEST'],
    include_directories: host_include_dirs,
    install: false,
)
test('elf', elf_test, suite: 'host')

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
    dependencies: thread_dependency,
    install: false,
)
test('memory', memory_test, suite: 'host')
