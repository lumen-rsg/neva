# Neva Kernel Soundness Audit

Status: active

This audit records release-blocking soundness issues, major technical debt, and
missing platform features found during the 2026-08-07 source and QEMU review.
Items remain open until their acceptance criteria are verified. A smoke-test pass
alone is not sufficient evidence for memory-safety or concurrency findings.

## Release policy

Neva is not release-sound while any P0 item remains open. New feature work should
be limited until the syscall boundary, capabilities, page ownership, and SMP
thread lifecycle have explicit invariants and adversarial tests.

## P0 — release blockers

### [x] P0.1 Safe userspace-memory boundary

Raw EL0 pointers previously reached kernel object vtables and direct syscalls.
Malformed pointers could fault at EL1, and kernel virtual addresses could be
supplied as RPC buffers. The remediated boundary now validates and marshals
those pointers and converts armed access faults into recoverable errors.

Required work:

- Add page-aware user range validation and copy/string helpers.
- Require leaf PTEs to be user-accessible and writable for kernel-to-user copies.
- Convert every syscall and RPC implementation that consumes an EL0 pointer.
- Add recoverable user-access fault handling and enable ARM PAN.
- Remove or capability-gate debug RPCs that expose kernel addresses.

Progress:

- [x] Added page-aware translation, byte/string copy primitives, and host tests
  for cross-page, read-only, unmapped, overflowing, and unterminated ranges.
- [x] Bound System process/memory/debug output copies to the explicit RPC caller
  and covered every output method with valid, unmapped, and read-only EL0 tests.
- [x] Copied and bounded all EL0 strings and argv buffers for spawn, exec,
  nameserver register/lookup, and spawn-with-console before kernel state changes.
- [x] Converted synchronous and asynchronous IPC buffers to transactional,
  page-aware copies with validated writable copy-back and adversarial tests.
- [x] Converted supplementary-group credential syscalls to atomic validated
  copies and verified invalid buffers cannot change the caller's groups.
- [x] Added explicit RPC caller context and converted Console PRINT to a bounded
  copied string with invalid, kernel-address, and unterminated EL0 tests.
- [x] Applied the same bounded string boundary to IPC-console forwarding before
  allocating pages or changing rendezvous state.
- [x] Validated signal handlers as aligned EL0 executable addresses before
  changing signal state, with unmapped, kernel, NX, and misaligned tests.
- [x] Made SIGSEGV recovery exercise one explicit faulting instruction so the
  handler/sigreturn test remains valid under optimizing compilers.
- [x] Converted network and raw-input RPC buffers to validated bounce copies so
  bad output pointers cannot consume queues and bad input cannot reach DMA.
- [x] Converted file data RPCs across ramfs, FAT32, ext4, NevFS, procfs, and
  kmsg to bounded bounce copies with position-preserving adversarial tests.
- [x] Centralized VFS path, directory-list, and mutation RPC marshalling for
  unified and direct filesystem access with state-preserving negative tests.
- [x] Converted RAM and virtio block READ/WRITE RPC buffers to bounded bounce
  copies so EL0 pointers cannot reach storage code or DMA descriptors.
- [x] Convert every pointer-bearing syscall and object RPC to the new boundary.
- [x] Enable hardware PAN on every supporting CPU, with exception entry keeping
  PAN asserted; retain a detected fallback for ARMv8.0 targets without FEAT_PAN.
- [x] Added per-CPU recoverable EL1 data-abort fixups around translated byte
  loads/stores, with IRQ/FIQ masking while armed and a QEMU fault-injection
  target that verifies unmapped reads and writes return errors without halting.

Acceptance:

- Invalid, unmapped, overflowing, cross-page, read-only, and kernel-address
  pointers return errors without changing kernel state or halting a CPU.
- Automated negative tests cover every pointer-bearing syscall and RPC method.

### [x] P0.2 Typed, process-local capability handles

Process handle resolution falls back to the global handle table. Runtime testing
confirmed that a revoked handle can resolve to an unrelated global object and
invoke the wrong vtable. File opens also return global handles, handle transfer
amplifies rights, and object close/refcount behavior is inconsistent.

