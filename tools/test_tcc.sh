#!/bin/sh
# Compatibility entry point for TCC's canonical command-scoped QEMU checks.
set -eu

SOURCE_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=${NEVA_BUILD_DIR:-build-meson}
exec python3 "$SOURCE_DIR/tools/test_runner.py" "$BUILD_DIR" --smp=1 \
    --only=tcc_compile,tcc_execute
