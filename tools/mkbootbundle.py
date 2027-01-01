#!/usr/bin/env python3
"""Build, sign, keygen, and verify canonical Item B boot-bundle images."""

from __future__ import annotations

import argparse
import base64
import hashlib
import hmac
import os
from pathlib import Path
import secrets
import struct
import subprocess
import sys
import tempfile


MAGIC = 0x3142424E
VERSION = 1
HEADER_SIZE = 128
ENTRY_SIZE = 96
SIGNATURE_BLOCK_SIZE = 96
KEY_ID_SIZE = 32
ED25519_PUBLIC_KEY_SIZE = 32
ED25519_SIGNATURE_SIZE = 64
ALIGNMENT = 16
MAX_ARTIFACTS = 64
MAX_ARTIFACT_SIZE = 16 * 1024 * 1024
MAX_BUNDLE_SIZE = 64 * 1024 * 1024

FLAG_EXTERNAL = 1
DIGEST_ALG_SHA256 = 1
SIG_ALG_NONE = 0
SIG_ALG_ED25519 = 1

# RFC 8410 SubjectPublicKeyInfo DER prefix for raw 32-byte Ed25519 public keys.
ED25519_SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")

KIND_BY_NAME = {"executable": 1, "manifest": 2, "data": 3}
FLAG_BY_NAME = {"required": 1, "recovery": 2}
ARTIFACT_FLAGS_MASK = 3
ALLOWED_NAME_BYTES = set(
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"
)


def align_up(value: int) -> int:
    return (value + ALIGNMENT - 1) & ~(ALIGNMENT - 1)


def validate_name(name: str) -> bytes:
    try:
        encoded = name.encode("ascii")
    except UnicodeEncodeError as error:
        raise ValueError(f"artifact name is not ASCII: {name!r}") from error
    if not 1 <= len(encoded) <= 31 or any(
        byte not in ALLOWED_NAME_BYTES for byte in encoded
    ):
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


def descriptor_digest(header: bytearray | bytes, entries: bytes) -> bytes:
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


def _run_openssl(args: list[str], *, input_bytes: bytes | None = None) -> bytes:
    try:
        proc = subprocess.run(
            ["openssl", *args],
            input=input_bytes,
            capture_output=True,
            check=False,
        )
    except FileNotFoundError as error:
        raise RuntimeError(
            "openssl CLI is required for Ed25519 keygen/signing/verification"
        ) from error
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(
            f"openssl {' '.join(args[:2])} failed (exit {proc.returncode})"
            + (f": {detail}" if detail else "")
        )
    return proc.stdout


def _extract_raw_ed25519_from_spki(spki_der: bytes) -> bytes:
    expected_len = len(ED25519_SPKI_PREFIX) + ED25519_PUBLIC_KEY_SIZE
    if len(spki_der) != expected_len or not spki_der.startswith(
        ED25519_SPKI_PREFIX
    ):
        raise ValueError("key is not a canonical Ed25519 key")
    return spki_der[len(ED25519_SPKI_PREFIX) :]


def ed25519_key_id(raw_pub: bytes) -> bytes:
    if len(raw_pub) != ED25519_PUBLIC_KEY_SIZE:
        raise ValueError("Ed25519 public key must be exactly 32 bytes")
    return hashlib.sha256(raw_pub).digest()


def derive_ed25519_pubkey_from_pem(priv_pem: bytes) -> bytes:
    spki_der = _run_openssl(
        ["pkey", "-pubout", "-outform", "DER"], input_bytes=priv_pem
    )
    return _extract_raw_ed25519_from_spki(spki_der)


def derive_ed25519_pubkey_from_priv_file(priv_path: Path) -> bytes:
    if not priv_path.is_file():
        raise ValueError(f"private key file does not exist: {priv_path}")
    spki_der = _run_openssl(
        ["pkey", "-in", str(priv_path), "-pubout", "-outform", "DER"]
    )
    return _extract_raw_ed25519_from_spki(spki_der)


