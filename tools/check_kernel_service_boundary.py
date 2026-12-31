#!/usr/bin/env python3
"""Reject production kernels that link retired Item B service policy."""

from __future__ import annotations

import argparse
import re
import subprocess
from pathlib import Path


FORBIDDEN_SYMBOLS = {
    "block_device_ram_init",
    "block_dispatch_with_user_copy",
    "devfs_add",
    "devfs_init",
    "driver_probe_all",
    "driver_register",
    "ext4_mount",
    "ext4_parse_superblock",
    "fat32_mount",
    "fat32_parse_boot_sector",
    "fs_journal_begin",
    "fs_journal_commit",
    "fs_journal_init",
    "fs_journal_recover",
    "mountvfs_init",
    "nevfs_mount",
    "nevfs_parse_superblock",
    "ns_init",
    "ns_lookup",
    "ns_register",
    "ns_unregister_owner",
    "procfs_add",
    "procfs_init",
    "ramfs_init",
    "task_spawn_ext",
    "task_spawn_ext_with_console",
    "vfs_dispatch_with_user_copy",
    "vfs_open_executable",
    "virtio_blk_init",
    "virtio_blk_init_nth",
    "virtio_console_init",
}

REQUIRED_SYMBOLS = {
    "boot_bundle_verify_ed25519",
    "device_resource_register",
    "service_bootstrap_catalog_lookup",
    "service_bootstrap_catalog_publish",
    "service_runtime_init",
}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--nm", required=True)
    parser.add_argument("kernel", type=Path)
    args = parser.parse_args()

    result = subprocess.run(
        [args.nm, "--defined-only", str(args.kernel)],
        check=True,
        capture_output=True,
        text=True,
    )
    symbols = {
        match.group(1)
        for line in result.stdout.splitlines()
        if (match := re.search(r"\s([A-Za-z_][A-Za-z0-9_]*)$", line))
    }
    forbidden = sorted(symbols & FORBIDDEN_SYMBOLS)
    missing = sorted(REQUIRED_SYMBOLS - symbols)
    if forbidden or missing:
        if forbidden:
            print("retired EL1 service symbols: " + ", ".join(forbidden))
        if missing:
            print("missing capability-boundary symbols: " + ", ".join(missing))
        return 1

    print("kernel_service_boundary: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
