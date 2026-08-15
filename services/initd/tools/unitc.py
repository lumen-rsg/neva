#!/usr/bin/env python3
"""Compile bounded Neva init unit files into NevaUnitManifestV1."""

from __future__ import annotations

import argparse
import configparser
from dataclasses import dataclass, field
from pathlib import Path
import struct
import tempfile
import zlib


MAGIC = 0x314D494E
VERSION = 1
HEADER_SIZE = 72
UNIT_SIZE = 64
EDGE_SIZE = 8
CAPABILITY_SIZE = 24
FS_RULE_SIZE = 32

MAX_UNITS = 64
MAX_EDGES = 512
MAX_CAPABILITIES = 512
MAX_FS_RULES = 1024
MAX_DEPENDENCIES_PER_TYPE = 16
MAX_CAPABILITIES_PER_UNIT = 8
MAX_FS_RULES_PER_UNIT = 16
MAX_NAME = 63
MAX_EXEC = 255
MAX_ARGV = 256
MAX_STRING_BYTES = 32768
MAX_TIMEOUT_MS = 86400000

UNIT_KINDS = {"service": 1, "endpoint": 2, "mount": 3, "target": 4}
SERVICE_TYPES = {"simple": 1, "notify": 2}
RESTART_POLICIES = {"no": 0, "on-failure": 1, "always": 2}
CRITICAL_ACTIONS = {"none": 0, "rescue": 1, "reboot": 2, "halt": 3}
EDGE_TYPES = {
    "Requires": 1,
    "Wants": 2,
    "After": 3,
    "Before": 4,
    "Conflicts": 5,
    "BindsTo": 6,
    "PartOf": 7,
    "OnFailure": 8,
}
CAPABILITY_KINDS = {"Require": 1, "Provide": 2, "Credential": 3}
FS_KINDS = {
    "ReadOnly": 1,
    "ReadWrite": 2,
    "StateDirectory": 3,
    "RuntimeDirectory": 4,
    "Preopen": 5,
    "Device": 6,
    "Proc": 7,
    "ReadOnlyNoExec": 8,
    "Directory": 9,
}
ROOT_MODES = {"empty": 0, "system-ro": 1, "named": 2}

UNIT_FLAG_CRITICAL = 1 << 0
CAP_FLAG_OPTIONAL = 1 << 0
CAP_FLAG_MOVE = 1 << 1
FS_FLAG_NOFOLLOW = 1 << 0
FS_FLAG_BENEATH = 1 << 1
FS_FLAG_NO_XDEV = 1 << 2

RIGHTS = {
    "read": 1 << 0,
    "write": 1 << 1,
    "rpc": 1 << 2,
    "transfer": 1 << 3,
    "execute": 1 << 4,
    "signal": 1 << 5,
    "inspect": 1 << 6,
    "admin": 1 << 7,
    "lookup": 1 << 8,
    "enumerate": 1 << 9,
    "read-data": 1 << 10,
    "write-data": 1 << 11,
    "create": 1 << 12,
    "remove": 1 << 13,
    "rename-link": 1 << 14,
    "execute-map": 1 << 15,
    "metadata-read": 1 << 16,
    "metadata-write": 1 << 17,
    "mount-admin": 1 << 18,
}
FS_RO_RIGHTS = (
    RIGHTS["read"] | RIGHTS["rpc"] | RIGHTS["lookup"]
    | RIGHTS["enumerate"] | RIGHTS["read-data"]
    | RIGHTS["execute-map"] | RIGHTS["metadata-read"]
)
FS_RO_NOEXEC_RIGHTS = FS_RO_RIGHTS & ~RIGHTS["execute-map"]
FS_RW_RIGHTS = (
    FS_RO_NOEXEC_RIGHTS | RIGHTS["write"] | RIGHTS["write-data"]
    | RIGHTS["create"] | RIGHTS["remove"] | RIGHTS["rename-link"]
    | RIGHTS["metadata-write"]
)
FS_DIRECTORY_RIGHTS = (
    RIGHTS["lookup"] | RIGHTS["enumerate"] | RIGHTS["metadata-read"]
)

