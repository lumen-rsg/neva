#!/usr/bin/env python3
"""Configure a Neva Meson cross build with the persisted Arm GNU toolchain."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys


TOOLCHAIN_VERSION = "15.3.rel1"
TOOL_PREFIX = "aarch64-none-elf-"


def find_compiler() -> Path:
    cross_compile = os.environ.get("CROSS_COMPILE")
    if cross_compile:
        candidate = Path(cross_compile + "gcc").expanduser()
        if candidate.is_file():
            return candidate.resolve()
        found = shutil.which(cross_compile + "gcc")
        if found:
            return Path(found).resolve()

    arm_root = os.environ.get("ARM_GNU_ROOT")
    if arm_root:
        candidate = Path(arm_root).expanduser() / "bin" / (TOOL_PREFIX + "gcc")
        if candidate.is_file():
            return candidate.resolve()

    found = shutil.which(TOOL_PREFIX + "gcc")
    if found:
        return Path(found).resolve()

    toolchain_base = Path.home() / ".local" / "share" / "toolchains"
    pinned = toolchain_base / (
        f"arm-gnu-toolchain-{TOOLCHAIN_VERSION}-{platform.machine()}-"
        "aarch64-none-elf"
    ) / "bin" / (TOOL_PREFIX + "gcc")
    if pinned.is_file():
        return pinned.resolve()

    candidates = sorted(toolchain_base.glob(
        "arm-gnu-toolchain-*-aarch64-none-elf/bin/aarch64-none-elf-gcc"
    ))
    if candidates:
        return candidates[-1].resolve()

    xpack_candidates = sorted(toolchain_base.glob(
        "xpack-aarch64-none-elf-gcc-*/bin/aarch64-none-elf-gcc"
    ))
    if xpack_candidates:
        return xpack_candidates[-1].resolve()

    raise FileNotFoundError(
        "aarch64-none-elf-gcc was not found. Set ARM_GNU_ROOT or CROSS_COMPILE."
    )


def meson_quote(path: Path | str) -> str:
    return "'" + str(path).replace("\\", "\\\\").replace("'", "\\'") + "'"


def write_cross_file(build_dir: Path, compiler: Path) -> Path:
    bin_dir = compiler.parent
    gcc_ar = bin_dir / (TOOL_PREFIX + "gcc-ar")
    tools = {
        "c": compiler,
        "asm": compiler,
        "ar": gcc_ar if gcc_ar.is_file() else (bin_dir / (TOOL_PREFIX + "ar")),
        "strip": bin_dir / (TOOL_PREFIX + "strip"),
        "objcopy": bin_dir / (TOOL_PREFIX + "objcopy"),
        "ld": bin_dir / (TOOL_PREFIX + "ld"),
    }
    missing = [str(path) for path in tools.values() if not path.is_file()]
    if missing:
        raise FileNotFoundError("missing Arm GNU tools: " + ", ".join(missing))

    libgcc = subprocess.check_output(
        [str(compiler), "-print-libgcc-file-name"], text=True
    ).strip()
    libgcc_path = Path(libgcc)
    if not libgcc_path.is_file():
        raise FileNotFoundError(f"compiler returned missing libgcc: {libgcc}")

    build_dir.mkdir(parents=True, exist_ok=True)
    cross_file = build_dir / "neva-cross.ini"
    lines = ["[binaries]"]
    lines.extend(f"{name} = {meson_quote(path)}" for name, path in tools.items())
    lines.extend([
        "",
        "[properties]",
        "needs_exe_wrapper = true",
        f"libgcc = {meson_quote(libgcc_path)}",
        "",
        "[host_machine]",
        "system = 'none'",
        "cpu_family = 'aarch64'",
        "cpu = 'armv8-a'",
        "endian = 'little'",
        "",
        "[built-in options]",
        "c_std = 'c2x'",
        "b_pie = false",
        "b_staticpic = false",
        "",
    ])
    cross_file.write_text("\n".join(lines), encoding="utf-8")
    return cross_file


def find_mips32_tools() -> dict[str, Path | list[str]]:
    clang = shutil.which("clang")
    ld = shutil.which("ld.lld")
    ar = shutil.which("llvm-ar")
    strip = shutil.which("llvm-strip")
    objcopy = shutil.which("llvm-objcopy")
    if not all([clang, ld, ar, strip, objcopy]):
        raise FileNotFoundError(
            "MIPS32 build requires clang, ld.lld, llvm-ar, llvm-strip, and llvm-objcopy."
        )
    return {
        "c": [clang, "--target=mipsel-none-elf"],
        "asm": [clang, "--target=mipsel-none-elf"],
        "ar": Path(ar).resolve(),
        "strip": Path(strip).resolve(),
        "objcopy": Path(objcopy).resolve(),
        "ld": Path(ld).resolve(),
    }


def write_mips32_cross_file(build_dir: Path) -> Path:
    tools = find_mips32_tools()
    build_dir.mkdir(parents=True, exist_ok=True)
    cross_file = build_dir / "neva-cross.ini"
    lines = ["[binaries]"]
    for name, value in tools.items():
        if isinstance(value, list):
            quoted = ", ".join(meson_quote(item) for item in value)
            lines.append(f"{name} = [{quoted}]")
        else:
            lines.append(f"{name} = {meson_quote(value)}")
    lines.extend([
        "",
        "[properties]",
        "needs_exe_wrapper = true",
        "",
        "[host_machine]",
        "system = 'none'",
        "cpu_family = 'mips'",
        "cpu = 'mips32'",
        "endian = 'little'",
        "",
        "[built-in options]",
        "c_std = 'c2x'",
        "b_pie = false",
        "b_staticpic = false",
        "",
    ])
    cross_file.write_text("\n".join(lines), encoding="utf-8")
    return cross_file


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", choices=["arm64", "mips32"], default="arm64")
    parser.add_argument("build_dir", nargs="?", default="build-meson")
    parser.add_argument("meson_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()

    source_dir = Path(__file__).resolve().parent.parent
    build_dir = Path(args.build_dir).expanduser().resolve()
    if args.arch == "mips32":
        cross_file = write_mips32_cross_file(build_dir)
        command = [
            "meson",
            "setup",
            str(build_dir),
            str(source_dir),
            "--cross-file",
            str(cross_file),
        ]
        if (build_dir / "meson-private" / "coredata.dat").exists():
            command.append("--reconfigure")
        command.extend(args.meson_args)
        return subprocess.call(command, cwd=source_dir)

    compiler = find_compiler()

    meson_state = build_dir / "meson-private" / "coredata.dat"
    meson_workdir = build_dir / "meson-private"
    if (
        build_dir.exists()
        and any(build_dir.iterdir())
        and not meson_state.exists()
        and not meson_workdir.is_dir()
    ):
        print(
            f"error: {build_dir} is not a Meson build directory; choose a new path",
            file=sys.stderr,
        )
        return 2

    cross_file = write_cross_file(build_dir, compiler)
    command = [
        "meson",
        "setup",
        str(build_dir),
        str(source_dir),
        "--cross-file",
        str(cross_file),
    ]
    if meson_state.exists():
        command.append("--reconfigure")
    command.extend(args.meson_args)

    environment = os.environ.copy()
    environment["PATH"] = str(compiler.parent) + os.pathsep + environment.get("PATH", "")
    return subprocess.call(command, cwd=source_dir, env=environment)


if __name__ == "__main__":
    raise SystemExit(main())
