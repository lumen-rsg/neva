#!/usr/bin/env python3
from pathlib import Path
import subprocess, time, os, select, sys

build_dir = Path(os.environ.get('NEVA_BUILD_DIR', 'build-meson')).resolve()

proc = subprocess.Popen(
    ['qemu-system-aarch64','-M','virt,gic-version=3','-cpu','cortex-a72','-nographic',
     '-kernel', str(build_dir / 'neva.elf'),
     '-drive', f'file={build_dir / "disk.img"},format=raw,if=none,id=hd0','-device','virtio-blk-device,drive=hd0',
     '-drive', f'file={build_dir / "ext4.img"},format=raw,if=none,id=hd1','-device','virtio-blk-device,drive=hd1',
     '-drive', f'file={build_dir / "nevfs.img"},format=raw,if=none,id=hd2','-device','virtio-blk-device,drive=hd2'],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)

out = b''
def read_until(marker, timeout=20):
    global out; start = time.time()
    while time.time() - start < timeout:
        r,_,_ = select.select([proc.stdout],[],[],0.5)
        if r:
            d = os.read(proc.stdout.fileno(), 4096)
            if d:
                out += d
                if marker in out: return True
            else: break
    return False

def drain(secs):
    global out
    deadline = time.time() + secs
    while time.time() < deadline:
        r,_,_ = select.select([proc.stdout],[],[],0.2)
        if r:
            d = os.read(proc.stdout.fileno(), 4096)
            if d: out += d
            else: break

# Boot
read_until(b'# ', 30)
print("=== BOOT OUTPUT ===", flush=True)
sys.stdout.buffer.write(out)
sys.stdout.buffer.flush()
print("\n=== SENDING: sysinfo ===", flush=True)

out = b''
proc.stdin.write(b'sysinfo\n')
proc.stdin.flush()

# Wait 8 seconds and capture output
drain(8)

print("=== OUTPUT AFTER sysinfo ===", flush=True)
sys.stdout.buffer.write(out)
sys.stdout.buffer.flush()
print("\n=== DONE ===", flush=True)

proc.kill()