ALLOWED_SECTIONS = {"Unit", "Service", "Capabilities", "Filesystem"}
ALLOWED_KEYS = {
    "Unit": {"Name", "Type", *EDGE_TYPES.keys(), "CriticalAction"},
    "Service": {
        "Exec", "Argv", "Type", "Restart", "StartTimeoutMs",
        "StopTimeoutMs", "WatchdogMs", "RestartDelayMs",
        "RestartBackoffMaxMs", "StartLimitIntervalMs",
        "StartLimitBurst", "StableReadyMs",
    },
    "Capabilities": set(CAPABILITY_KINDS),
    "Filesystem": {"Root", "PrivateTmp", *FS_KINDS.keys()},
}


class UnitCompileError(ValueError):
    pass


@dataclass
class UnitDefinition:
    name: str
    kind: int
    executable: str = ""
    argv: str = ""
    service_type: int = 0
    restart: int = 0
    critical_action: int = 0
    flags: int = 0
    start_timeout_ms: int = 0
    stop_timeout_ms: int = 0
    watchdog_ms: int = 0
    restart_delay_ms: int = 0
    restart_backoff_max_ms: int = 0
    start_limit_interval_ms: int = 0
    stable_ready_ms: int = 0
    start_limit_burst: int = 0
    root_mode: int = 0
    private_tmp: int = 0
    root_name: str = ""
    dependencies: dict[str, list[str]] = field(default_factory=dict)
    capabilities: list[tuple[int, int, str, str, int]] = field(default_factory=list)
    fs_rules: list[tuple[int, int, str, str, int, int]] = field(default_factory=list)


class StringTable:
    def __init__(self) -> None:
        self.data = bytearray(b"\0")
        self.refs: dict[str, tuple[int, int]] = {"": (0, 0)}

    def add(self, value: str) -> tuple[int, int]:
        if value in self.refs:
            return self.refs[value]
        encoded = value.encode("ascii")
        offset = len(self.data)
        self.data.extend(encoded)
        self.data.append(0)
        reference = (offset, len(encoded))
        self.refs[value] = reference
        return reference


def _split_list(value: str) -> list[str]:
    if not value.strip():
        return []
    items = [item.strip() for item in value.split(",")]
    if any(not item for item in items):
        raise UnitCompileError("empty list entry")
    if len(items) != len(set(items)):
        raise UnitCompileError("duplicate list entry")
    return items


def _parse_uint(section: configparser.SectionProxy, key: str,
                default: int, maximum: int = MAX_TIMEOUT_MS) -> int:
    raw = section.get(key, str(default))
    if not raw.isascii() or not raw.isdecimal():
        raise UnitCompileError(f"{key} must be an unsigned decimal integer")
    value = int(raw, 10)
    if value > maximum:
        raise UnitCompileError(f"{key} exceeds {maximum}")
    return value


def _parse_bool(value: str, key: str) -> int:
    lowered = value.lower()
    if lowered in {"yes", "true", "1"}:
        return 1
    if lowered in {"no", "false", "0"}:
        return 0
    raise UnitCompileError(f"{key} must be yes or no")


def _validate_ascii(value: str, key: str, maximum: int,
                    allow_empty: bool = False) -> None:
    if not value and allow_empty:
        return
    if not value or len(value.encode("ascii", errors="ignore")) != len(value):
        raise UnitCompileError(f"{key} must be non-empty ASCII")
    if len(value) > maximum or any(ord(ch) < 0x20 or ord(ch) > 0x7E for ch in value):
        raise UnitCompileError(f"{key} is outside its bounded ASCII contract")


