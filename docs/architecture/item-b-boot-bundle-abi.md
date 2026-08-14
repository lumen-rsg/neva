# Item B Immutable Boot-Bundle ABI

Status: B0 binary format frozen and B2 embedded production path implemented
2026-08-11; external boot remains disabled without a platform trusted-key store

Audit source: `AUDIT.md`, architectural roadmap Item B

Shared format: `ports/boot_bundle.h`

Production validator: `core/boot_bundle_format.c`

Implementation plan: `docs/plans/item-b-services-filesystem-boundary.md`

## Scope and implementation status

This document freezes the bounded binary directory that supplies init and its
bootstrap artifacts without depending on a mounted filesystem. It fixes the
wire layout, canonical encoding, content identity, embedded and external trust
modes, signature transcript, rollback rule, validation order, ownership, and
terminal failures and the implemented B2 BootBundle/boot cutover boundary.

The freestanding validator is compiled into the kernel and is also exercised by
the host suite and sanitizer fuzz target. The production deterministic image
contains `init`, `manifest.base`, every service executable referenced by that
manifest, and the sealed `rescue` tool. The kernel proves exact generated-range
embedded provenance, validates the manifest-to-artifact closure, constructs a
`NEVA_OBJECT_BOOT_BUNDLE`, and loads only fixed init from it. Initd opens every
later bootstrap executable through the B1 capability-native spawn path.

This contract does not freeze the filesystem, namespace, mount-provider, or C6
pager protocols. Those remain separate B0 slices.

## Threat boundary

The validator treats every byte as hostile until the complete image passes. It
assumes truncated input, integer overflow, unaligned storage, duplicate or
path-like names, overlapping entries, hidden trailing bytes, digest substitution,
wrong trust-mode selection, unknown algorithms, untrusted signing keys, replayed
old signed bundles, and artifact mutation during validation.

A syntactically valid bundle is not automatically authentic:

- embedded trust is valid only for a linker-defined immutable range covered by
  the same authenticated delivery boundary as the kernel image;
- external trust requires a trusted-key Ed25519 verification callback and a
  platform rollback floor before any executable capability is published; and
- callers must retain immutable storage from validation through the last
  artifact reference. Validation of writable, attacker-mutable storage does not
  establish a durable identity.

SHA-256 detects content changes and binds the directory to artifact digests. It
does not replace the provenance requirement for an embedded image or the
signature requirement for an external image.

## Fixed limits and algorithms

| Property | V1 value |
| --- | ---: |
| Format version | 1 |
| Header bytes | 128 |
| Directory-entry bytes | 96 |
| Signature-block bytes | 96 |
| Artifact count | 1-64 |
| Capability-name bytes | 1-31 |
| Individual artifact bytes | 0-16 MiB |
| Complete bundle bytes | 128-64 MiB |
| Payload alignment | 16 bytes |
| Digest algorithm | SHA-256, value 1 |
| External signature | Ed25519, value 1 |

Only `DATA` may be empty. Executable and manifest entries must contain at least
one byte. Unknown flags, algorithms, kinds, or nonzero reserved fields fail
closed. Raising a limit requires a new format version rather than accepting a
larger v1 image.

## Canonical image layout

All integers are unsigned little-endian wire values. Parsers decode fields
bytewise and do not cast untrusted storage to the C structures.

```text
offset 0
  NevaBootBundleHeaderV1       128 bytes
  NevaBootBundleEntryV1[]      artifact_count * 96 bytes
  zero alignment padding       to 16 bytes
  artifact payloads            directory order, each followed by zero padding
  optional signature block     exactly 96 bytes for external trust
offset total_size
```

`entries_offset` is exactly 128. `payload_offset` is the aligned end of the
directory. The first artifact begins at `payload_offset`; every later artifact
begins at the aligned end of the previous artifact. `signature_offset` is the
aligned end of the last artifact. Every alignment byte is zero. There are no
gaps, aliases, overlaps, alternate orderings, or trailing bytes.

### Header

