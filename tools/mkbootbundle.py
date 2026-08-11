#!/usr/bin/env python3
"""Build a canonical Item B boot-bundle image."""

from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import struct


MAGIC = 0x3142424E
VERSION = 1
HEADER_SIZE = 128
ENTRY_SIZE = 96
ALIGNMENT = 16
MAX_ARTIFACTS = 64
MAX_ARTIFACT_SIZE = 16 * 1024 * 1024
MAX_BUNDLE_SIZE = 64 * 1024 * 1024

KIND_BY_NAME = {"executable": 1, "manifest": 2, "data": 3}
FLAG_BY_NAME = {"required": 1, "recovery": 2}


def align_up(value: int) -> int:
    return (value + ALIGNMENT - 1) & ~(ALIGNMENT - 1)


def validate_name(name: str) -> bytes:
    try:
        encoded = name.encode("ascii")
    except UnicodeEncodeError as error:
        raise ValueError(f"artifact name is not ASCII: {name!r}") from error
    allowed = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"
    if not 1 <= len(encoded) <= 31 or any(byte not in allowed for byte in encoded):
        raise ValueError(f"invalid capability name: {name!r}")
    return encoded


def parse_flags(text: str) -> int:
    if text == "-":
        return 0
    result = 0
    for name in text.split(","):
        if name not in FLAG_BY_NAME:
            raise ValueError(f"unknown artifact flag: {name}")
        result |= FLAG_BY_NAME[name]
    return result


def descriptor_digest(header: bytearray, entries: bytes) -> bytes:
    canonical = bytearray(header)
    canonical[64:104] = bytes(40)
    return hashlib.sha256(canonical + entries).digest()


def decode_hex(value: str | None, size: int, label: str) -> bytes | None:
    if value is None:
        return None
    try:
        decoded = bytes.fromhex(value)
    except ValueError as error:
        raise ValueError(f"{label} is not hexadecimal") from error
    if len(decoded) != size:
        raise ValueError(f"{label} must be exactly {size} bytes")
    return decoded


def build_bundle(artifacts: list[tuple[str, str, str, Path]],
                 key_id: bytes | None, signature: bytes | None,
                 rollback_index: int) -> bytes:
    if not 1 <= len(artifacts) <= MAX_ARTIFACTS:
        raise ValueError("bundle must contain between 1 and 64 artifacts")

    decoded: list[tuple[bytes, int, int, bytes]] = []
    for name, kind_name, flags_text, path in artifacts:
        name_bytes = validate_name(name)
        if kind_name not in KIND_BY_NAME:
            raise ValueError(f"unknown artifact kind: {kind_name}")
        flags = parse_flags(flags_text)
        data = path.read_bytes()
        if len(data) > MAX_ARTIFACT_SIZE:
            raise ValueError(f"artifact exceeds 16 MiB: {name}")
        if not data and kind_name != "data":
            raise ValueError(f"empty executable or manifest: {name}")
        decoded.append((name_bytes, KIND_BY_NAME[kind_name], flags, data))

    decoded.sort(key=lambda item: item[0])
    if any(decoded[index - 1][0] == decoded[index][0]
           for index in range(1, len(decoded))):
        raise ValueError("artifact names must be unique")

    payload_offset = align_up(HEADER_SIZE + len(decoded) * ENTRY_SIZE)
    cursor = payload_offset
    entries = bytearray()
    payload = bytearray()
    for name, kind, flags, data in decoded:
        desired = cursor - payload_offset
        if len(payload) < desired:
            payload.extend(bytes(desired - len(payload)))
        name_field = name + bytes(32 - len(name))
        entries.extend(struct.pack(
            "<32sIIQQ32sQ", name_field, kind, flags, cursor, len(data),
            hashlib.sha256(data).digest(), 0,
        ))
        payload.extend(data)
        cursor = align_up(cursor + len(data))

    if (key_id is None) != (signature is None):
        raise ValueError("external key ID and signature must be supplied together")
    if key_id is not None and not any(key_id):
        raise ValueError("external key ID cannot be all zero")

    signature_offset = cursor
    if len(payload) < signature_offset - payload_offset:
        payload.extend(bytes(signature_offset - payload_offset - len(payload)))
    signature_block = b"" if key_id is None else key_id + signature
    external = bool(signature_block)
    if external and rollback_index <= 0:
        raise ValueError("external bundle rollback index must be nonzero")
    if not external and rollback_index != 0:
        raise ValueError("embedded bundle rollback index must be zero")
    total_size = signature_offset + len(signature_block)
    header = bytearray(struct.pack(
        "<IHHIIIIQQQQIIQ32sQQQ",
        MAGIC, VERSION, HEADER_SIZE, 1 if external else 0, len(decoded),
        ENTRY_SIZE, 1 if external else 0, total_size, HEADER_SIZE,
        payload_offset, signature_offset, len(signature_block), 1, 0,
        bytes(32), rollback_index, 0, 0,
    ))
    digest = descriptor_digest(header, entries)
    bundle_id = int.from_bytes(digest[:8], "little")
    if bundle_id == 0:
        raise ValueError("derived bundle identity is zero")
    struct.pack_into("<Q", header, 64, bundle_id)
    header[72:104] = digest

    result = bytes(header + entries)
    result += bytes(payload_offset - len(result))
    result += payload + signature_block
    if len(result) != total_size or len(result) > MAX_BUNDLE_SIZE:
        raise ValueError("bundle size or canonical offsets are invalid")
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--artifact", action="append", nargs=4,
        metavar=("NAME", "KIND", "FLAGS", "PATH"), required=True,
        help="add NAME with KIND executable|manifest|data and FLAGS or '-'",
    )
    parser.add_argument("--external-key-id")
    parser.add_argument("--external-signature")
    parser.add_argument("--rollback-index", type=int, default=0)
    args = parser.parse_args()
    artifacts = [
        (name, kind, flags, Path(path))
        for name, kind, flags, path in args.artifact
    ]
    key_id = decode_hex(args.external_key_id, 32, "external key ID")
    signature = decode_hex(args.external_signature, 64, "external signature")
    args.output.write_bytes(build_bundle(
        artifacts, key_id, signature, args.rollback_index,
    ))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