def _validate_name(value: str, key: str = "Name") -> None:
    _validate_ascii(value, key, MAX_NAME)
    allowed = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-@:")
    if any(ch not in allowed for ch in value):
        raise UnitCompileError(f"{key} contains an unsupported character")


def _parse_rights(value: str) -> int:
    result = 0
    for token in value.split("+"):
        token = token.strip()
        if token not in RIGHTS:
            raise UnitCompileError(f"unknown capability right {token!r}")
        result |= RIGHTS[token]
    if result == 0:
        raise UnitCompileError("capability rights may not be empty")
    return result


def _parse_capabilities(section: configparser.SectionProxy) \
        -> list[tuple[int, int, str, str, int]]:
    result: list[tuple[int, int, str, str, int]] = []
    for key, kind in CAPABILITY_KINDS.items():
        for item in _split_list(section.get(key, "")):
            parts = item.split("|")
            if len(parts) not in {2, 3} or "=" not in parts[0]:
                raise UnitCompileError(
                    f"{key} entries use local=provider|right+right|flags")
            local, provider = (part.strip() for part in parts[0].split("=", 1))
            _validate_name(local, "capability local name")
            _validate_ascii(provider, "capability provider", MAX_EXEC)
            rights = _parse_rights(parts[1])
            flags = 0
            if len(parts) == 3:
                for flag in parts[2].split("+"):
                    flag = flag.strip()
                    if flag == "optional":
                        flags |= CAP_FLAG_OPTIONAL
                    elif flag == "move":
                        flags |= CAP_FLAG_MOVE
                    else:
                        raise UnitCompileError(f"unknown capability flag {flag!r}")
            result.append((kind, flags, local, provider, rights))
    if len(result) > MAX_CAPABILITIES_PER_UNIT:
        raise UnitCompileError("too many capabilities for one unit")
    locals_seen = [entry[2] for entry in result]
    if len(locals_seen) != len(set(locals_seen)):
        raise UnitCompileError("duplicate local capability name")
    return result


def _parse_fs_entry(item: str) -> tuple[str, str]:
    if "->" in item:
        source, target = (part.strip() for part in item.split("->", 1))
    else:
        source = target = item.strip()
    _validate_path(source, "filesystem source", allow_empty=True)
    _validate_path(target, "filesystem target")
    return source, target


def _validate_path(value: str, key: str, allow_empty: bool = False) -> None:
    _validate_ascii(value, key, MAX_EXEC, allow_empty=allow_empty)
    if not value and allow_empty:
        return
    components = value.split("/")
    if not value.startswith("/") or (len(value) > 1 and value.endswith("/")) \
            or any(component in {"", ".", ".."} for component in components[1:]):
        raise UnitCompileError(
            f"{key} must be a canonical absolute path without dot components")


def _path_overlaps(left: str, right: str) -> bool:
    left = left.rstrip("/") or "/"
    right = right.rstrip("/") or "/"
    return left == right or left == "/" or right == "/" \
        or left.startswith(right + "/") or right.startswith(left + "/")


def _parse_filesystem(section: configparser.SectionProxy) \
        -> tuple[int, int, str, list[tuple[int, int, str, str, int, int]]]:
    root_value = section.get("Root", "empty").strip()
    root_name = ""
    if root_value.startswith("named:"):
        root_name = root_value[6:]
        _validate_name(root_name, "named root")
        root_mode = ROOT_MODES["named"]
    elif root_value in ROOT_MODES:
        root_mode = ROOT_MODES[root_value]
    else:
        raise UnitCompileError("Root must be empty, system-ro, or named:<view>")
    private_tmp = _parse_bool(section.get("PrivateTmp", "no"), "PrivateTmp")

    result: list[tuple[int, int, str, str, int, int]] = []
    writable_targets: list[str] = []
    for key, kind in FS_KINDS.items():
        for item in _split_list(section.get(key, "")):
            source, target = _parse_fs_entry(item)
            flags = FS_FLAG_BENEATH | FS_FLAG_NO_XDEV
            rights = FS_RO_RIGHTS
            if key == "ReadOnlyNoExec":
                rights = FS_RO_NOEXEC_RIGHTS
            if key == "Directory":
                rights = FS_DIRECTORY_RIGHTS
            if key in {"ReadWrite", "StateDirectory", "RuntimeDirectory"}:
                rights = FS_RW_RIGHTS
                if any(_path_overlaps(target, other) for other in writable_targets):
                    raise UnitCompileError("overlapping writable filesystem grants")
                writable_targets.append(target)
            if key == "Preopen":
                flags |= FS_FLAG_NOFOLLOW
            result.append((kind, flags, source, target, 0, rights))
    if len(result) > MAX_FS_RULES_PER_UNIT:
        raise UnitCompileError("too many filesystem rules for one unit")
    return root_mode, private_tmp, root_name, result


