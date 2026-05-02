#!/usr/bin/env python3
import subprocess, time, os, select, sys

proc = subprocess.Popen(
    ['qemu-system-aarch64','-M','virt,gic-version=3','-cpu','cortex-a72','-nographic',
     '-kernel','build/neva.elf',
     '-drive','file=build/disk.img,format=raw,if=none,id=hd0','-device','virtio-blk-device,drive=hd0',
     '-drive','file=build/ext4.img,format=raw,if=none,id=hd1','-device','virtio-blk-device,drive=hd1'],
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
read_until(b'neva> ', 30)
print("=== BOOT OUTPUT ===", flush=True)
sys.stdout.buffer.write(out)
sys.stdout.buffer.flush()
print("\n=== SENDING: run sysinfo ===", flush=True)

out = b''
proc.stdin.write(b'run sysinfo\n')
proc.stdin.flush()

# Wait 8 seconds and capture output
drain(8)

print("=== OUTPUT AFTER run sysinfo ===", flush=True)
sys.stdout.buffer.write(out)
sys.stdout.buffer.flush()
print("\n=== DONE ===", flush=True)

proc.kill()
