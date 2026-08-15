#!/usr/bin/env python3
"""Negative and reproducibility tests for the initd unit compiler."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import struct
import tempfile
import sys


def load_compiler(path: Path):
    spec = importlib.util.spec_from_file_location("neva_initd_unitc", path)
    if spec is None or spec.loader is None:
        raise RuntimeError("could not load unit compiler")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def expect_rejected(unitc, files: dict[str, str], message: str) -> None:
    with tempfile.TemporaryDirectory() as directory:
        paths = []
        for name, content in files.items():
            path = Path(directory) / name
            path.write_text(content, encoding="utf-8")
            paths.append(path)
        try:
            unitc.compile_manifest(paths)
        except unitc.UnitCompileError:
            return
        raise AssertionError(message)


def main() -> int:
    sys.dont_write_bytecode = True
    compiler_path = Path(sys.argv[1])
    units_dir = Path(sys.argv[2])
    unitc = load_compiler(compiler_path)
    sources = sorted(units_dir.glob("*.unit"))
    first = unitc.compile_manifest(sources)
    second = unitc.compile_manifest(list(reversed(sources)))
    assert first == second, "manifest output is not reproducible"

    with tempfile.TemporaryDirectory() as directory:
        named_path = Path(directory) / "named.unit"
        named_path.write_text(
            "[Unit]\nName=named.service\nType=service\n"
            "[Service]\nExec=named\n"
            "[Filesystem]\nRoot=named:base.view\n",
            encoding="utf-8",
        )
        named = unitc.compile_manifest([named_path])
        root_offset, root_length = struct.unpack_from(
            "<IH", named, unitc.HEADER_SIZE + 56)
        strings_offset = struct.unpack_from("<I", named, 52)[0]
        assert named[strings_offset + root_offset:
                     strings_offset + root_offset + root_length] == b"base.view", \
            "named root identity was not serialized"

    with tempfile.TemporaryDirectory() as directory:
        shell_path = Path(directory) / "shell.unit"
        shell_path.write_text(
            "[Unit]\nName=shell.service\nType=service\n"
            "[Service]\nExec=shell\n"
            "[Filesystem]\nDirectory=/etc\nReadOnly=/etc/passwd\n",
            encoding="utf-8",
        )
        compiled = unitc.compile_manifest([shell_path])
        fs_count = struct.unpack_from("<H", compiled, 22)[0]
        assert fs_count == 2, "directory and leaf grants were not serialized"

    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=a.service\nType=service\nUnknown=yes\n"
                  "[Service]\nExec=a\n",
    }, "unknown key accepted")
    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=a.service\nType=service\nRequires=missing.service\n"
                  "[Service]\nExec=a\n",
    }, "missing dependency accepted")
    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=a.service\nType=service\nRequires=b.service\n"
                  "[Service]\nExec=a\n",
        "b.unit": "[Unit]\nName=b.service\nType=service\nRequires=a.service\n"
                  "[Service]\nExec=b\n",
    }, "hard dependency cycle accepted")
    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=a.service\nType=service\n"
                  "[Service]\nExec=a\n"
                  "[Filesystem]\nReadWrite=/var,/var/lib/a\n",
    }, "overlapping writable grants accepted")
    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=a.service\nType=service\n"
                  "[Service]\nExec=a\n"
                  "[Filesystem]\nReadOnly=/srv/../secret\n",
    }, "noncanonical filesystem path accepted")
    expect_rejected(unitc, {
        "a.unit": "[Unit]\nName=duplicate.service\nType=service\n"
                  "[Service]\nExec=a\n",
        "b.unit": "[Unit]\nName=duplicate.service\nType=service\n"
                  "[Service]\nExec=b\n",
    }, "duplicate unit names accepted")
    print("initd_unitc_test: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
