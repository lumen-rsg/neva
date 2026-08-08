#!/bin/bash
# Test TCC compilation on Silt OS in QEMU
# Sends commands via UART and captures output

set -e

cd "$(dirname "$0")/.."

# Build everything
NEVA_BUILD_DIR="${NEVA_BUILD_DIR:-build-meson}"
python3 tools/setup_meson.py "$NEVA_BUILD_DIR"
meson compile -C "$NEVA_BUILD_DIR"

echo "=== Starting QEMU for TCC test ==="

# Run QEMU with expect-like script using a FIFO
TMPDIR=$(mktemp -d)
PIPE="$TMPDIR/qemu_pipe"
mkfifo "$PIPE"

# Start QEMU, reading input from pipe, capturing output
timeout 120 qemu-system-aarch64 \
    -M virt,gic-version=3 -cpu cortex-a72 -smp 1 -nographic \
    -kernel "$NEVA_BUILD_DIR/neva.elf" \
    -drive file="$NEVA_BUILD_DIR/disk.img",format=raw,if=none,id=hd0 -device virtio-blk-device,drive=hd0 \
    -drive file="$NEVA_BUILD_DIR/ext4.img",format=raw,if=none,id=hd1 -device virtio-blk-device,drive=hd1 \
    -drive file="$NEVA_BUILD_DIR/nevfs.img",format=raw,if=none,id=hd2 -device virtio-blk-device,drive=hd2 \
    -netdev user,id=net0 -device virtio-net-device,netdev=net0 \
    < "$PIPE" 2>&1 | tee "$TMPDIR/qemu_output.log" &
QEMU_PID=$!

# Open pipe for writing (keep it open)
exec 3>"$PIPE"

# Helper: send a line to QEMU
send_line() {
    echo "$1" >&3
    sleep "${2:-2}"
}

# Wait for boot
sleep 12

# Login
send_line "root" 3

# Run TCC (hello.c is populated to /hello.c by mknevfs --populate)
send_line "tcc -o /tmp/hello /hello.c" 30

# Check file size
send_line "ls -l /tmp/hello" 3

# Run compiled program
send_line "/tmp/hello" 5

# Check exit code
send_line 'echo $?' 3

# Exit
send_line "exit" 2

# Wait for QEMU to finish or timeout
wait $QEMU_PID 2>/dev/null || true

# Close pipe
exec 3>&-

echo ""
echo "=== TCC Test Results ==="
echo ""

# Check for key results in output
OUTPUT="$TMPDIR/qemu_output.log"

if grep -q "<- /tmp/hello" "$OUTPUT"; then
    echo "[OK] TCC wrote output file"
else
    echo "[??] TCC output file status unknown (may not log)"
fi

if grep -q "spawn: file_size=" "$OUTPUT" | grep -v "file_size=0"; then
    echo "[OK] Compiled binary was found for execution"
fi

# Look for the LOAD segment info for /tmp/hello
# After the TCC command, the next spawn should be /tmp/hello
echo ""
echo "--- File size and LOAD segments for compiled binary ---"
# Get lines after the TCC command
grep -A 20 "tcc -o /tmp/hello" "$OUTPUT" 2>/dev/null | grep -E "(file_size|LOAD|entry|brk|fault|Thread)" || echo "(no spawn info found)"

echo ""
echo "--- Full output (last 80 lines) ---"
tail -80 "$OUTPUT"

# Cleanup
rm -rf "$TMPDIR"