def _load_unit(path: Path) -> UnitDefinition:
    if path.stat().st_size > 65536:
        raise UnitCompileError(f"{path}: unit source exceeds 64 KiB")
    parser = configparser.ConfigParser(
        interpolation=None,
        strict=True,
        delimiters=("=",),
        comment_prefixes=("#", ";"),
        empty_lines_in_values=False,
    )
    parser.optionxform = str
    try:
        with path.open("r", encoding="utf-8") as source:
            parser.read_file(source)
    except (configparser.Error, UnicodeError) as error:
        raise UnitCompileError(f"{path}: {error}") from error

    unknown_sections = set(parser.sections()) - ALLOWED_SECTIONS
    if unknown_sections or "Unit" not in parser:
        raise UnitCompileError(f"{path}: invalid or missing section")
    for section_name in parser.sections():
        unknown = set(parser[section_name]) - ALLOWED_KEYS[section_name]
        if unknown:
            raise UnitCompileError(
                f"{path}: unknown keys in [{section_name}]: {sorted(unknown)}")

    unit_section = parser["Unit"]
    name = unit_section.get("Name", path.stem).strip()
    _validate_name(name)
    kind_name = unit_section.get("Type", "service").strip()
    if kind_name not in UNIT_KINDS:
        raise UnitCompileError(f"{path}: unknown unit type {kind_name!r}")
    unit = UnitDefinition(name=name, kind=UNIT_KINDS[kind_name])

    for key in EDGE_TYPES:
        values = _split_list(unit_section.get(key, ""))
        if len(values) > MAX_DEPENDENCIES_PER_TYPE:
            raise UnitCompileError(f"{path}: too many {key} dependencies")
        for value in values:
            _validate_name(value, key)
        unit.dependencies[key] = values

    critical_name = unit_section.get("CriticalAction", "none").strip()
    if critical_name not in CRITICAL_ACTIONS:
        raise UnitCompileError(f"{path}: unknown CriticalAction")
    unit.critical_action = CRITICAL_ACTIONS[critical_name]
    if unit.critical_action:
        unit.flags |= UNIT_FLAG_CRITICAL

    if unit.kind == UNIT_KINDS["service"]:
        if "Service" not in parser:
            raise UnitCompileError(f"{path}: service unit lacks [Service]")
        service = parser["Service"]
        unit.executable = service.get("Exec", "").strip()
        unit.argv = service.get("Argv", "").strip()
        _validate_ascii(unit.executable, "Exec", MAX_EXEC)
        _validate_ascii(unit.argv, "Argv", MAX_ARGV, allow_empty=True)
        service_type = service.get("Type", "notify").strip()
        restart = service.get("Restart", "no").strip()
        if service_type not in SERVICE_TYPES or restart not in RESTART_POLICIES:
            raise UnitCompileError(f"{path}: invalid service Type or Restart")
        unit.service_type = SERVICE_TYPES[service_type]
        unit.restart = RESTART_POLICIES[restart]
        unit.start_timeout_ms = _parse_uint(service, "StartTimeoutMs", 30000)
        unit.stop_timeout_ms = _parse_uint(service, "StopTimeoutMs", 30000)
        unit.watchdog_ms = _parse_uint(service, "WatchdogMs", 0)
        unit.restart_delay_ms = _parse_uint(service, "RestartDelayMs", 100)
        unit.restart_backoff_max_ms = _parse_uint(
            service, "RestartBackoffMaxMs", 5000)
        unit.start_limit_interval_ms = _parse_uint(
            service, "StartLimitIntervalMs", 10000)
        unit.start_limit_burst = _parse_uint(
            service, "StartLimitBurst", 5, 65535)
        unit.stable_ready_ms = _parse_uint(service, "StableReadyMs", 30000)
        if unit.start_timeout_ms == 0 or unit.stop_timeout_ms == 0 \
                or unit.start_limit_burst == 0:
            raise UnitCompileError(f"{path}: required service limits may not be zero")
        if unit.restart_backoff_max_ms \
                and unit.restart_backoff_max_ms < unit.restart_delay_ms:
            raise UnitCompileError(f"{path}: backoff cap is below initial delay")
    elif "Service" in parser:
        raise UnitCompileError(f"{path}: non-service unit has [Service]")

    if "Capabilities" in parser:
        unit.capabilities = _parse_capabilities(parser["Capabilities"])
    if "Filesystem" in parser:
        (unit.root_mode, unit.private_tmp, unit.root_name,
         unit.fs_rules) = _parse_filesystem(parser["Filesystem"])
    return unit