Required work:

- Remove userspace fallback to the global handle table.
- Return all userspace objects through the caller's process table.
- Add type tags, generation counters, explicit close, and reusable slots.
- Intersect transferred rights with source rights and enforce method-level rights.
- Make handle tables, capability references, and object lifetimes SMP-safe.
- Fail capability creation if its revocation tracking cannot be allocated.

Progress:

- [x] Removed userspace resolution through the global table and promoted VFS
  OPEN/CREATE results into the caller's process table. Host collision coverage
  and the QEMU revocation test verify an invalidated slot cannot dispatch to an
  unrelated global object.
- [x] Made per-process handle registration fail atomically when its capability
  reference cannot be allocated, with allocation-failure state checks.
- [x] Routed every synchronous, asynchronous, polling, and reply IPC handle
  delivery through one attenuation primitive that requires transfer authority
  and intersects requested rights with the sender's rights.
- [x] Intersected kernel nameserver registration rights with the registering
  capability and added an EL0 chained-registration amplification test.
- [x] Preserved console capability rights across ordinary and custom-console
  process spawn, with an EL0 child proving delegated handle 1 cannot regain RPC.
- [x] Added generation-encoded process handles and an explicit close syscall;
  fork preserves opaque values, SHM uses the common release path, and 64 EL0
  open/close cycles prove slot reuse without stale-token aliasing or exhaustion.
- [x] Made object references count published handles and registry ownership,
  recycled the global VFS staging table, and destroyed file/proxy objects on the
  last close; the EL0 lifecycle loop now also proves stable kernel-heap usage.
- [x] Tagged every kernel object family and centralized RPC method authorization
  for READ/WRITE/RPC rights. Typed SHM and console boundaries reject wrong-family
  handles, while VFS/framebuffer results retain the source capability's rights;
  host and EL0 tests prove read-only capabilities cannot create or write.
- [x] Serialized global and process handle tables, capability-reference lists,
  registry ownership, and object reference counts with IRQ-safe locks. Handle
  consumers now pin objects across dispatch instead of retaining borrowed
  pointers, and last-reference destructors run after unlocking. A concurrent
  host revoke/RPC race plus 4-CPU QEMU revocation, close, userspace-boundary,
  and fork tests pass without premature destruction or deadlock.

Acceptance:

- Stale, revoked, guessed, or wrong-type handles cannot resolve or dispatch.
- Repeated open/close cycles do not leak objects or exhaust global handles.
- Revocation tests verify object identity and produce no driver activity.

### [ ] P0.3 Physical-page ownership for VM, SHM, and IPC

Address-space teardown frees every user-mapped physical page without knowing
whether it is private, shared, borrowed, pinned, or device-backed. IPC and SHM
also free pages independently, enabling double-free and dangling mappings.

Required work:

- Add physical-frame ownership, reference counts, pinning, and backing type.
- Track mappings as VM areas rather than inferring ownership from virtual address.
- Correct IPC window replacement, unmap, page-offset copyback, and failure paths.
- Respect read-only versus writable SHM grants.
- Make exec and exit teardown order explicit and transactional.

Progress:

- [x] Tagged EL0 PTEs as private, SHM, IPC, or device-backed. Exit and exec
  teardown now release only private frames, fork excludes externally owned
  mappings, and teardown identifies EL0 pages by `PTE_USER` instead of leaking
  the 16-page user stack above the kernel RAM base. An adversarial SHM
  fork/exit/reuse test verifies shared contents and exact PMM accounting on
  1- and 4-vCPU QEMU.

Acceptance:

- Shared pages survive one participant exiting and are freed exactly once.
- Receivers cannot retain access to completed/freed IPC pages.
- Fork, exec, revoke, and process exit pass page-accounting stress tests.

### [ ] P0.4 SMP-safe thread lifecycle

Remote SIGKILL can mark a thread dead while it runs on another CPU, and current
thread teardown can free the kernel stack it is still executing on. Several
scheduler lookups return unpinned pointers after releasing the scheduler lock.

Required work:

- Introduce DYING, ZOMBIE, and REAPABLE lifecycle states.
- Track the CPU running each thread and use an IPI/deferred-death protocol.
- Reclaim stacks and thread objects only from a safe reaper context.
- Lock PID allocation and provide stable references for cross-CPU lookup.
- Fix TTBR barriers, ASID rollover, and secondary CPU FP/SIMD initialization.

Acceptance:

- Spawn, kill, fault, wait, and orphan-reaping stress passes on 1, 4, and 8 CPUs.
- No executing stack, address space, or thread object can be reclaimed.

## P1 — major correctness and security debt

### [x] P1.1 Harden ELF loading and process construction

- Validate ELF type/version/header sizes, `filesz <= memsz`, all arithmetic,
  user address limits, alignment, overlaps, and executable entry placement.
- Make spawn/exec rollback complete and make exec image replacement transactional.
- Bound argv parsing by its supplied length and destination page.
- Check every page allocation, map, handle registration, and read result.
- Enforce executable permission and add PIE/ASLR when relocation support exists.

Progress:

- [x] Made static AArch64 ELF loading a two-pass transaction: headers and
  segments are copied into aligned locals and validated for type/version,
  sizes, bounded arithmetic, alignment, W^X permissions, image-range and page
  overlap, and an entry inside an executable segment before any mapping occurs.
  PMM and map failures now roll back every frame mapped by the load. Host
  fault-injection covers malformed images and both rollback paths; 4-vCPU QEMU
  boot, exec, libsilt, and page-accounting regressions pass.
- [x] Made spawn construction fail atomically on short executable reads, kernel
  mapping copies, stack/trampoline/argv mappings, capability inheritance, and a
  full scheduler. Argv parsing now obeys both its supplied length and the
  destination-page layout. Oversized argv and repeated scheduler-full spawn
  attempts preserve exact heap and PMM usage on 1- and 4-vCPU QEMU, and every
  rejected child is fully unpublished and reclaimed.
- [x] Made exec prepare the ELF, stack, trampolines, and argv in an unpublished
  address space, then activate the complete replacement before reclaiming the
  old mappings. A readable non-ELF exec now returns to the original image with
  the same PID and exact heap/PMM accounting, while a valid exec completes and
  runs its replacement image on 1- and 4-vCPU QEMU.
- [x] Routed spawn and exec through an executable-open contract. NevFS and ext4
  enforce effective owner/group/other execute bits, root still requires at
  least one execute bit on regular files, bootstrap ramfs exposes only `/bin`,
  and filesystems without executable metadata fail closed. A readable 0644 ELF
  is denied by executable-open, spawn, and exec on 1- and 4-vCPU QEMU, while
  TCC preserves its requested output mode and its generated binary still runs.
  PIE/ASLR remains gated on future relocation support: the current static-only
  loader explicitly rejects `ET_DYN` and nonzero load bias with host coverage.

### [x] P1.2 Harden PMM and kernel heap metadata

- Distinguish allocated and free buddy heads and detect wrong-order/double frees.
- Validate heap block boundaries, state, size arithmetic, and interior pointers.
- Unlink freed allocations from owner lists and remove the 128-entry cleanup cap.
- Add allocator invariant checks and randomized allocation stress tests.

Progress:

- [x] Replaced ambiguous PMM order metadata with explicit reserved, free, and
  allocated head/tail states. Exact-order release now rejects wrong-order,
  interior, unaligned, out-of-range, and duplicate frees without changing
  allocator accounting, and coalescing validates free-list membership before
  mutation. Host coverage exercises deterministic randomized allocation,
  concurrent SMP allocation, exhaustion, coalescing, and invariant checks;
  1- and 4-vCPU QEMU regressions pass.
- [x] Added explicit allocated/free cookies and exact boundary walks to the
  kernel heap. Allocation and growth arithmetic now fail closed on overflow or
  undersized PMM fallback regions; free rejects interior, foreign, malformed,
  and duplicate pointers before mutation and coalesces in both directions.
  Host coverage detects corrupt sizes and exercises 20,000 deterministic and
  20,000 concurrent randomized operations with invariant checks; 1- and
  4-vCPU QEMU regressions pass.
