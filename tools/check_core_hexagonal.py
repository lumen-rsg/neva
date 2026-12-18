#!/usr/bin/env python3
"""Enforce hexagonal architecture boundaries on core/.

Fails if any non-allowlisted file under core/ contains inline assembly,
architecture-specific registers/symbols, platform/board/bus specifics,
or includes an adapter-private header.

The legacy allowlist covers ONLY pre-Slice-5 files scheduled for Slice 5
extraction and acts as a one-way ratchet: any allowlisted file that no
longer exists or has zero violations causes a failure so it must be
removed from the allowlist.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from pathlib import Path

# Pre-Slice-5 legacy files only. Zero files from core/sched/, core/device/,
# core/service/, or core/proc/ may appear here.
SLICE5_LEGACY_ALLOWLIST: set[str] = set()

ASM_PATTERNS = [
    (re.compile(r"\b__asm__\b"), "inline-asm (__asm__)"),
    (re.compile(r"\b__asm\b"), "inline-asm (__asm)"),
    (re.compile(r"\basm\s*(?:volatile|goto|\()"), "inline-asm (asm)"),
]

ARCH_PATTERNS = [
    (
        re.compile(
            r"\b(?:esr_el1|far_el1|elr_el1|sp_el0|spsr_el1|ttbr0_el1|ttbr1_el1|"
            r"mpidr_el1|tpidr_el1|cntpct_el0|cntfrq_el0|cntvct_el0|"
            r"sctlr_el1|vbar_el1|daifset|daifclr|id_aa64\w*|aarch64|"
            r"mfc0|mtc0|tlbwi|tlbwr|tlbp|eret|kseg0|kseg1)\b"
        ),
        "arch-specific register/symbol",
    ),
    (re.compile(r'#\s*include\s*"(?:.*/)?(?:arm64_fault|fault)\.h"'), "arch-specific header"),
    (re.compile(r'#\s*include\s*"arch/(?:arm64|mips32)/.*\.h"'), "arch-specific header"),
]

PLATFORM_PATTERNS = [
    (
        re.compile(
            r"\b(?:virtio\w*|rk3588\w*|pl011\w*|dw_apb\w*|qemu\w*|"
            r"bcm7231\w*|brcm\w*|"
            r"DtbInfo|dtb_parse\w*|gic_init\w*|gic_acknowledge|"
            r"gic_end_of_interrupt|gic_enable_spi\w*|gic_disable_spi|"
            r"gic_unmask_spi|gic_send_reschedule|GICv3|"
            r"PsciConduit|psci_cpu_on|psci_system_reset|PSCI_CONDUIT_\w*)\b",
            re.IGNORECASE,
        ),
        "platform/bus-specific symbol",
    ),
    (re.compile(r'#\s*include\s*"(?:.*/)?(?:dtb|gic|psci)\.h"'), "platform/bus-specific header"),
    (re.compile(r"\bNEVA_BOARD_\w*"), "board macro"),
]

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"')


def strip_comments_preserve_lines(text: str) -> str:
    """Strip C // and /* ... */ comments while preserving line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    in_string = False
    in_char = False
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_string:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == '"':
                in_string = False
            i += 1
            continue
        if in_char:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == "'":
                in_char = False
            i += 1
            continue
        if ch == '"':
            in_string = True
            out.append(ch)
            i += 1
            continue
        if ch == "'":
            in_char = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def collect_headers(directory: Path) -> set[str]:
    if not directory.is_dir():
        return set()
    return {p.name for p in directory.rglob("*.h")}


def check_file(path: Path, rel_path: str, adapter_only_headers: set[str]) -> list[str]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    stripped = strip_comments_preserve_lines(raw)
    violations: list[str] = []
    for lineno, line in enumerate(stripped.splitlines(), start=1):
        for regex, label in ASM_PATTERNS + ARCH_PATTERNS + PLATFORM_PATTERNS:
            m = regex.search(line)
            if m:
                violations.append(f"{rel_path}:{lineno}: {label}: `{m.group(0)}`")
        inc = INCLUDE_RE.match(line)
        if inc:
            inc_name = os.path.basename(inc.group(1))
            if inc_name in adapter_only_headers:
                violations.append(
                    f"{rel_path}:{lineno}: adapter-header-include: `{inc.group(1)}`"
                )
    return violations


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, help="Repository root path")
    parser.add_argument("--output", help="Optional stamp file path to write on success")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    core_dir = root / "core"
    ports_headers = collect_headers(root / "ports")
    core_headers = collect_headers(core_dir)
    adapter_headers = collect_headers(root / "adapters")
    adapter_only_headers = adapter_headers - ports_headers - core_headers

    core_files = sorted(
        list(core_dir.rglob("*.c")) + list(core_dir.rglob("*.h"))
    )
    core_rel_set = {p.relative_to(root).as_posix(): p for p in core_files}

    errors: list[str] = []

    for legacy_rel in sorted(SLICE5_LEGACY_ALLOWLIST):
        if legacy_rel not in core_rel_set:
            errors.append(
                f"{legacy_rel}: stale-allowlist: file no longer exists in core/"
            )

    for rel_path, full_path in core_rel_set.items():
        violations = check_file(full_path, rel_path, adapter_only_headers)
        if rel_path in SLICE5_LEGACY_ALLOWLIST:
            if not violations:
                errors.append(
                    f"{rel_path}: ratchet: allowlisted file has 0 violations; remove it from SLICE5_LEGACY_ALLOWLIST"
                )
        else:
            errors.extend(violations)

    for port_header in sorted((root / "ports").rglob("*.h")):
        rel_path = port_header.relative_to(root).as_posix()
        stripped = strip_comments_preserve_lines(
            port_header.read_text(encoding="utf-8", errors="replace")
        )
        for lineno, line in enumerate(stripped.splitlines(), start=1):
            for regex, label in ASM_PATTERNS:
                m = regex.search(line)
                if m:
                    errors.append(f"{rel_path}:{lineno}: {label}: `{m.group(0)}`")

    libneva_files: list[Path] = []
    if (root / "apps/libneva.h").is_file():
        libneva_files.append(root / "apps/libneva.h")
    if (root / "apps/libneva").is_dir():
        libneva_files.extend(sorted((root / "apps/libneva").rglob("*.h")))
    if (root / "apps/libc").is_dir():
        libneva_files.extend(sorted((root / "apps/libc").rglob("*.c")))
        libneva_files.extend(sorted((root / "apps/libc").rglob("*.h")))
    for lib_file in libneva_files:
        rel_path = lib_file.relative_to(root).as_posix()
        stripped = strip_comments_preserve_lines(
            lib_file.read_text(encoding="utf-8", errors="replace")
        )
        for lineno, line in enumerate(stripped.splitlines(), start=1):
            for regex, label in ASM_PATTERNS + ARCH_PATTERNS:
                m = regex.search(line)
                if m:
                    errors.append(f"{rel_path}:{lineno}: {label}: `{m.group(0)}`")

    if errors:
        print("Hexagonal core/ boundary check FAILED:", file=sys.stderr)
        for err in errors:
            print(f"  {err}", file=sys.stderr)
        return 1

    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text("ok\n", encoding="utf-8")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