def _validate_graph(units: list[UnitDefinition]) -> list[tuple[int, int, int]]:
    by_name = {unit.name: index for index, unit in enumerate(units)}
    if len(by_name) != len(units):
        raise UnitCompileError("duplicate unit name")
    edges: list[tuple[int, int, int]] = []
    for source, unit in enumerate(units):
        for key, edge_type in EDGE_TYPES.items():
            for target_name in unit.dependencies[key]:
                if target_name not in by_name:
                    raise UnitCompileError(
                        f"{unit.name}: {key} references missing {target_name}")
                target = by_name[target_name]
                if target == source:
                    raise UnitCompileError(f"{unit.name}: self dependency")
                edges.append((source, target, edge_type))
    if len(edges) > MAX_EDGES:
        raise UnitCompileError("manifest has too many dependency edges")

    # Requires waits for readiness in Neva v1, so it participates in the same
    # cycle check as explicit After/Before ordering.
    successors: list[set[int]] = [set() for _ in units]
    indegree = [0] * len(units)
    for source, target, edge_type in edges:
        if edge_type == EDGE_TYPES["Before"]:
            before, after = source, target
        elif edge_type in {EDGE_TYPES["Requires"], EDGE_TYPES["After"]}:
            before, after = target, source
        else:
            continue
        if after not in successors[before]:
            successors[before].add(after)
            indegree[after] += 1
    ready = [index for index, count in enumerate(indegree) if count == 0]
    emitted = 0
    while ready:
        current = min(ready)
        ready.remove(current)
        emitted += 1
        for successor in sorted(successors[current]):
            indegree[successor] -= 1
            if indegree[successor] == 0:
                ready.append(successor)
    if emitted != len(units):
        raise UnitCompileError("ordering or hard-requirement cycle")
    return edges


def _pack_unit(unit: UnitDefinition, strings: StringTable) -> bytes:
    name_offset, name_length = strings.add(unit.name)
    exec_offset, exec_length = strings.add(unit.executable)
    argv_offset, argv_length = strings.add(unit.argv)
    root_offset, root_length = strings.add(unit.root_name)
    return struct.pack(
        "<IHBBIHHIHBBIIIIIIIHBBIHH",
        name_offset, name_length, unit.kind, unit.service_type,
        exec_offset, exec_length, unit.flags,
        argv_offset, argv_length, unit.restart, unit.critical_action,
        unit.start_timeout_ms, unit.stop_timeout_ms, unit.watchdog_ms,
        unit.restart_delay_ms, unit.restart_backoff_max_ms,
        unit.start_limit_interval_ms, unit.stable_ready_ms,
        unit.start_limit_burst, unit.root_mode, unit.private_tmp,
        root_offset, root_length, 0,
    )


