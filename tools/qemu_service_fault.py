"""QEMU-only EL0 crash injection; never calls kernel functions or edits locks.

The debugger selects an idle service by its exact bound interface, then changes
only its saved EL0 PC. Its ordinary deadline wake raises an instruction fault;
normal kernel teardown and initd restart policy do all recovery work.
"""

from pathlib import Path
import subprocess
import time


def crash_idle_service(kernel: Path, port: int, interface: int) -> str:
    script = f"""
import gdb
pid = None
for i in range(64):
    p = gdb.parse_and_eval('g_ports[%d]' % i)
    if int(p) and int(p['interface_id']) == {interface} and int(p['current_binding']):
        pid = int(p['current_binding']['owner_pid'])
        break
if pid is None:
    raise gdb.GdbError('target interface has no live binding')
for i in range(int(gdb.parse_and_eval('thread_count'))):
    t = gdb.parse_and_eval('threads[%d]' % i)
    if not int(t) or int(t['id']) != pid:
        continue
    if (int(t['state']) != 2 or int(t['running_cpu']) != 0xffffffff
            or int(t['wait']['reason']) != 5
            or int(t['wait']['deadline_ns']) == 0xffffffffffffffff):
        break
    if any(int(gdb.parse_and_eval('g_cpu_locals[%d].current_thread' % c)) == int(t)
           or int(gdb.parse_and_eval('g_cpu_locals[%d].retired_thread' % c)) == int(t)
           for c in range(int(gdb.parse_and_eval('g_cpu_count')))):
        break
    frame = t['kernel_sp'].cast(gdb.lookup_type('TrapFrame').pointer())
    if int(frame['spsr_el1']) & 15:
        raise gdb.GdbError('refusing to corrupt an EL1 return frame')
    gdb.execute('set ((TrapFrame*)threads[%d]->kernel_sp)->elr_el1 = 0' % i)
    print('D4_INJECTED_EL0_FAULT pid=%d interface={interface}' % pid)
    break
"""
    for _ in range(40):
        result = subprocess.run(
            ['gdb', '-q', '-nx', '-batch', str(kernel),
             '-ex', f'target remote 127.0.0.1:{port}',
             '-ex', 'python exec(' + repr(script) + ')', '-ex', 'detach'],
            capture_output=True, text=True, timeout=10,
        )
        if 'D4_INJECTED_EL0_FAULT' in result.stdout:
            return result.stdout
        if result.returncode or 'Error' in result.stderr:
            raise RuntimeError(result.stdout + result.stderr)
        time.sleep(0.025)
    raise TimeoutError('service did not reach an idle EL0 wait for fault injection')