def ed25519_sign_digest(priv_path: Path, digest: bytes) -> bytes:
    if len(digest) != 32:
        raise ValueError("descriptor digest must be 32 bytes")
    with tempfile.TemporaryDirectory(prefix="neva-mkbb-") as tmpdir:
        tmp = Path(tmpdir)
        msg_path = tmp / "descriptor.sha256"
        sig_path = tmp / "signature.bin"
        msg_path.write_bytes(digest)
        _run_openssl([
            "pkeyutl",
            "-sign",
            "-inkey",
            str(priv_path),
            "-rawin",
            "-in",
            str(msg_path),
            "-out",
            str(sig_path),
        ])
        signature = sig_path.read_bytes()
    if len(signature) != ED25519_SIGNATURE_SIZE:
        raise RuntimeError(
            f"unexpected Ed25519 signature length: {len(signature)}"
        )
    return signature


def ed25519_verify_digest(
    raw_pub: bytes, digest: bytes, signature: bytes
) -> bool:
    if (
        len(raw_pub) != ED25519_PUBLIC_KEY_SIZE
        or len(digest) != 32
        or len(signature) != ED25519_SIGNATURE_SIZE
    ):
        return False
    spki_der = ED25519_SPKI_PREFIX + raw_pub
    with tempfile.TemporaryDirectory(prefix="neva-mkbb-") as tmpdir:
        tmp = Path(tmpdir)
        pub_path = tmp / "pub.der"
        msg_path = tmp / "descriptor.sha256"
        sig_path = tmp / "signature.bin"
        pub_path.write_bytes(spki_der)
        msg_path.write_bytes(digest)
        sig_path.write_bytes(signature)
        try:
            proc = subprocess.run(
                [
                    "openssl",
                    "pkeyutl",
                    "-verify",
                    "-pubin",
                    "-keyform",
                    "DER",
                    "-inkey",
                    str(pub_path),
                    "-rawin",
                    "-in",
                    str(msg_path),
                    "-sigfile",
                    str(sig_path),
                ],
                capture_output=True,
                check=False,
            )
        except FileNotFoundError as error:
            raise RuntimeError(
                "openssl CLI is required for Ed25519 verification"
            ) from error
    return proc.returncode == 0


def _decode_ed25519_b64(token: str) -> bytes:
    if not token.startswith("ed25519:"):
        raise ValueError("public key token must start with 'ed25519:'")
    encoded = token[len("ed25519:") :]
    try:
        raw = base64.b64decode(encoded, validate=True)
    except ValueError as error:
        raise ValueError("invalid base64 in Ed25519 public key") from error
    if len(raw) != ED25519_PUBLIC_KEY_SIZE:
        raise ValueError("Ed25519 public key must decode to exactly 32 bytes")
    return raw


def load_public_key(spec: str) -> tuple[bytes, bytes]:
    """Load (raw_pub_32, key_id_32) from inline ed25519:<b64>, pub.txt, or PEM."""
    if spec.startswith("ed25519:"):
        raw_pub = _decode_ed25519_b64(spec.strip())
        return raw_pub, ed25519_key_id(raw_pub)

    path = Path(spec)
    if not path.is_file():
        raise ValueError(f"public key file not found: {spec}")
    raw_bytes = path.read_bytes()
    if b"-----BEGIN PUBLIC KEY-----" in raw_bytes:
        spki_der = _run_openssl(
            ["pkey", "-pubin", "-inform", "PEM", "-outform", "DER"],
            input_bytes=raw_bytes,
        )
        raw_pub = _extract_raw_ed25519_from_spki(spki_der)
        return raw_pub, ed25519_key_id(raw_pub)

    text = raw_bytes.decode("utf-8")
    raw_pub: bytes | None = None
    declared_key_id: bytes | None = None
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        for token in stripped.split():
            if token.startswith("ed25519:"):
                if raw_pub is not None:
                    raise ValueError("duplicate ed25519 public key entry")
                raw_pub = _decode_ed25519_b64(token)
            elif token.startswith("key_id:") or token.startswith("key_id="):
                hex_part = token.split(":", 1)[1] if ":" in token else token.split("=", 1)[1]
                declared_key_id = decode_hex(hex_part, KEY_ID_SIZE, "key_id")
    if raw_pub is None:
        raise ValueError(f"no 'ed25519:<b64>' key found in {path}")
    computed_key_id = ed25519_key_id(raw_pub)
    if declared_key_id is not None and not hmac.compare_digest(
        declared_key_id, computed_key_id
    ):
        raise ValueError("key_id in public key file does not match SHA-256(public_key)")
    return raw_pub, computed_key_id