- [x] Added validated owner back-references so individual frees atomically
  unlink tracked blocks before reuse; duplicate and cross-owner tracking cannot
  create cycles or transfer ownership. Thread teardown now drains the intrusive
  list directly under the heap lock without a fixed stack array or allocation
  cap. Host coverage reuses an individually freed owned block and verifies
  complete cleanup of 257 tracked allocations; 1- and 4-vCPU QEMU regressions
  pass.

### [x] P1.3 Serialize and harden device drivers

- Protect virtio request state and queues across CPUs.
- Restore prior interrupt state rather than unconditionally enabling IRQs.
- Correct virtio v2 64-bit feature negotiation and require VERSION_1.
- Add reset/timeout recovery and validate DMA buffer lifetime and contiguity.
- Lock IRQ registration/dispatch and define duplicate-PPI semantics.

Progress:

- [x] Serialized every virtio descriptor/request path and the network, console,
  and input producer/consumer state with IRQ-save locks. Callers now restore the
  prior DAIF state instead of unconditionally enabling interrupts, and malformed
  used-ring descriptor IDs fail the affected device closed.
- [x] Negotiated both 32-bit modern feature pages, required
  `VIRTIO_F_VERSION_1`, intersected requested features with device features, and
  verified `FEATURES_OK`. Fake-MMIO host tests cover missing mandatory features,
  feature rejection, high-address queue registers, and a stuck reset.
- [x] Allocated vrings and all descriptor payload buffers through an explicit
  page-aligned contiguous PMM contract; GPU framebuffer pages remain an explicit
  scatter-gather list. Payloads remain owned until completion, or until a
  synchronous reset proves DMA stopped; an unconfirmed reset retains the buffer.
- [x] Reset and re-negotiate the single-queue block device after timeout while
  reusing its owned vring. Multi-queue devices reset to a safe offline state when
  replaying complete device state is not possible during the failing request.
- [x] Serialized IRQ registration, visibility, and callback snapshots. Repeated
  PPI registration is idempotent only for the same handler and preserves the
  first context; conflicting PPIs and all duplicate SPIs fail closed. Concurrent
  host registration/dispatch tests pass.
- [x] Strict cross-build and all seven host suites pass. The 1- and 4-vCPU QEMU
  regressions each pass 25 checks; a 4-vCPU all-device boot initializes block,
  GPU, two input devices, console, and net, and `nettest` completes a real virtio
  transmit with link up.

### [x] P1.4 Validate filesystems and add crash consistency

- Validate every FAT32, ext4, and NevFS geometry value against the device size.
- Fail closed on unsupported ext4 feature flags and corrupt metadata.
- Fix NevFS close use-after-free and FAT32/ext4 close leaks.
- Serialize filesystem mutations and define atomic rename/write behavior.
- Add journaling or another recovery protocol, write barriers, fsck, and
  power-loss/fault-injection tests.

Progress:

- [x] FAT32 now validates its complete BPB geometry, FAT capacity, root cluster,
  recovery-journal reservation, and advertised sector count against the block
  device. Ext4 validates block/group/inode geometry, descriptor-table bounds,
  inode tables, directory records, and complete extent trees, and rejects every
  unsupported compat, incompat, or read-only-compatible feature. NevFS validates
  its device bounds, journal/GDT/group layout, bitmap free counts, allocated
  inode types and pointers, directory records, and root inode before mounting.
- [x] File objects are released only by the common last-reference destructor;
  CLOSE no longer frees or performs an unjournaled NevFS metadata write. FAT32,
  ext4, and NevFS file destructors reclaim their allocations without a second
  close path.
- [x] Serialized every FAT32 and NevFS namespace/data mutation per volume. A
  checksummed redo journal stages complete RPC writes and namespace changes,
  persists payload before its commit record, replays home sectors after a real
  block flush, and clears the record only after a second flush. Virtio-blk now
  requires and issues `VIRTIO_BLK_T_FLUSH`; unsupported devices fail closed.
