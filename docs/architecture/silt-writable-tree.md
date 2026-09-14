# Silt writable tree and file utilities

Silt's SD profile supports a persistent directory tree below the session's
existing `/var/lib/shell` grant. System files remain immutable. This adds no
ambient filesystem lookup and changes neither namespace grants nor block-device
ownership: Silt libc resolves its supplied namespace capability, `vfsd` delegates
Directory/RemoteFile capabilities, and EL0 `fsd` journals through EL0 `blockd`.

## Current limits

- 16 live entries total, with at most eight regular files of 8192 bytes each.
  Names are printable ASCII, at most 31 bytes; directories may be nested within
  the namespace's existing depth/path bounds.
- The separate legacy 8 KiB state file and its journal remain readable/writable.
  Existing state can be preserved during an image update. All new creates on
  an expanded image use the new tree, including the first top-level file.
- Seeded files/directories cannot be removed or overwritten by this extension.
  No symlinks, hard links, rename, executable mappings, or mmap of new tree files.
- Removed objects become stale immediately, including already-open handles.
  This is a bounded capability filesystem, not POSIX unlink lifetime semantics.
- `/tmp` retains its prior private, volatile one-file implementation. Use the
  persistent state grant for the new directory and multi-file operations.
- The SD root partition is still 8 MiB. This is a bounded writable layer over
  the packaged NevFS tree; it does not allocate the remaining 32 GB card space.

## Media and recovery

`tools/mknevfs.py --writable-tree` reserves 80 journal blocks instead of the
legacy 16. Silt's manifest selects this explicitly. The ordinary Neva formatter
and images keep their original layout; `fsd` only enables the extension when
both the superblock and allocation bitmap place the reserved area before block
83. Installing the new rootfs is necessary; an old 16-block image is not grown
in place.

Root-relative sectors 24–58 retain the legacy journal. The new tree uses sector
64 as its commit header, sectors 65–195 as its payload, and sectors 196–326 as
its home snapshot. Each snapshot has a checksummed header, 16 fixed 64-byte
records, and eight 8 KiB data slots. All extents fit within the reserved area.
No seeded inode, bitmap, or file data is mutated.

A transaction writes and flushes the payload, writes and flushes a checksummed
commit record, writes and flushes the home snapshot, then clears and flushes the
commit record. The in-memory published tree changes only after this completes.
An uncertain I/O failure poisons the writer until restart/replay. Startup rejects
malformed records, duplicate names/data slots, invalid parents, directory cycles,
overlarge files, and invalid checksums. A valid committed payload replays even
if the home snapshot was interrupted. Corrupt recovery metadata fails closed.

Each slot has a persistent 32-bit lifetime generation encoded in the minted
object identity. Removal invalidates the old object, and reuse advances the
generation; exhaustion refuses reuse. Data writes update the snapshot's change
generation without changing the open file's lifetime identity. Directory removal
refuses non-empty directories.

This is write-ahead recovery evidence, not certification of arbitrary SD power
loss. A torn commit sector may cause a deliberate fail-closed mount. Writes
checkpoint the bounded snapshot, so throughput is below sequential card limits.

## Utilities and editor

Silt owns the new `fileutils` multicall binary and its hard links:
`mkdir`, `rm`, `rmdir`, `touch`, `ls`, `cp`, and `sync`. These are native Silt tools,
separate from the existing GNU coreutils multicall port. Supported options are
`mkdir -p`, `rm -f` (non-recursive), `touch -c`, `ls -a`, and `--`/`--help`.
`touch` creates a missing file and preserves existing contents; timestamps are
not implemented. `sync FILE...` flushes the named writable files through their
capabilities. `ls` enumerates concrete granted directories such as `/bin` and
`/var/lib/shell`, not a synthesized listing of hidden namespace ancestors.

`vi` adapts Neva's local vi-like editor to Silt descriptors and termios. It uses
an 80×24 ANSI terminal, printable ASCII text, and an 8192-byte save limit. It
supports insert/delete/movement and `:w`, `:q`, `:wq`, `:q!`, and `:x`. Save errors
keep the editor open and dirty; oversized output is rejected before truncation.
Repeated save/reopen does not append extra empty lines. Screen output is batched,
and ordinary exit/error paths restore terminal attributes. There is no Vim
compatibility claim or atomic file-replacement guarantee.

The editor exposed a shared terminal boundary bug: a 512-byte tty write exceeded
the console string buffer once its NUL was included. `ttyd` now splits writes at
the console bound, handles embedded NULs through PUTC, and reports rejected RPCs.
The kernel string-copy helper also accepts a terminator in the final destination
byte; exact-fit and unterminated strings are covered by host tests.

## Reproduce

Build Neva's normal SDK, then Silt and a matching `silt-ram` or `silt-sd` profile.
The Silt manifest and builder automatically select the larger journal reservation.

```sh
python3 tools/setup_meson.py build-meson
meson compile -C build-meson
# In ../silt-os:
python3 tools/setup_meson.py build
meson compile -C build
meson test -C build --print-errorlogs
# After building Neva's silt-ram profile with that rootfs:
python3 tools/test_fileutils.py --kernel ../neva-microkernel/build-qemu-silt-ram/neva.elf \
  --output build/fileutils-qemu
```

The shared Silt cases cover terminal chunk boundaries, mkdir/rmdir, independent
files, copy preservation, error statuses, read-only namespace enforcement,
file-slot reuse, quotas, vi editing, newline preservation, and terminal restore.
Neva's native `fsd-tree` test injects failure at all eight transaction write/flush
boundaries, replays, and rejects corrupt metadata. Physical image identity and
reboot evidence are recorded in the board evidence directory.