def _atomic_write_bytes(
    path: Path, data: bytes, mode: int, *, force: bool
) -> None:
    if not force and (path.exists() or path.is_symlink()):
        raise FileExistsError(
            f"refusing to overwrite existing file without --force: {path}"
        )
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = path.parent / (
        f".{path.name}.{os.getpid()}.{secrets.token_hex(8)}.tmp"
    )
    fd = os.open(tmp_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    try:
        os.fchmod(fd, mode)
        view = memoryview(data)
        written = 0
        while written < len(data):
            chunk = os.write(fd, view[written:])
            if chunk <= 0:
                raise OSError("short write while creating output file")
            written += chunk
        os.fsync(fd)
    except Exception:
        os.close(fd)
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise
    os.close(fd)

    try:
        if force:
            os.replace(tmp_path, path)
        else:
            os.link(tmp_path, path)
            os.unlink(tmp_path)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def _format_c_byte_array(data: bytes, indent: str = "            ") -> str:
    lines: list[str] = []
    for offset in range(0, len(data), 8):
        chunk = data[offset : offset + 8]
        formatted = ", ".join(f"0x{byte:02x}U" for byte in chunk)
        lines.append(f"{indent}{formatted},")
    return "\n".join(lines)


def format_keystore_header(raw_pub: bytes, key_id: bytes) -> str:
    pub_b64 = base64.b64encode(raw_pub).decode("ascii")
    return (
        "#pragma once\n"
        "// Generated by tools/mkbootbundle.py --keygen. Do not edit by hand.\n"
        f"// Public key: ed25519:{pub_b64}\n"
        f"// Key ID (SHA-256): {key_id.hex()}\n"
        "\n"
        '#include "boot_bundle_format.h"\n'
        "\n"
        "static const NevaBootTrustedKey neva_boot_trusted_keys[] = {\n"
        "    {\n"
        "        .key_id = {\n"
        f"{_format_c_byte_array(key_id)}\n"
        "        },\n"
        "        .public_key = {\n"
        f"{_format_c_byte_array(raw_pub)}\n"
        "        },\n"
        "        .flags = NEVA_BOOT_TRUSTED_KEY_ACTIVE,\n"
        "    },\n"
        "};\n"
        "\n"
        "static const NevaBootKeyStore neva_boot_key_store = {\n"
        "    .keys = neva_boot_trusted_keys,\n"
        "    .key_count = sizeof(neva_boot_trusted_keys)\n"
        "        / sizeof(neva_boot_trusted_keys[0]),\n"
        "};\n"
    )


def run_keygen(
    priv_path: Path,
    pub_path: Path,
    header_path: Path | None,
    *,
    force: bool,
) -> int:
    targets = [priv_path, pub_path]
    if header_path is not None:
        targets.append(header_path)
    if not force:
        for target in targets:
            if target.exists() or target.is_symlink():
                raise FileExistsError(
                    f"refusing to overwrite existing file without --force: {target}"
                )

    priv_pem = _run_openssl(["genpkey", "-algorithm", "Ed25519"])
    raw_pub = derive_ed25519_pubkey_from_pem(priv_pem)
    key_id = ed25519_key_id(raw_pub)
    if not any(key_id):
        raise RuntimeError("derived key_id is unexpectedly all zero")

    pub_b64 = base64.b64encode(raw_pub).decode("ascii")
    key_id_hex = key_id.hex()
    pub_text = f"ed25519:{pub_b64}\nkey_id:{key_id_hex}\n".encode("ascii")

    _atomic_write_bytes(priv_path, priv_pem, 0o600, force=force)
    _atomic_write_bytes(pub_path, pub_text, 0o644, force=force)
    if header_path is not None:
        header_text = format_keystore_header(raw_pub, key_id).encode("ascii")
        _atomic_write_bytes(header_path, header_text, 0o644, force=force)

    print(f"ed25519:{pub_b64}")
    print(f"key_id:{key_id_hex}")
    return 0


def build_bundle(
    artifacts: list[tuple[str, str, str, Path]],
    key_id: bytes | None,
    signature: bytes | None,
    rollback_index: int,
    *,
    sign_key: Path | None = None,
) -> bytes:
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
    if any(
        decoded[index - 1][0] == decoded[index][0]
        for index in range(1, len(decoded))
    ):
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
            "<32sIIQQ32sQ",
            name_field,
            kind,
            flags,
            cursor,
            len(data),
            hashlib.sha256(data).digest(),
            0,
        ))
        payload.extend(data)
        cursor = align_up(cursor + len(data))

    if sign_key is not None:
        if key_id is not None or signature is not None:
            raise ValueError(
                "--sign-key cannot be combined with --external-key-id or --external-signature"
            )
        if rollback_index <= 0:
            raise ValueError("external signed bundle requires --rollback-index > 0")
        raw_pub = derive_ed25519_pubkey_from_priv_file(sign_key)
        key_id = ed25519_key_id(raw_pub)
        if not any(key_id):
            raise ValueError("external key ID cannot be all zero")
        external = True
        sig_size = SIGNATURE_BLOCK_SIZE
    else:
        if (key_id is None) != (signature is None):
            raise ValueError("external key ID and signature must be supplied together")
        if key_id is not None and not any(key_id):
            raise ValueError("external key ID cannot be all zero")
        external = key_id is not None
        sig_size = SIGNATURE_BLOCK_SIZE if external else 0
        if external and rollback_index <= 0:
            raise ValueError("external bundle rollback index must be nonzero")
        if not external and rollback_index != 0:
            raise ValueError("embedded bundle rollback index must be zero")

    signature_offset = cursor
    if len(payload) < signature_offset - payload_offset:
        payload.extend(bytes(signature_offset - payload_offset - len(payload)))

    total_size = signature_offset + sig_size
    header = bytearray(struct.pack(
        "<IHHIIIIQQQQIIQ32sQQQ",
        MAGIC,
        VERSION,
        HEADER_SIZE,
        FLAG_EXTERNAL if external else 0,
        len(decoded),
        ENTRY_SIZE,
        SIG_ALG_ED25519 if external else SIG_ALG_NONE,
        total_size,
        HEADER_SIZE,
        payload_offset,
        signature_offset,
        sig_size,
        DIGEST_ALG_SHA256,
        0,
        bytes(32),
        rollback_index,
        0,
        0,
    ))
    digest = descriptor_digest(header, entries)
    bundle_id = int.from_bytes(digest[:8], "little")
    if bundle_id == 0:
        raise ValueError("derived bundle identity is zero")
    struct.pack_into("<Q", header, 64, bundle_id)
    header[72:104] = digest

    if sign_key is not None:
        assert key_id is not None
        signature = ed25519_sign_digest(sign_key, digest)
        signature_block = key_id + signature
    elif external:
        assert key_id is not None and signature is not None
        signature_block = key_id + signature
    else:
        signature_block = b""

    result = bytes(header + entries)
    result += bytes(payload_offset - len(result))
    result += payload + signature_block
    if len(result) != total_size or len(result) > MAX_BUNDLE_SIZE:
        raise ValueError("bundle size or canonical offsets are invalid")
    return result