- [x] Regular-file rename is atomic within a FAT32 directory and across NevFS
  directories; cross-directory FAT moves and NevFS directory moves explicitly
  fail without mutation. Each userspace write (bounded to 4 KiB) is one journal
  transaction. Unified VFS forwarding preserves both rename/link paths.
- [x] Mount-time NevFS fsck rejects free-count, bitmap, inode, pointer, and root
  inconsistencies. Host fault injection cuts every journal persistence phase
  and proves recovery yields the complete old or new state, never a mixture.
  QEMU corrupt-image boots reject oversized FAT32 geometry, an unsupported ext4
  incompat feature, and a NevFS accounting mismatch while reaching recovery.
- [x] The strict cross-build and all eight host suites pass. The 1- and 4-vCPU
  QEMU regressions each pass 31 checks, including live NevFS create, cross-dir
  atomic rename, visibility, unlink, and rmdir through the shell consumer path.

### [ ] P1.5 Correct timekeeping and CPU discovery

- Derive timer quantum from CNTFRQ rather than a QEMU-specific constant.
- Use the architectural counter for monotonic deadlines and uptime.
- Define whether accounting is per-CPU or system-wide; do not sum timer IRQs.
- Parse/validate DTB bounds and CPU topology; do not assume four CPUs.
- Bring up secondary CPUs through PSCI where required and verify each timer.

### [ ] P1.6 Repair authentication and process authority

- Create `/etc/shadow` as mode 0600 and lock the initial root account.
- Replace single SHA-256 with a password KDF and constant-time comparison.
- Provide a privileged authentication service or narrowly scoped credential cap.
- Authorize signals, process inspection, nameserver registration, and IPC.
- Replace ambient PID IPC with endpoint capabilities and add peer-death handling.

### [ ] P1.7 Make logging and diagnostics memory-safe

- NUL-terminate formatted log prefixes and serialize complete console records.
- Remove raw kernel/device pointer disclosure from production interfaces.
- Add structured panic records, register/backtrace capture, and per-CPU logs.

### [ ] P1.8 Reproducible build and trustworthy tests

- Pin or containerize the cross toolchain and remove the Homebrew libgcc path.
- Avoid mutating input ELFs and fixed global `/tmp` directories in Make rules.
- Add header dependency generation and RX/R/RW kernel program headers.
- Replace stale prompt-based scripts and reset output per test command.
- Test current NevFS boot media, IPC pairing, real exec completion, revocation
  identity, hostile pointers, resource exhaustion, SMP races, and corrupt disks.
- Fuzz ELF, DTB, filesystem, and protocol parsers using host-side harnesses.

Progress:

- [x] Pinned Arm GNU Toolchain 15.3.Rel1 discovery from the durable user-local
  toolchain directory and derive `libgcc.a` from the selected compiler instead
  of a Homebrew installation path.

## Architectural roadmap

### [ ] A. Decide and document the kernel model

If drivers and filesystems remain at EL1, describe Neva as a modular,
capability-oriented kernel. For a true microkernel, keep EL1 limited to address
spaces, scheduling, IPC, IRQ routing, and capability enforcement.

### [ ] B. Move services to isolated EL0 processes

Recommended order: nameserver, block driver, filesystems, input/GPU, networking,
then process policy. Add IRQ/DMA capabilities, restart supervision, and bounded
bootstrap authority.

### [ ] C. Complete virtual memory and process primitives

Add guard pages, `mmap`/`munmap`/`mprotect`, copy-on-write fork, demand paging,
memory quotas, page cache, blocking wait/events, process groups, sessions, TTYs,
and close-on-exec semantics.

## Observed verification baseline

- Existing image boots in QEMU with one and four vCPUs and mounts NevFS, ext4,
  and FAT32.
- The main userspace self-test reported 12 passed and 0 failed.
- Signal, fault isolation, sleep, fork, exec, and buffered IPC smoke tests ran.
- Revocation printed PASS but dispatched to an unrelated global object and caused
  a virtio block timeout; the test is not a valid capability-safety check.
- One-vCPU boot incorrectly reported four CPUs when DTB discovery failed.
- Corrupted log prefixes were reproduced on one CPU.
- A clean rebuild was not verified because the configured cross compiler is not
  installed in the audit environment.
