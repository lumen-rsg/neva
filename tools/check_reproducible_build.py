#!/usr/bin/env python3
"""Build Neva twice in isolated directories and compare shipped artifacts."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SOURCE_DIR = Path(__file__).resolve().parent.parent


def build_once(root: Path, name: str) -> Path:
    build_dir = root / name
    environment = os.environ.copy()
    environment["SOURCE_DATE_EPOCH"] = "0"
    subprocess.run(
        [sys.executable, str(SOURCE_DIR / "tools/setup_meson.py"), str(build_dir)],
        cwd=SOURCE_DIR,
        env=environment,
        check=True,
    )
    subprocess.run(
        ["meson", "compile", "-C", str(build_dir)],
        cwd=SOURCE_DIR,
        env=environment,
        check=True,
    )
    return build_dir


def artifact_digests(build_dir: Path) -> dict[str, str]:
    paths = [
        build_dir / "neva.elf",
        build_dir / "disk.img",
        build_dir / "ext4.img",
        build_dir / "nevfs.img",
        build_dir / "apps/crt0.o",
        build_dir / "apps/silt_crti.o",
        build_dir / "apps/silt_crtn.o",
        build_dir / "apps/libtcc1.a",
        build_dir / "apps/libneva.a",
        build_dir / "apps/libsilt.a",
        build_dir / "apps/libc.a",
        build_dir / "services/initd/initd.elf",
        build_dir / "services/initd/initd.manifest",
        build_dir / "item-b-boot-bundle.bin",
        *sorted((build_dir / "apps").glob("*.elf")),
    ]
    return {
        str(path.relative_to(build_dir)): hashlib.sha256(path.read_bytes()).hexdigest()
        for path in paths
    }


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="neva-repro-") as temporary:
        root = Path(temporary)
        first = artifact_digests(build_once(root, "first"))
        second = artifact_digests(build_once(root, "second"))

    if first.keys() != second.keys():
        print("reproducible_build_test: artifact sets differ", file=sys.stderr)
        return 1
    mismatches = [name for name in first if first[name] != second[name]]
    if mismatches:
        print("reproducible_build_test: mismatched artifacts:", file=sys.stderr)
        for name in mismatches:
            print(f"  {name}", file=sys.stderr)
        return 1

    print(f"reproducible_build_test: PASS ({len(first)} artifacts)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