def verify_bundle_bytes(
    data: bytes, raw_pub: bytes, *, min_rollback_index: int = 1
) -> tuple[int, int, bytes]:
    """Validate canonical external BootBundle layout, hashes, and Ed25519 signature."""
    if len(data) < HEADER_SIZE or len(data) > MAX_BUNDLE_SIZE:
        raise ValueError("bundle size out of bounds")

    (
        magic,
        version,
        header_size,
        flags,
        artifact_count,
        entry_size,
        sig_alg,
        total_size,
        entries_offset,
        payload_offset,
        signature_offset,
        signature_size,
        digest_alg,
        bundle_id,
        stored_digest,
        rollback_index,
        reserved0,
        reserved1,
    ) = struct.unpack_from("<IHHIIIIQQQQIIQ32sQQQ", data, 0)

    if (
        magic != MAGIC
        or version != VERSION
        or header_size != HEADER_SIZE
        or entry_size != ENTRY_SIZE
        or total_size != len(data)
        or entries_offset != HEADER_SIZE
        or digest_alg != DIGEST_ALG_SHA256
        or bundle_id == 0
        or reserved0 != 0
        or reserved1 != 0
    ):
        raise ValueError("invalid BootBundle header fields")
    if not 1 <= artifact_count <= MAX_ARTIFACTS:
        raise ValueError("invalid BootBundle artifact count")

    entries_end = HEADER_SIZE + artifact_count * ENTRY_SIZE
    if (
        payload_offset != align_up(entries_end)
        or signature_offset < payload_offset
        or signature_offset > len(data)
        or any(data[entries_end:payload_offset])
    ):
        raise ValueError("noncanonical BootBundle header offsets or padding")

    floor = max(1, min_rollback_index)
    if (
        flags != FLAG_EXTERNAL
        or sig_alg != SIG_ALG_ED25519
        or signature_size != SIGNATURE_BLOCK_SIZE
        or len(data) - signature_offset != SIGNATURE_BLOCK_SIZE
        or rollback_index < floor
    ):
        raise ValueError("bundle does not satisfy external trust/rollback policy")

    expected_offset = payload_offset
    prior_name: bytes | None = None
    for index in range(artifact_count):
        offset = HEADER_SIZE + index * ENTRY_SIZE
        (
            name_field,
            kind,
            entry_flags,
            data_offset,
            data_size,
            entry_sha256,
            entry_reserved,
        ) = struct.unpack_from("<32sIIQQ32sQ", data, offset)

        nul_idx = name_field.find(b"\x00")
        if (
            nul_idx <= 0
            or any(name_field[nul_idx:])
            or any(byte not in ALLOWED_NAME_BYTES for byte in name_field[:nul_idx])
        ):
            raise ValueError(f"invalid artifact name at index {index}")
        if prior_name is not None and name_field <= prior_name:
            raise ValueError("artifact entries are not strictly sorted by name")
        prior_name = name_field

        if (
            kind not in (1, 2, 3)
            or (entry_flags & ~ARTIFACT_FLAGS_MASK) != 0
            or data_size > MAX_ARTIFACT_SIZE
            or (data_size == 0 and kind != 3)
            or data_offset != expected_offset
            or data_size > signature_offset - data_offset
            or entry_reserved != 0
        ):
            raise ValueError(f"invalid artifact entry at index {index}")

        actual_sha = hashlib.sha256(
            data[data_offset : data_offset + data_size]
        ).digest()
        if not hmac.compare_digest(actual_sha, entry_sha256):
            raise ValueError(f"artifact SHA-256 mismatch at index {index}")

        data_end = data_offset + data_size
        expected_offset = align_up(data_end)
        if expected_offset > signature_offset or any(
            data[data_end:expected_offset]
        ):
            raise ValueError(f"invalid artifact alignment/padding at index {index}")

    if expected_offset != signature_offset:
        raise ValueError("trailing bytes before signature block")

    entries_bytes = data[HEADER_SIZE:entries_end]
    computed_digest = descriptor_digest(data[:HEADER_SIZE], entries_bytes)
    if not hmac.compare_digest(computed_digest, stored_digest) or (
        int.from_bytes(computed_digest[:8], "little") != bundle_id
    ):
        raise ValueError("descriptor SHA-256 or bundle_id mismatch")

    sig_key_id = data[signature_offset : signature_offset + KEY_ID_SIZE]
    sig_bytes = data[
        signature_offset + KEY_ID_SIZE : signature_offset + SIGNATURE_BLOCK_SIZE
    ]
    expected_key_id = ed25519_key_id(raw_pub)
    if not any(sig_key_id) or not hmac.compare_digest(
        sig_key_id, expected_key_id
    ):
        raise ValueError("bundle key_id does not match provided public key")

    if not ed25519_verify_digest(raw_pub, computed_digest, sig_bytes):
        raise ValueError("Ed25519 signature verification failed")

    return bundle_id, rollback_index, computed_digest