| Offset | Bytes | Field | Rule |
| ---: | ---: | --- | --- |
| 0 | 4 | `magic` | `0x3142424e` (`NBB1`) |
| 4 | 2 | `version` | 1 |
| 6 | 2 | `header_size` | 128 |
| 8 | 4 | `flags` | zero, or `EXTERNAL` only |
| 12 | 4 | `artifact_count` | 1-64 |
| 16 | 4 | `entry_size` | 96 |
| 20 | 4 | `signature_algorithm` | `NONE` or `ED25519` as required by trust mode |
| 24 | 8 | `total_size` | exact caller buffer size |
| 32 | 8 | `entries_offset` | 128 |
| 40 | 8 | `payload_offset` | canonical aligned directory end |
| 48 | 8 | `signature_offset` | canonical aligned payload end |
| 56 | 4 | `signature_size` | zero or 96 |
| 60 | 4 | `digest_algorithm` | `SHA256` |
| 64 | 8 | `bundle_id` | first eight digest bytes interpreted little-endian; nonzero |
| 72 | 32 | `descriptor_sha256` | canonical descriptor digest |
| 104 | 8 | `rollback_index` | zero embedded; nonzero external |
| 112 | 16 | reserved | zero |

The descriptor digest is SHA-256 over the complete 128-byte header with bytes
64 through 103 replaced by zero, followed immediately by the canonical entry
array. It therefore binds flags, algorithms, sizes, offsets, rollback index,
names, kinds, artifact flags, payload ranges, and every artifact digest. The
derived 64-bit `bundle_id` is diagnostic stable identity only; the full digest
is authoritative for integrity and authentication.

### Directory entries

| Offset | Bytes | Field | Rule |
| ---: | ---: | --- | --- |
| 0 | 32 | `name` | NUL-terminated canonical capability name; unused bytes zero |
| 32 | 4 | `kind` | `EXECUTABLE=1`, `MANIFEST=2`, or `DATA=3` |
| 36 | 4 | `flags` | `REQUIRED`, `RECOVERY`, or both |
| 40 | 8 | `data_offset` | canonical payload position |
| 48 | 8 | `data_size` | exact artifact bytes |
| 56 | 32 | `sha256` | SHA-256 of exactly the artifact bytes |
| 88 | 8 | reserved | zero |

Names use only `[A-Za-z0-9._-]`, are labels rather than paths, and are sorted by
unsigned ASCII byte order. Sorting is strict, so duplicate names are impossible.
No lookup falls through to ramfs, a mounted provider, or another bundle.

`REQUIRED` means that failure to validate or expose the entry makes the boot
profile invalid. `RECOVERY` means recovery mode may retain the entry after
normal-only artifacts are dropped. These flags do not grant read or execute
authority; the BootBundle method and caller rights remain authoritative.

The B2 production profile has exactly seven entries: required recovery artifacts
`init`, `manifest.base`, `authd`, `compositord`, `provisiond`, and `shell`, plus
the recovery-only `rescue` executable. Every required bootstrap unit referenced
by the manifest must resolve to a matching bundle entry of the declared kind
before init is spawned. Additional data and recovery tools are permitted by the
format within its fixed count and size bounds, but the current production-profile
validator deliberately rejects them. A separate two-entry external-mode image is
retained only as a host conformance fixture.

## Authentication and rollback

### Kernel-embedded mode

An embedded bundle has flags zero, signature algorithm `NONE`, signature size
zero, rollback index zero, and `signature_offset == total_size`. The caller may
select `NEVA_BOOT_TRUST_EMBEDDED` only after proving the buffer is the exact
linker-owned, read-only bundle range in the authenticated kernel image. Passing
an arbitrary ramfs file or boot-loader buffer as embedded is an authority bug.

The descriptor and per-artifact digests still validate corruption and build
drift. They cannot authenticate attacker-supplied bytes because an attacker can
recompute them.

### External mode

An external bundle sets only `EXTERNAL`, uses Ed25519, has a 96-byte signature
block, and carries a nonzero rollback index. The signature block is:

```text
key_id[32]       SHA-256 of the exact trusted raw 32-byte Ed25519 public key
signature[64]    Ed25519 signature over descriptor_sha256[32]
```

