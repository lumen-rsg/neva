"""Read-only, bounded post-timeout snapshot of a local QEMU guest."""

from pathlib import Path
import subprocess


def snapshot(kernel: Path, port: int, tty_image: Path) -> str:
    script = """
import gdb
tty_pid = None
thread_limit = min(int(gdb.parse_and_eval('thread_count')),
                   int(gdb.parse_and_eval('sizeof(threads) / sizeof(threads[0])')))
for i in range(thread_limit):
    t = gdb.parse_and_eval('threads[%d]' % i)
    if not int(t):
        continue
    print('THREAD slot=%d address=%s' % (i, t))
    for field in ('id', 'parent_pid', 'state', 'running_cpu', 'wait',
                  'ipc_state', 'ipc_peer', 'service_invocation_id',
                  'service_process_group_id', 'address_space'):
        print('  %s=%s' % (field, t[field]))
    for field in ('pending', 'blocked', 'in_signal', 'delivery_epoch'):
        print('  signal.%s=%s' % (field, t['signals'][field]))
    if int(t['kernel_sp']):
        print('  saved_frame=%s' % t['kernel_sp'].cast(gdb.lookup_type('TrapFrame').pointer()).dereference())
    if int(t['wait']['reason']) == 5 and int(t['wait']['source']):
        print('  event=%s' % t['wait']['source'].cast(gdb.lookup_type('NevaEvent').pointer()).dereference())
    if int(t['service_process']):
        print('  process=%s' % t['service_process'].dereference())
for i in range(64):
    p = gdb.parse_and_eval('g_ports[%d]' % i)
    if not int(p):
        continue
    print('PORT slot=%d address=%s interface=%s binding=%s' %
          (i, p, p['interface_id'], p['current_binding']))
    if int(p['current_binding']):
        print('  binding=%s' % p['current_binding'].dereference())
        if int(p['interface_id']) == 0x4e45564154545931:
            tty_pid = int(p['current_binding']['owner_pid'])
    for j in range(min(int(p['inflight_limit']), 32)):
        call = p['calls'][j]
        if int(call['state']):
            print('  call[%d]=%s' % (j, call))
"""
    script += "gdb.execute('add-symbol-file ' + " + repr('"' + str(tty_image) + '"') + ")\n"
    script += """
if tty_pid is not None:
    tty = None
    for i in range(thread_limit):
        t = gdb.parse_and_eval('threads[%d]' % i)
        if int(t) and int(t['id']) == tty_pid:
            tty = t
    if tty is not None:
        memory = gdb.selected_inferior()
        def physical(address):
            table = int(tty['address_space']['pgd'])
            for shift in (39, 30, 21, 12):
                entry = table + ((address >> shift) & 511) * 8
                descriptor = int.from_bytes(memory.read_memory(entry, 8), 'little')
                if not descriptor & 1:
                    raise gdb.GdbError('snapshot field is nonresident')
                table = descriptor & 0x0000fffffffff000
                if shift == 12 or descriptor & 3 == 1:
                    return table + (address & ((1 << shift) - 1))
        # apps/ttyd.c statically asserts this diagnostic-only scalar layout.
        layout = {'flags': (4, 4), 'foreground_group': (16, 4),
                  'foreground_generation': (20, 4), 'session_id': (24, 8),
                  'edit_length': (1120, 2), 'input.head': (344, 2),
                  'input.count': (346, 2), 'output.count': (862, 2)}
        for path, (offset, size) in layout.items():
            address = int(gdb.parse_and_eval('&g_uart')) + offset
            value = int.from_bytes(memory.read_memory(physical(address), size), 'little')
            print('TTY pid=%d %s=%d' % (tty_pid, path, value))
"""
    command = [
        'gdb', '-q', '-nx', '-batch', str(kernel),
        '-ex', 'set pagination off', '-ex', 'set remotetimeout 3',
        '-ex', 'set may-call-functions off',
        '-ex', f'target remote 127.0.0.1:{port}',
        '-ex', 'thread apply all bt 12',
        '-ex', 'python exec(' + repr(script) + ')', '-ex', 'detach',
    ]
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=15)
    except subprocess.TimeoutExpired as error:
        def partial(value: bytes | str | None) -> str:
            return value.decode(errors='replace') if isinstance(value, bytes) else value or ''
        return partial(error.stdout) + partial(error.stderr) + '\nSNAPSHOT INCOMPLETE: GDB timeout\n'
    except OSError as error:
        return f'SNAPSHOT UNAVAILABLE: {error}\n'
    return result.stdout + result.stderr