def main(argv: list[str] | None = None) -> int:
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    if raw_argv and raw_argv[0] == "keygen":
        raw_argv = ["--keygen", *raw_argv[1:]]

    parser = argparse.ArgumentParser()
    parser.add_argument(
        "bundle",
        nargs="?",
        type=Path,
        help="existing bundle path when using --verify-pub standalone",
    )
    parser.add_argument("--output", type=Path)
    parser.add_argument("--input", "--bundle", dest="input_bundle", type=Path)
    parser.add_argument(
        "--artifact",
        action="append",
        nargs=4,
        metavar=("NAME", "KIND", "FLAGS", "PATH"),
        help="add NAME with KIND executable|manifest|data and FLAGS or '-'",
    )
    parser.add_argument("--external-key-id")
    parser.add_argument("--external-signature")
    parser.add_argument(
        "--sign-key",
        type=Path,
        help="sign an external bundle with an Ed25519 private PEM key",
    )
    parser.add_argument("--rollback-index", type=int, default=0)
    parser.add_argument("--min-rollback-index", type=int, default=1)
    parser.add_argument(
        "--verify-pub",
        help="verify an external bundle using ed25519:<b64>, pub.txt, or PEM",
    )
    parser.add_argument(
        "--keygen",
        action="store_true",
        help="generate an Ed25519 signing keypair (mode 0600 private key)",
    )
    parser.add_argument("--priv", type=Path, help="private PEM output path for --keygen")
    parser.add_argument("--pub", type=Path, help="public key output path for --keygen")
    parser.add_argument(
        "--emit-header",
        type=Path,
        help="optional C NevaBootKeyStore header output path for --keygen",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="allow overwriting existing key files in --keygen mode",
    )
    args = parser.parse_args(raw_argv)

    try:
        if args.keygen:
            if (
                args.output is not None
                or args.artifact
                or args.sign_key is not None
                or args.external_key_id is not None
                or args.external_signature is not None
                or args.verify_pub is not None
                or args.bundle is not None
                or args.input_bundle is not None
            ):
                parser.error("--keygen cannot be combined with bundle build/verify flags")
            if args.priv is None or args.pub is None:
                parser.error("--keygen requires --priv and --pub")
            return run_keygen(
                args.priv, args.pub, args.emit_header, force=args.force
            )

        if args.verify_pub is not None and not args.artifact:
            if (
                args.sign_key is not None
                or args.external_key_id is not None
                or args.external_signature is not None
                or args.priv is not None
                or args.pub is not None
                or args.emit_header is not None
            ):
                parser.error("standalone --verify-pub cannot be combined with keygen/sign flags")
            candidates = [
                p for p in (args.bundle, args.input_bundle, args.output) if p is not None
            ]
            if len(candidates) != 1:
                parser.error(
                    "standalone --verify-pub requires exactly one bundle path "
                    "(positional, --input/--bundle, or --output)"
                )
            raw_pub, _ = load_public_key(args.verify_pub)
            floor = max(1, args.min_rollback_index, args.rollback_index)
            bundle_id, rollback_index, _ = verify_bundle_bytes(
                candidates[0].read_bytes(), raw_pub, min_rollback_index=floor
            )
            print(
                f"verified: bundle_id=0x{bundle_id:016x} rollback_index={rollback_index}"
            )
            return 0

        if args.priv is not None or args.pub is not None or args.emit_header is not None or args.force:
            parser.error("--priv/--pub/--emit-header/--force require --keygen")
        if args.bundle is not None or args.input_bundle is not None:
            parser.error("positional/--input bundle path is only valid with standalone --verify-pub")
        if args.output is None or not args.artifact:
            parser.error("bundle creation requires --output and at least one --artifact")

        artifacts = [
            (name, kind, flags, Path(path))
            for name, kind, flags, path in args.artifact
        ]
        key_id = decode_hex(args.external_key_id, KEY_ID_SIZE, "external key ID")
        signature = decode_hex(
            args.external_signature, ED25519_SIGNATURE_SIZE, "external signature"
        )
        bundle_bytes = build_bundle(
            artifacts,
            key_id,
            signature,
            args.rollback_index,
            sign_key=args.sign_key,
        )
        if args.verify_pub is not None:
            raw_pub, _ = load_public_key(args.verify_pub)
            verify_bundle_bytes(
                bundle_bytes,
                raw_pub,
                min_rollback_index=max(1, args.min_rollback_index, args.rollback_index),
            )
        args.output.write_bytes(bundle_bytes)
        return 0
    except (ValueError, FileExistsError, OSError, RuntimeError) as error:
        print(f"mkbootbundle: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