def compile_manifest(paths: list[Path]) -> bytes:
    if not paths or len(paths) > MAX_UNITS:
        raise UnitCompileError("manifest must contain between 1 and 64 units")
    units = sorted((_load_unit(path) for path in paths), key=lambda unit: unit.name)
    edges = _validate_graph(units)
    strings = StringTable()

    unit_records = b"".join(_pack_unit(unit, strings) for unit in units)
    edge_records = b"".join(
        struct.pack("<HHB3x", source, target, edge_type)
        for source, target, edge_type in edges
    )

    capability_records = bytearray()
    fs_rule_records = bytearray()
    capability_count = 0
    fs_rule_count = 0
    for unit_index, unit in enumerate(units):
        for kind, flags, local, provider, rights in unit.capabilities:
            local_offset, local_length = strings.add(local)
            provider_offset, provider_length = strings.add(provider)
            capability_records.extend(struct.pack(
                "<HBBIHHIHHI",
                unit_index, kind, flags,
                local_offset, local_length, 0,
                provider_offset, provider_length, 0, rights,
            ))
            capability_count += 1
        for kind, flags, source, target, quota, rights in unit.fs_rules:
            source_offset, source_length = strings.add(source)
            target_offset, target_length = strings.add(target)
            fs_rule_records.extend(struct.pack(
                "<HBBIHHIHHQI",
                unit_index, kind, flags,
                source_offset, source_length, 0,
                target_offset, target_length, 0, quota, rights,
            ))
            fs_rule_count += 1

    if capability_count > MAX_CAPABILITIES or fs_rule_count > MAX_FS_RULES:
        raise UnitCompileError("manifest resource record limit exceeded")
    if len(strings.data) > MAX_STRING_BYTES:
        raise UnitCompileError("manifest string table limit exceeded")

    units_offset = HEADER_SIZE
    edges_offset = units_offset + len(unit_records)
    capabilities_offset = edges_offset + len(edge_records)
    fs_rules_offset = capabilities_offset + len(capability_records)
    strings_offset = fs_rules_offset + len(fs_rule_records)
    total_size = strings_offset + len(strings.data)
    header = struct.pack(
        "<IHHIIHHHHHHHHIIIIIIIIII",
        MAGIC, VERSION, HEADER_SIZE, total_size, 0,
        len(units), len(edges), capability_count, fs_rule_count,
        UNIT_SIZE, EDGE_SIZE, CAPABILITY_SIZE, FS_RULE_SIZE,
        len(strings.data), units_offset, edges_offset, capabilities_offset,
        fs_rules_offset, strings_offset, 0, 0, 0, 0,
    )
    if len(header) != HEADER_SIZE:
        raise AssertionError("manifest header layout drift")
    blob = bytearray(header)
    blob.extend(unit_records)
    blob.extend(edge_records)
    blob.extend(capability_records)
    blob.extend(fs_rule_records)
    blob.extend(strings.data)
    struct.pack_into("<I", blob, 12, zlib.crc32(blob) & 0xFFFFFFFF)
    return bytes(blob)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True)
    parser.add_argument("units", nargs="+")
    args = parser.parse_args()
    output = Path(args.output)
    try:
        blob = compile_manifest([Path(path) for path in args.units])
        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
                dir=output.parent, prefix=output.name + ".", delete=False) as temp:
            temp.write(blob)
            temp_path = Path(temp.name)
        temp_path.replace(output)
    except (OSError, UnitCompileError, UnicodeError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