The verifier selects a configured boot key by `key_id`, verifies the signature
over exactly the 32 descriptor-digest bytes, and rejects an unknown, disabled,
or revoked key. Key selection and signature comparison must not publish partial
bundle state. V1 does not accept unsigned external input or an alternate
algorithm.

Before signature verification, the validator rejects a rollback index below the
caller-supplied platform floor. A successful boot may advance that protected
floor only after the selected bundle reaches the platform's defined commit
point. A signature alone does not prevent replay of an older correctly signed
bundle. If the platform has no durable rollback state, boot policy must pin the
exact expected descriptor digest and document that limitation before enabling
external bundles.

The repository does not yet contain an Ed25519 implementation or a trusted-key
store. Consequently no external bundle may enter the production boot path. The
host fixture uses a test verifier solely to exercise callback, trust-mode, and
rollback behavior; it is not cryptographic evidence.

## Validation, publication, and failure

Validation is allocation-free and bounded by 64 directory records plus 64 MiB
of hashing. It performs these steps in order:

1. reject null pointers, impossible size, trust mode, header, flags, algorithms,
   offsets, count, reserved bytes, and rollback policy;
2. validate the strictly sorted directory, exact payload placement, zero padding,
   kinds, flags, limits, and every artifact digest;
3. recompute the descriptor digest and derived bundle ID;
4. for external mode, verify the nonzero key ID and detached signature; and
5. publish the immutable view only after every check succeeds.

Failure publishes no view and no artifact pointer. Structural errors return
`INVALID_ARGUMENT` or `LIMIT_REACHED`, digest mismatch returns `IO`, and wrong
trust, rollback, key, or signature returns `ACCESS_DENIED`. Unsupported future
formats fail rather than being interpreted as v1.

The validator holds no kernel lock and performs no allocation, IPC, filesystem
operation, block I/O, or service call. A future loader may read external bytes
into staging storage before validation, but it must not hold the block, VM,
capability, scheduler, or service-port lock while hashing or verifying. Storage
becomes immutable before validation and remains pinned until the BootBundle and
all artifact objects release their references.

## BootBundle object bridge

The B1 object allocation and methods in `ports/service.h` remain unchanged:

- `OPEN_EXECUTABLE` accepts only an `EXECUTABLE` entry and returns immutable
  content bounded by `READ | RPC | EXECUTE | EXECUTE_MAP`;
- `OPEN_MANIFEST` accepts only a `MANIFEST` entry and returns immutable
  `READ | RPC` content;
- `LIST` returns the already-validated name, kind, flags, size, and artifact
  digest without exposing header or unchecked storage; and
- `VERIFY` returns the full descriptor digest, derived bundle ID, count, and
  trust result recorded at construction.

Method rights are ceilings. The returned artifact handle receives the
intersection of method policy, caller authority, and immutable entry kind. A
name cannot select an object outside the validated directory, and an executable
entry cannot be reopened as writable data.

Construction is transactional: validate bytes and provenance, reserve the
BootBundle object and backing-storage reference, enforce the production profile,
then publish the first handle. Any failure releases staging storage outside the
capability lock and leaves no global registry, handle, executable mapping, or
partial bundle object.

## Acceptance evidence and remaining work

This slice is frozen when:

- the shared layout assertions and freestanding validator build warning-clean;
- host tests accept canonical embedded and callback-verified external fixtures,
  reject cross-mode trust, rollback, signature, size, name, and content failures,
  and prove that failure leaves an empty view;
- the sanitizer campaign mutates both arbitrary input and a known-valid image;
- deterministic tooling emits the same build fixture in isolated builds; and
- the strict build and current QEMU matrix show no regression.

B0 and B2 are closed. The production embedded path constructs the object,
enforces the complete manifest profile, removes ordinary ramfs lookup from init
and service bootstrap, and has dedicated corrupt-content and init-death recovery
boots. External input remains categorically unavailable: host validation covers
wrong trust mode, unknown key callback, signature failure, and rollback rejection,
but enabling an external boot source still requires a platform Ed25519 trusted-key
store and protected rollback floor. B5/B6 now consume the verified manifest and
bundle through the EL0 filesystem, namespace, and eager PagerFile bridge; the C6
VM-object pager remains separately deferred.
