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

### [x] P0.3 Physical-page ownership for VM, SHM, and IPC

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

- [x] PMM now records a frame kind, owner/reference count, and pin count for
  every page. Allocations begin with one owner reference, mappings acquire their
  own references, the final release performs the free, and invalid, pinned, or
  wrong-kind releases are rejected under the PMM lock. Host tests cover shared
  references, pins, last-release reuse, and rejected frees.
- [x] EL0 mappings are recorded in explicit typed VMAs and tagged as private,
  SHM, IPC, or device-backed. Teardown releases only the ownership recorded for
  each mapping. Fork clones inheritable VMAs, shares private frames through
  read-only COW PTEs, excludes external windows, and rolls back failed
  preparation without changing parent leaf state or frame references.
- [x] SHM mappings retain both their object and frame independently of process
  handles, enforce read-only versus writable grants, and are released in a
  defined unmap/exec/exit order. The QEMU ownership test proves a shared page
  survives child exit, remains coherent, cannot be prematurely reused, and is
  freed exactly once.
- [x] Buffered IPC now separates the sender-owned page from the receiver's
  temporary window. Replacement, reply, peer teardown, exec, and exit unmap the
  window and release each reference once; a userspace regression verifies the
  completed window is inaccessible rather than retaining stale page access.
- [x] Transactional exec, fork/exit, SHM, IPC, and lifecycle accounting pass
  with exact heap/PMM baselines in the final 1-, 4-, and 8-vCPU QEMU matrix.

Acceptance:

- Shared pages survive one participant exiting and are freed exactly once.
- Receivers cannot retain access to completed/freed IPC pages.
- Fork, exec, revoke, and process exit pass page-accounting stress tests.

### [x] P0.4 SMP-safe thread lifecycle

Remote SIGKILL can mark a thread dead while it runs on another CPU, and current
thread teardown can free the kernel stack it is still executing on. Several
scheduler lookups return unpinned pointers after releasing the scheduler lock.

Required work:

- Introduce DYING, ZOMBIE, and REAPABLE lifecycle states.
- Track the CPU running each thread and use an IPI/deferred-death protocol.
- Reclaim stacks and thread objects only from a safe reaper context.
- Lock PID allocation and provide stable references for cross-CPU lookup.
- Fix TTBR barriers, ASID rollover, and secondary CPU FP/SIMD initialization.

Progress:

- [x] Thread state is explicit through READY, RUNNING, BLOCKED, DYING, ZOMBIE,
  and REAPABLE. PID allocation, publication, state transitions, process counts,
  and cross-CPU lookups are scheduler-locked; lookups take lifecycle pins and
  remote death uses a reschedule IPI so the owning CPU performs the stop.
- [x] Every outgoing kernel stack is protected by a per-CPU handoff reference
  until its CPU reaches a proven-safe scheduler/reaper point. Runnable selection
  skips handed-off stacks, deferred cleanup releases SHM/IPC/handles/address
  spaces before freeing the thread allocation, and `wait` does not report
  completion until the child's resources and descriptor are safely reclaimed.
- [x] Scheduler dispatch keeps IRQs masked from publishing a selected thread
  until assembly installs its kernel stack and `eret` restores PSTATE. Idle
  transitions first install a stable per-CPU stack and only then unmask IRQs,
  closing both normal-preemption and idle-dispatch stack-alias races.
- [x] TTBR0 activation has the required barriers and generation-safe 8-bit ASID
  rollover with global invalidation. Secondary CPUs start with zeroed FP/SIMD
  state, and all switch/start/idle/exit paths save or restore the complete Q0-Q31
  register file.
- [x] The lifecycle regression performs 64 exit/wait cycles, 64 remote SIGKILL
  cycles, 16 fault cycles, and 64 orphan-parent/grandchild cycles, creating more
  than 256 address spaces and requiring bounded convergence to exact heap/PMM
  baselines. Final QEMU runs pass 37/37 checks at 1 vCPU, 40/40 at 4 vCPUs, and
  44/44 twice consecutively at 8 vCPUs; all 10 host suites also pass.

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

### [x] P1.5 Correct timekeeping and CPU discovery

- Derive timer quantum from CNTFRQ rather than a QEMU-specific constant.
- Use the architectural counter for monotonic deadlines and uptime.
- Define whether accounting is per-CPU or system-wide; do not sum timer IRQs.
- Parse/validate DTB bounds and CPU topology; do not assume four CPUs.
- Bring up secondary CPUs through PSCI where required and verify each timer.

Progress:

- [x] The generic timer reads and validates `CNTFRQ_EL0`, derives its 1 ms
  quantum with round-up conversion, and rejects frequencies or TVAL intervals
  outside the architectural representation. Host tests cover non-round
  frequencies, overflow, and counter wrap.
- [x] Uptime and sleep deadlines now use one system-wide `CNTPCT_EL0` epoch;
  timer IRQ counts remain explicitly per CPU and cannot accelerate wall time.
  The EL0 sleep regression checks that the uptime delta for a 500 ms deadline
  remains between 450 and 1500 ms on both 1- and 4-vCPU launches.
- [x] The FDT parser validates header versions, total and sub-block bounds,
  reservation termination, token/property/string bounds, nesting, CPU address
  cells, complete 64-bit MPIDR affinities, duplicates, status, enable methods,
  and PSCI conduit consistency. Malformed topology fails closed to the boot CPU
  instead of assuming QEMU's former four contiguous Aff0 IDs.
- [x] Secondary entry uses the PSCI context ID as a bounded logical CPU index;
  HVC and SMC `CPU_ON` conduits target DTB MPIDRs, and GIC redistributors are
  selected by their affinity rather than array position. The common DAIF helpers
  now use the architectural IRQ immediate (`#2`) so EL1 secondaries can receive
  PPIs.
- [x] Direct-QEMU tools generate the exact machine DTB and load it beside the
  raw kernel for the same validation path used by a bootloader-provided x0.
  Each CPU must handle a local timer interrupt before it is published online.
  Secondary process scheduling is enabled only after every discovered CPU has
  completed its local GIC/timer verification.
- [x] The strict cross-build and all 10 host suites pass. The 1-vCPU QEMU
  regression passes 37 checks, the 4-vCPU regression passes 40, and two
  consecutive 8-vCPU regressions pass 44 each, including exact DTB CPU counts,
  online counts, every timer PPI, monotonic sleep/uptime behavior, and active
  secondary scheduling.

### [x] P1.6 Repair authentication and process authority

- Create `/etc/shadow` as mode 0600 and lock the initial root account.
- Replace single SHA-256 with a password KDF and constant-time comparison.
- Provide a privileged authentication service or narrowly scoped credential cap.
- Authorize signals, process inspection, nameserver registration, and IPC.
- Replace ambient PID IPC with endpoint capabilities and add peer-death handling.

Progress:

- [x] The image builder and first-boot fallback create `/etc/shadow` as mode
  0600 with `root:!:` locked by default. `passwd` emits bounded
  `$pbkdf2-sha256$10000$...` records from 128 bits of kernel randomness and
  rejects empty passwords while clearing plaintext and binary-digest working
  storage. `authd` clears request, file, salt, and digest verification buffers.
- [x] `login` and `su` no longer parse shadow or perform an in-process single
  SHA-256 comparison. Kernel-spawned `authd` owns the only non-transferable
  credential-mint authority, verifies PBKDF2-HMAC-SHA256 with a constant-time
  digest comparison, and returns one-shot UID/GID tokens bound to the requesting
  PID. Ordinary set-ID/group syscalls cannot manufacture new authority.
- [x] Signal delivery now permits root, self, or matching process credentials;
  process-list RPCs expose only root or same-EUID processes. B3 subsequently
  reduced kernel nameserver publication and lookup to the fixed initd-owned
  `named` bootstrap capability; its owner-death teardown retains pinned-reference
  safety.
- [x] Synchronous and asynchronous IPC calls now require typed write-capability
  endpoints instead of accepting ambient target PIDs. Spawn delegates a parent
  endpoint. B3 now exposes `authd`, compositor, and TCP/IP endpoints through
  stable activation capabilities owned by supervised EL0 `named`; neither raw
  PIDs nor a dynamic kernel registry are ambient send authority.
- [x] One IRQ-safe rendezvous lock serializes sender commit, receiver blocking,
  reply/wait completion, context-switch teardown, and peer death across CPUs.
  Server death fails outstanding sync/async calls; caller death removes borrowed
  receive mappings before their backing pages are released.
- [x] The strict cross-build and all 12 host suites pass, including process-policy
  and PID-bound, one-shot credential-token tests. QEMU passes 39 checks at 1 vCPU,
  42 at 4 vCPUs, and two consecutive 46-check runs at 8 vCPUs, including authd
  readiness, locked shadow/KDF vectors, endpoint type rejection, peer death,
  exact IPC-buffer lifetime, process lifecycle accounting, and SMP rendezvous
  stress.

### [x] P1.7 Make logging and diagnostics memory-safe

- NUL-terminate formatted log prefixes and serialize complete console records.
- Remove raw kernel/device pointer disclosure from production interfaces.
- Add structured panic records, register/backtrace capture, and per-CPU logs.

Progress:

- [x] Logging now builds one bounded NUL-terminated timestamp/CPU/message record
  and serializes that exact byte sequence across the console, global kmsg ring,
  and a 4 KiB ring for the originating CPU. A four-thread host regression
  verifies that records are not torn or merged and that every CPU-local stream
  contains only its own complete records.
- [x] Replaced the public keyboard-debug RPC and its byte-offset driver-struct
  reads with a stable eight-counter input-statistics contract. Production kmsg,
  boot, allocator, DTB, input, and user-fault output no longer publishes kernel,
  physical, or MMIO addresses; panic output reports kernel text offsets only.
- [x] EL1 synchronous faults, unhandled exception vectors, assertions, and stack
  protector failures now retain versioned per-CPU panic records with reason,
  syndrome, complete TrapFrame register state, and bounded frame-pointer
  backtraces. The kernel is built with frame pointers, and the panic-injection
  QEMU target verifies 31-register capture, a three-frame backtrace, record
  completion, and absence of absolute crash addresses.
- [x] The strict cross-build and all 13 host suites pass. QEMU passes 39 checks
  at 1 vCPU, 42 at 4 vCPUs, and two consecutive 46-check runs at 8 vCPUs after
  the final logging changes, including hostile System output pointers, process
  lifecycle accounting, and SMP stress.

## Architectural roadmap

### [x] A. Decide and document the kernel model

Neva targets a capability-oriented microkernel, while the implementation is
described honestly as a modular, capability-oriented kernel until services leave
EL1. The accepted boundary, transitional-service ledger, performance-exception
policy, and grounded-performance-model TODO are recorded in
`docs/architecture/kernel-model.md`.

### [x] B. Move services to isolated EL0 processes

Recommended order: nameserver, block driver, filesystems, input/GPU, networking,
then process policy. Add IRQ/DMA capabilities, restart supervision, and bounded
bootstrap authority.

Architecture and implementation milestones are specified in
`docs/plans/item-b-services-filesystem-boundary.md`. The plan replaces the current
yield-based init script with transactional capability-native supervision and
defines a strict, per-service, capability-rooted filesystem boundary.

Progress:

- The separate `services/initd` project implements the frozen v1 bounded manifest,
  dependency transaction, explicit readiness, generation, watchdog, restart,
  backoff, and rate-limit core. A host compiler, native tests, sanitizer fuzz
  target, staged EL0 image, and NevFS manifest/image packaging exist. Named root
  identities, canonical absolute filesystem paths, known rights, binary layout,
  integrity, and all record/string bounds fail closed in the production decoder.
  The planner's largest measured stack frame is 432 bytes and the complete initd
  core's largest is 640 bytes, below one page and within the current 64 KiB EL0
  stack reservation.
- Foundation verification passes all 21 host tests; all five host fuzz domains
  including `init-manifest`; QEMU's current-boot regression suites at 1, 4, and 8
  vCPUs with 56, 59, and 63 checks; and isolated reproducibility across 91
  artifacts including `initd.elf` and `initd.manifest`. These QEMU runs prove
  packaging and regression safety, not new-init runtime supervision: the kernel
  still boots transitional `apps/init.c`. At that milestone capability-native
  spawn, service domains/ports, and named bootstrap handles were B0/B1
  prerequisites; the later B1 closure below implements them. Contracts are in
  `docs/architecture/item-b-init-contracts.md`.
- The B0 service slice freezes B1's append-only capability ABI in
  `docs/architecture/item-b-service-abi.md` and shared `ports/service.h`: stable
  Process/ServiceDomain/ProcessFactory identities, atomic named-handle spawn,
  read-only startup information, ServicePort generations, RemoteObject call
  authority, ServiceBinding leases, BootBundle methods, hard bounds, rights,
  rollback, teardown, and cancellation. At that contract-only milestone allocated
  service syscalls failed explicitly with `NOT_SUPPORTED`; the EL0 fail-closed
  probe passed in the 57/60/64 check QEMU matrix at 1/4/8 vCPUs. The strict build,
  all 22 host tests, five fuzz domains, and reproducibility across 92 artifacts
  also passed. This was contract and reserved-boundary evidence; the later B1
  closure below supersedes its runtime status.
- The hardware/storage B0 slice freezes object values 23-28 for filtered device
  catalogs and typed Device/IRQ/MMIO/DMA resources in `ports/device_abi.h`, plus a
  bounded `BlockVolume`/`BlockQueue` remote transport in
  `ports/block_service.h`. The normative contract records exact layouts and
  rights, no-IOMMU bounce-buffer behavior, DMA ownership, shared-ring ordering,
  flush/FUA durability, generation-safe reset/restart, quotas, rollback, and the
  B4 failure gate. ABI conformance passes within the strict build and all 22 host
  tests; all five fuzz domains, QEMU's 57/60/64 checks at 1/4/8 vCPUs, and
  reproducibility across 92 artifacts also pass. This proves contract stability
  and regression safety only: no production resource object or EL0 block path
  exists, so B4 remains open.
- The boot B0 slice freezes a canonical bounded immutable bundle in
  `docs/architecture/item-b-boot-bundle-abi.md` and `ports/boot_bundle.h`:
  sorted capability names, exact offsets and zero padding, SHA-256 descriptor and
  artifact identity, a strict kernel-embedded versus external trust split,
  Ed25519 signature transcript, trusted key identity, and rollback floor. The
  allocation-free production validator is compiled into the kernel and shared by
  host/fuzz tests; deterministic tooling emits the staged `init` and
  `manifest.base` fixture. The strict build and all 23 host tests pass; six fuzz
  domains pass 5,000 inputs each; QEMU current-boot regression passes 57/60/64
  checks at 1/4/8 vCPUs plus a second 64-check 8-vCPU run; and two isolated builds
  match across 93 artifacts including the bundle. This is format, parser, and
  regression evidence only. That slice did not include a BootBundle object,
  Ed25519/trusted-key implementation, B1 spawn backend, or boot cutover; B1 is now
  closed below, while the bundle and cutover keep B2 open.
- B0 is closed. The final contract in
  `docs/architecture/item-b-filesystem-pager-abi.md` freezes object values 29-34
  and the bounded Namespace/Directory/File/FileDescription/MountProvider/PagerFile
  interfaces, rooted resolution, filesystem-specific rights, stable identity,
  authenticated subjects, immutable views, restart/cancellation, ownership, and
  lock ordering. The allocation-free decoder is shared by the kernel, host test,
  and new sanitizer fuzz domain. A reproducible QEMU-relative legacy endpoint and
  1 MiB storage baseline is recorded for 1/4/8 vCPUs. The closing gates pass all
  24 host tests, seven 5,000-input fuzz domains, 58/61/65 full QEMU checks at
  1/4/8 vCPUs plus a second 65-check 8-vCPU run, and reproducibility across 95
  artifacts. This was contract, parser, baseline, and regression evidence only;
  the later B1 closure below supplies production service objects, while the EL0
  service migrations remain open.
- B1 is closed. Production typed Process, ServiceDomain, ProcessFactory,
  ServicePort, RemoteObject, and ServiceBinding objects now enforce the frozen
  method rights and syscalls 50-54. Capability-native spawn uses executable
  capabilities, exact named copy/move bindings, an immutable startup page,
  scheduler/domain reservations, and one atomic capability publication; it has
  no implicit inheritance. Only kernel-bootstrapped init receives the root
  factory, while legacy spawn remains an authority-free compatibility path.
  Live domain handle and VM quotas, level-preserving per-duplicate exit events,
  exact teardown, bounded activation queues/payloads, deadlines, cancellation,
  borrowed handles, crash/rebind generations, stale replies, and async wait
  publication are implemented. Transitional `apps/init.c` supplies real
  capability-native consumer evidence for configured services plus activation,
  crash, rebind, deadline cleanup/recovery, queue exhaustion, stale reply,
  concurrent exit waits, handle quota, and empty-domain teardown. Allocation
  failure matrices preserve the atomic capability transaction, rights, flags,
  references, and source/destination tokens; the 19/22/26-check VM failure matrix
  also passes at 1/4/8 vCPUs. The strict build and all 25 host tests pass; eight
  sanitizer fuzz domains pass 5,000 inputs each; canonical full QEMU regression
  passes 63/66/70 checks at 1/4/8 vCPUs plus a second clean 70-check 8-vCPU run;
  and two isolated builds match across 96 artifacts. At that closure, B2 remained
  the BootBundle and real initd boot cutover; the following slice closes it.
- B2 is closed. The deterministic kernel-embedded production bundle
  contains fixed initd, the compiled manifest, every referenced bootstrap
  executable, and a sealed rescue image. EL1 proves the exact generated image
  range, validates the complete manifest/artifact profile, constructs the typed
  BootBundle, and spawns only initd; neither init nor later bootstrap services
  are selected through ramfs or path lookup. Initd opens immutable executable
  capabilities through BootBundle and uses B1 atomic spawn, a bounded domain per
  service, exact named copy/move bindings, and a caller-authenticated control
  port.
  Credential authority moves once to authd, while account setup is a separate
  one-shot provisioning unit. The supervisor covers all four unit kinds,
  readiness ordering, watchdog/start/stop deadlines, restart/backoff/rate
  limits, successful one-shot completion, recovery targets, terminal critical
  actions, and reverse shutdown. Corrupt bundle content publishes no view, and
  kernel-observed initd death enters the sealed recovery image after teardown.
  External bundle boot remains disabled without a platform Ed25519 key store;
  its wrong-key/signature/rollback boundary continues to fail closed in the
  shared validator. Filesystem-rule path isolation remains honestly deferred to
  B6 rather than being inferred from the B2 compatibility VFS grant. The strict
  build and all 25 host tests pass; all eight sanitizer fuzz domains pass; the
  VM failure matrix passes 18/21/25 checks at 1/4/8 vCPUs; dedicated corruption
  and init-death kernels reach their sealed recovery markers; canonical full
  QEMU regression passes 62/65/69 checks at 1/4/8 vCPUs plus a second clean
  69-check 8-vCPU run; and two isolated builds match across 98 artifacts.
- B3 is closed. Supervised EL0 `named` owns bounded public, system, and explicit
  administrator catalog views. EL1 accepts registration and lookup only for the
  exact fixed `named` bootstrap capability, so its legacy registry is no longer
  a normal service inventory. Initd precreates stable activation ports for
  `authd`, `compositord`, and `tcpipd`; services bind the current generation and
  receive VFS/device capabilities directly from their compiled unit. The shared
  readiness port authenticates caller PID, unit ID, and instance generation.
  Normal EL0 consumers now use direct startup handles, bounded catalog lookup,
  or activation resolution; arbitrary kernel registration and lookup are
  absent. Public enumeration and hidden names fail, duplicates can only
  attenuate rights, and the runtime gate kills the compositor, queues a resolver
  while it is unbound, restarts it, observes a newer generation, and receives
  the endpoint on the original stable capability. The frozen contract is
  `docs/architecture/item-b-named-abi.md`. The strict cross-build and all 25
  host tests pass; all eight sanitizer fuzz domains pass; the allocation-failure
  matrix passes 21/24/28 checks at 1/4/8 vCPUs; bundle corruption and initd-death
  recovery reach their sealed markers; canonical full QEMU regression passes
  66/69/73 checks at 1/4/8 vCPUs plus a second consecutive clean 73-check
  8-vCPU run; and two isolated builds match across 99 artifacts.
- B4/B5 joint runtime progress landed on 2026-08-13. Production now constructs
  typed DeviceCatalog/Device/IRQ/MMIO/DMA objects and delegates all QEMU block
  transports to supervised EL0 `blockd`; EL1 no longer claims a VirtIO block
  queue or parses FAT32, ext4, or NevFS media during normal boot. Blockd uses
  event-delivered IRQs and kernel-allocated no-IOMMU DMA memory, publishes stable
  BlockVolume identities and bounded shared-memory queues, validates immutable
  rings plus descriptor identities/ranges, and demonstrates destructive private
  read/write/FUA/flush with restoration. FAT32, ext4, and NevFS providers read
  their actual devices through blockd, publish typed MountProvider/Directory/File
  capabilities, and vfsd resolves a typed three-mount namespace while remaining
  outside the client/provider data path. Corrupt FAT32 geometry, unsupported ext4
  incompatibility bits, and inconsistent NevFS free counts fail before readiness.
  The strict build and all 25 host tests pass; all eight sanitizer fuzz domains
  pass; two isolated builds match across 104 artifacts; the focused
  current-boundary QEMU gate passes 27/30/34 checks at 1/4/8 vCPUs plus a second
  clean 34-check 8-vCPU run; and the three EL0 corruption cases pass. This is
  durable implementation evidence, but it does not close B4 or B5.
- The B4/B5 restart slice landed on 2026-08-13. IRQ capabilities are now
  per-open generation-stamped leases over a boot-lifetime interrupt source;
  service-domain stop masks and detaches the old binding without destroying
  objects under the scheduler lock, and a replacement driver can drain the
  deferred references and rebind. The boot gate first kills and restarts blockd,
  then resets the scratch device, proves the old IRQ/MMIO/DMA-domain/DMA-buffer
  capabilities stale, and forces an asynchronous flush through the invalidated
  mapping. The faulting driver yields one `PEER_RESTARTED` result and a newer
  supervised instance reopens the device. Block volume generations now track the
  device reset generation; read-only filesystem providers discard stale queue
  objects, reopen their existing bounded shared regions, and retry once. The
  same stable namespace capability reads NevFS after both blockd restarts, after
  a NevFS provider restart, and after a vfsd restart. The strict build and all 25
  host tests pass; all eight sanitizer fuzz domains and the three EL0 corruption
  cases pass; focused QEMU regression passes 30/33/37 checks at 1/4/8 vCPUs plus
  a second consecutive clean 37-check 8-vCPU run; and two isolated builds match
  across 104 artifacts.
- B4 is closed. Generation-checked Device removal now stops the transport,
  invalidates old IRQ/MMIO/DMA resources, withdraws the catalog entry, and makes
  old Device handles terminal. Reset is injected after blockd explicitly admits
  an asynchronous flush; driver death synchronously observes transport reset
  before DMA reclamation, and the caller receives one `PEER_RESTARTED` result
  before a fresh supervised instance rebinds. Blockd detects dead queue owners,
  closes their transferred handles and mappings, and exposes an accounting
  snapshot proving zero active queues, inflight requests, and charged bytes.
  Resource failure injection covers catalog open, every IRQ/MMIO/DMA typed-object
  and handle publication, MMIO VMA/page-table mapping, and DMA frame/quota/object
  publication with exact heap/PMM and resource-counter rollback. The destructive
  consumer proves write/FUA/flush/read/restore/recovery-flush ordering. Repeated
  SMP verification also found and fixed a boot-stack overflow and a remote-death
  versus service-wait race. The strict cross-build and all 25 host tests pass;
  all eight sanitizer fuzz domains pass; two isolated builds match across 104
  artifacts;
  capability-native failure tests pass 35/38/42 checks at 1/4/8 vCPUs; and three
  consecutive focused SMP-8 runs pass 42/42 checks.
- B5 is closed. Vfsd now validates a five-mount namespace, normalizes repeated
  separators and `.` components, rejects `..` before provider delivery, and walks
  typed directory capabilities for real nested FAT32/ext4 paths. Bounded NevFS
  enumeration and sparse read-only file method ceilings prove lookup and
  permission enforcement without returning data policy to EL1. Vfsd-owned
  `dev/null` and `proc/self` provide synthetic mounts. NevFS publishes an
  executable `/bin/true` capability and a stable `PagerFile`; the test reads the
  ELF identity and execute ceiling, while `CREATE_VM_OBJECT` fails explicitly as
  the documented C6 boundary.
  The writable NevFS provider serializes create, explicit-offset write, sync,
  rename, hard-link, and unlink operations. A conflicting rename leaves the
  original name/data intact. Its checksummed write-ahead record uses
  payload/flush, commit/flush, home/flush, and clear/flush ordering. Initd kills
  the provider with a committed record pending, requires the replacement to
  report replay, and reads the surviving hard link through the original namespace
  after both provider and vfsd restarts. Corrupt FAT32, ext4, and NevFS media still
  fail before readiness. The strict cross-build and all 25 host tests pass; all
  eight sanitizer fuzz domains pass; two isolated builds match across 104
  artifacts; the hostile-media suite passes all three cases; canonical QEMU
  regression passes 42/45/49 checks at 1/4/8 vCPUs plus a second consecutive
  clean 49-check SMP-8 run; and the capability-native allocation-failure build
  passes the same 42/45/49 matrix. The default QEMU suite
  runs only immutable bootstrap commands after disk cutover; the old
  pathname-spawn suite remains available with `--legacy-shell-suite` and is not
  closure evidence while its B6 migration is unfinished.

- The first B6 slice changed `SYS_EXEC` to consume a typed file capability carrying
  `READ | RPC | EXECUTE | EXECUTE_MAP`; it no longer copies a pathname or asks
  any EL1 VFS to select an image. The transitional legacy helper resolves
  `/bin/<name>` or an explicit path in EL0, closes the VFS handle, and invokes
  the capability-only syscall. The capability-native VM-failure unit receives
  its own executable as an explicit startup binding. Its runtime gate proves a
  successful commit and injected page-table/metadata rollback while preserving
  the running image and close-on-exec state. The active gate rejects invalid
  tokens, wrong/attenuated file capabilities, and bad argument buffers; the
  migrated legacy exec test also carries the executable-mode non-ELF case. This
  is only the eager-exec substep: per-service immutable namespace views, removal
  of implicit bootstrap handles, and the real remote-file/PagerFile handoff
  remain open. The strict
  build and all 25 host tests pass; all eight sanitizer fuzz domains pass; two
  isolated builds match across 104 artifacts; canonical QEMU regression passes
  42/45/49 checks at 1/4/8 vCPUs; and the capability-native allocation-failure
  kernel passes 45/48/52 checks, including three consecutive clean 52/52 SMP-8
  runs. Bundle-corruption, initd-death recovery, and all three hostile-media
  cases also remain clean.
- The B6 empty-view slice landed on 2026-08-14. Initd now derives one unique,
  immutable `Root=empty` namespace capability for each of the ten migrated
  empty-root service units and publishes it as the named `fs.root` startup
  binding. These views are nontransferable and expose only query and resolve;
  they contain zero mounts, grants, rights, or root identities. Vfsd recognizes
  their bounded object-ID range without retained policy state, so the same
  stable capability reconstructs its empty denial boundary after vfsd restart.
  The B5 consumer receives both its explicit full compatibility namespace and
  its declared empty root, proving that the latter cannot resolve NevFS, dev,
  proc, or account paths, rejects `..`, and cannot invoke mutation or mount
  administration. Named remains an explicit bootstrap-catalog exception, and
  `system-ro`/rule-derived views, implicit console/system/catalog removal, authd
  account-only cutover, and real remote-file/PagerFile exec remain open. The
  strict build and all 25 host tests pass; all eight sanitizer fuzz domains
  pass; canonical QEMU regression passes 44/47/51 checks at 1/4/8 vCPUs plus a
  second consecutive clean 51-check SMP-8 run; and the allocation-failure
  kernel passes 47/50/54 checks. Bundle corruption, initd-death recovery, all
  three hostile-media cases, and reproducibility across 104 artifacts also pass.
- The B6 system-root slice landed on 2026-08-14. Initd now assigns each
  `Root=system-ro` process a unique, stable namespace identity and supplies only
  its nontransferable `fs.root` capability. Vfsd reconstructs the view without
  retained policy state, presents the NevFS system provider directly beneath
  `/`, and limits it to lookup, enumeration, read, metadata-read, and execute-map
  rights. The hostile consumer reads `/test.txt`, resolves executable
  `/bin/true`, cannot see compatibility NevFS/FAT32/dev/proc presentation names,
  rejects `..`, cannot request write authority, and cannot invoke mutation or
  mount administration. The original capability preserves its identity, read
  path, and write denial after vfsd restart. The strict build and all 25 host
  tests pass; all eight sanitizer fuzz domains pass; canonical QEMU regression
  passes 45/48/52 checks at 1/4/8 vCPUs plus a second clean 52-check SMP-8 run;
  capability-native allocation-failure kernels pass 48/51/55 checks; bundle and
  initd recovery plus all three hostile-media gates pass; and two isolated builds
  match across 104 artifacts. The view still shares the transitional writable
  NevFS provider, so manifest-rule derivation, a separately immutable system
  image, implicit bootstrap-handle removal, authd's account-only cutover, and
  remote filesystem/PagerFile exec remain open.
- The B6 auth account-view slice landed on 2026-08-14. Initd now recognizes the
  exact compiled `Root=empty` plus sole `ReadOnly=/etc` rule, assigns authd a
  stable nontransferable namespace identity, and withholds the compatibility VFS
  startup binding. Vfsd reconstructs only the `/etc` presentation with lookup,
  enumeration, read-data, and metadata-read rights. Authd reads the real NevFS
  passwd and shadow files through remote-file shared-memory I/O; startup checks
  deny sibling system, dev, and proc paths, traversal escape, write, execute,
  directory mutation, and mount replacement. The original account view retains
  its identity, data path, and denial after vfsd restart, and a subsequent remote
  login request completes through that restarted path without minting a token.
  The dependency graph now starts storage and vfsd before authd without the old
  blockd/auth cycle. The strict build and all 25 host tests pass; all eight
  sanitizer fuzz domains pass; canonical QEMU regression passes 48/51/55 checks
  at 1/4/8 vCPUs plus a second clean 55-check SMP-8 run; allocation-failure
  kernels pass 51/54/58 checks; bundle/initd recovery and all three hostile-media
  cases pass; and two isolated builds match across 104 artifacts. This is one
  exact rule profile, not general rule composition: `PrivateTmp`, state/runtime/
  writable grants, separately immutable account storage, implicit bootstrap
  handle removal, and remote filesystem/PagerFile exec remain open.

- B6 closed on 2026-08-14. Initd now mints one nontransferable production
  namespace identity per service from `NEVA_NAMESPACE_UNIT_VIEW_BASE`; vfsd
  independently parses the verified `manifest.base` and derives empty/system-ro
  roots, read-only/no-exec, writable, state, runtime, and per-unit private-temp
  grants by longest presentation-prefix match. Writable grants never imply
  execute-map. The hostile consumer creates/reads/removes state data, writes its
  own private temp object, cannot execute writable data or acquire sibling paths,
  and proves `SYS_NS_LOOKUP("named")` is denied. Authd cannot resolve that other
  unit's temp object and retains only its no-exec account view plus explicitly
  declared console, system, and private credential authority.
  Initd no longer auto-injects console, system, or catalog handles: every retained
  bootstrap capability is an explicit compiled-unit binding, factory-spawned
  services and fork descendants cannot recover ambient catalog authority, and
  migrated libneva/shell code resolves startup handles by name rather than fixed
  slots. Provisiond verifies the account store through its writable `/etc` view;
  shell canonical reads use its remote `fs.root`.
  At the B6 migration point, NevFS `PagerFile` method 3 read the already-selected
  executable in EL0 and asked its administrative service port to seal an
  immutable eager snapshot. A
  consumer executes the real `/bin/true` snapshot through capability-only
  `SYS_EXEC`; method 2 remains the explicit C6 `NOT_SUPPORTED` boundary. No EL1
  pathname or VFS lookup participated in that handoff. C9 later retired this
  bridge, reserved method 3, and moved ordinary execution to method-2 VMOs.
  The immutable startup-capability page is reconstructed explicitly across
  fork and exec with refreshed process, generation, and nonce metadata, so
  sandboxed descendants retain named discovery without ambient fallback. The
  sealed init-death rescue path receives its own console-only startup page.
  The strict build and all 25 host tests pass; all eight sanitizer fuzz domains
  pass; canonical QEMU regression passes 51/54/58 checks at 1/4/8 vCPUs plus a
  second consecutive clean 58-check SMP-8 run; allocation-failure kernels pass
  54/57/61 checks plus a second consecutive clean 61-check SMP-8 run; corrupt
  bundle and initd-death recovery reach their sealed markers; all three hostile-
  media cases pass; and two isolated builds match across 104 artifacts.

- B7 closed on 2026-08-14. The typed device catalog now publishes VirtIO block,
  network, display, and input transports, while the production kernel source set
  no longer links the normal-runtime EL1 network, GPU, input, framebuffer,
  framebuffer-console, or multi-console implementations. EL1 retains only typed
  catalog/resource mediation, bounded DMA, IRQ delivery, crash-time reset, and
  the accepted early UART/panic path.
  Supervised `netd.service` owns VirtIO net behind an empty filesystem view and a
  stable `net.driver` activation remote. `tcpipd` transfers one 64 KiB shared
  region and event, then exchanges packets through separate 16-entry TX/RX rings
  with 1,514-byte packet bounds. The driver validates ring generations, counter
  distances, exact slot offsets, lengths, flags, and reserved fields before
  touching DMA; a deliberately corrupted header returns `INVALID_ARGUMENT`.
  Compositord now opens the GPU, keyboard, and mouse from its explicitly granted
  catalog, binds every IRQ to its service domain, creates bounded DMA domains,
  negotiates queues in EL0, flushes an 800x600 maximum scanout, and recycles exact
  input-event descriptors. Device-domain teardown masks IRQs, resets transports,
  advances generations, and invalidates mappings before initd restarts netd,
  tcpipd, or compositord and reconstructs their queues.
  The dedicated `b7-device-test` passes at 1/4/8 vCPUs with real VirtIO net/GPU/
  keyboard/mouse devices, packet-ring corruption, measured DHCP and compositor
  workloads, a QEMU-monitor-injected key event, and post-crash consumer recovery.
  The strict build and all 25 host tests pass; all eight sanitizer fuzz domains
  pass; canonical QEMU regression passes 53/56/60 checks at 1/4/8 vCPUs plus a
  second consecutive clean 60-check SMP-8 run; allocation-failure kernels pass
  56/59/63 checks plus a second consecutive clean 63-check SMP-8 run; corrupt
  bundle and initd-death recovery reach their sealed markers; all three hostile-
  media cases pass; and two isolated builds match across 105 artifacts. The
  repository has no supported physical ARM64 VirtIO GPU/input/network profile,
  so the conditional hardware gate is not applicable. The frozen ownership,
  ring, reset, and measurement contract is
  `docs/architecture/item-b-device-services.md`.

- B8 closed on 2026-08-14. Initd now supervises an EL0 `sessiond` with a
  manifest-derived namespace, one moved autologin proof, and a derived
  ProcessFactory. Only bootstrap init may derive that factory; it rejects UID
  zero, binds its first successful use to one non-root PID/UID, permits only one
  non-critical session domain and one UID-specific catalog port in production,
  and refuses spawn into initd's or another factory's domain. Domains and ports
  retain their owning factory and release exact quota counters through common
  teardown, including handle-publication rollback. B8 raised the scheduler's
  shared bound to 40 slots for the persistent session manager; C8 subsequently
  raises the same statically sized tables to 48 for the supervised terminal
  graph without introducing unbounded scans or allocation.
  Authd accepts autologin only through the typed activation port with the exact
  proof identity and returns a one-shot token bound to sessiond's caller PID.
  Sessiond applies UID 1000, creates the bounded user catalog, and spawns the
  shell with console, read-only System, its namespace view, and that catalog
  client only. Runtime probes reject pre-auth/root factory use, critical domains,
  initd-owned domains, foreign/system catalog lookups, manager-authority leakage,
  and `/etc/shadow` resolution while proving `/etc/passwd` remains visible.
  Session teardown waits typed Process exit and ServiceDomain empty events and
  uses no PID as administration authority. The distinct resource-domain versus
  future C7 process-group/session contract is frozen in
  `docs/architecture/item-b-session-policy.md`.
  The strict build and all 25 host tests pass; all eight sanitizer fuzz domains,
  all three hostile-media cases, bundle and initd recovery, the B7 device gate,
  and reproducibility across 106 artifacts pass. Canonical QEMU regression passes
  59/62/66 checks at 1/4/8 vCPUs plus a second consecutive clean 66-check SMP-8
  run. Allocation-failure kernels pass 62/65/69 checks plus a second consecutive
  clean 69-check SMP-8 run.
- B9 and Item B closed on 2026-08-14. The production kernel no longer links the
  general nameserver, ramfs/mount VFS, devfs/procfs, FAT32/ext4/NevFS, legacy
  block and filesystem format/journal policy, driver registry, VirtIO block,
  VirtIO console, or kernel file-proxy implementations. Boot registers only the
  early console and System mechanism; the fixed init and rescue images come
  directly from the verified BootBundle. Init receives eight explicitly named
  bootstrap capabilities and no VFS. Path-based syscalls 3 and 37 now return
  `NOT_SUPPORTED`; syscalls 11 and 12 expose only an owner-bound exact `named`
  bootstrap slot in the service runtime, and EL0 named no longer publishes the
  global `vfs` or `kmsg` compatibility entries.
  The new `kernel-service-boundary` host test inspects the shipped ELF symbol
  table and rejects every retired service entry point, while active boot probes
  verify the fixed catalog and pathname-spawn denial. The accepted EL1 boundary
  is limited to boot/early console, isolation and capability enforcement,
  scheduling/VM/IPC, typed IRQ/MMIO/DMA mediation, immutable executable-snapshot
  sealing/ELF validation, and bounded enforcement observability. Item C C6 still
  owns pager-backed VM objects, fault cookies, cancellation/recursion, and the
  EL0 page cache; Item B closes on its already-authorized `PagerFile` entry and
  no-kernel-VFS/path handoff rather than claiming those future VM behaviors.
  The warning-clean build and all 26 host tests pass; all eight sanitizer fuzz
  domains pass; canonical QEMU regression passes 60/63/67 checks at 1/4/8 vCPUs
  plus a second consecutive clean 67-check SMP-8 run; allocation-failure kernels
  pass 63/66/70 checks plus a second consecutive clean 70-check SMP-8 run. All
  three hostile-media cases, bundle-corruption and init-death recovery, the B7
  GPU/input/network consumer gate, and reproducibility across 106 artifacts also
  pass.

### [ ] C. Complete virtual memory and process primitives

Add guard pages, `mmap`/`munmap`/`mprotect`, copy-on-write fork, demand paging,
memory quotas, page cache, blocking wait/events, process groups, sessions, TTYs,
and close-on-exec semantics.

Progress:

- C0-C5 foundation contracts are frozen as v1 in
  `docs/architecture/item-c-foundation-contracts.md`: address layout, VM/status
  ABI, VMA transactions and quotas, PTE/TLB rules, counter events, blocking
  child wait, and close-on-exec flags. The C6 Pager/VMO contract is also frozen
  and implemented through its bounded policy-bearing EL0 page cache. The C7
  process/job-control contract is frozen as v1 in
  `docs/architecture/item-c-process-job-control-contracts.md`; the C8 TTY/PTY
  contract is frozen and implemented in
  `docs/architecture/item-c-tty-pty-contracts.md`.
- [x] C0 established typed bounded VMAs, the frozen user layout and guards,
  non-global EL0 mappings, kernel W^X/EL0-XN, ASID-qualified invalidation, and
  exact page ownership. Host, fuzz, and 1/4/8-vCPU fault/isolation gates are
  recorded in `docs/plans/item-c-vm-process-primitives.md`.
- [x] C1 added anonymous-private `mmap`, transactional `munmap`/`mprotect`,
  retained `PROT_NONE` frames, shrink-capable transactional `sbrk`, and common
  VMA placement for legacy `DONTFORK` SHM. Deterministic test-only injection
  covers VMA/retained metadata, PMM data frames, and partial page-table
  construction with exact content and accounting rollback at 1, 4, and 8
  vCPUs.
- [x] C2 added hard per-process reserved, committed-private, resident, shared,
  and pinned-page quotas; global no-overcommit credit with a protected system
  reserve; and lazy anonymous `mmap`, `brk`, and fixed-stack allocation. Typed
  lower-EL fault resolution, first-touch claim generations, transactional lazy
  user copies, `SIGBUS` exhaustion, and deterministic metadata/data/page-table
  failure injection preserve exact accounting under unmap, exec, exit, and OOM.
- [x] C3 replaced eager private-page copying with transactional COW fork.
  Frame-owned commit credits and per-frame claims serialize concurrent writers
  without holding the PMM lock across a page copy; permission faults revalidate
  and replace one leaf with ASID-qualified invalidation, while sole owners regain
  write access without copying. Tests cover 256 resident pages, parent/child
  divergence, read-only images, child exec, both exit orders, SMP writer races,
  ASID rollover, and exact metadata/page-table/frame-reference/COW-allocation
  rollback.
- [x] C4 added typed bounded counter events with read/write capability rights,
  atomic overflow rejection, intrusive FIFO waiters, absolute monotonic
  deadlines, nonblocking poll, signal interruption, and terminal revocation or
  destruction wakeups. One scheduler wait record now owns every blocking source
  and a sorted deadline queue; syscall 6 blocks for exact/any children with
  no-hang and ordered one-shot exit reports. Child reports are withheld until the
  safe reaper has released final thread-owned allocations, preserving exact SMP
  accounting. Stopped/continued reports remain C7 work. Item C remains open for
  later milestones.
- [x] C5 added process-local handle flags and the frozen get/set-flags ABI.
  Fork preserves flags; duplicate, attenuated, and ordinary IPC-transferred
  capabilities start clear. Successful exec atomically detaches `CLOEXEC`
  entries, advances their generations, and publishes the prepared address space;
  failed executable, VMA-metadata, and page-table preparation leaves tokens,
  rights, flags, references, and accounting unchanged. Last-reference callbacks
  run outside the capability lock, independently retained SHM mappings survive
  handle closure, and libsilt/TCC transient file handles default to close-on-exec.
  Item C remains open for C6 and later milestones.
- C6a froze the versioned pager/VMO contract, allocating typed `VmObject`,
  `Pager`, and `FrameGrant` identities plus the append-only syscall and wire
  records needed by the fault protocol. The first production slice creates
  anonymous `VmObject` capabilities with immutable identity, page-aligned
  size, maximum protection, query rights, and deterministic last-handle
  destruction. Object-backed `mmap` remains explicitly `NOT_SUPPORTED`; pager
  delivery, fault coalescing/cancellation, frame grants, and the EL0 page cache
  remain open C6 scope. The warning-clean build and all 27 host tests pass. The
  production EL0 VMO probe passes in the canonical QEMU suites at 1/4/8 vCPUs
  (61/64/68 total checks), including a second consecutive clean 68-check SMP-8
  run.
- C6b implements `PAGER_CREATE` and the typed, nontransferable `Pager`
  administration object. Creation requires the caller's active receive-domain
  binding and administrative service-port authority, retains the exact domain
  and port, snapshots its generation, and enforces the frozen cache limit before
  publication. Query, invalid-input, wrong-record-size, real transfer denial,
  last-close, and retained-authority lifetime checks pass in host and production
  EL0 tests. Pager delivery, frame grants, coalescing/cancellation, pager-death
  propagation, wired bootstrap mappings, object-backed mappings, and the EL0
  page cache remain open C6 scope; syscalls 60-65 still return `NOT_SUPPORTED`.
  The warning-clean build and all 28 host tests pass. Canonical QEMU regression
  passes 62/65/69 checks at 1/4/8 vCPUs plus a second consecutive clean 69-check
  SMP-8 run.
- C6c implements `VMO_CREATE_PAGER` and the production `PagerFile` handoff.
  The provider, not the consumer, constructs the versioned create record from
  stable filesystem/object/generation identity and its immutable protection
  ceiling. EL1 validates typed Pager authority, pager generation, page-aligned
  bounds, flags, stable identity, and W^X before publishing a typed VMO; the VMO
  retains its Pager independently of both handles. Host tests cover malformed,
  stale, W+X, allocation-failure, identity, and reference rollback paths. The
  real NevFS service transfers a read/execute VMO to its consumer, which verifies
  its query fields and the still-explicit object-backed `mmap` refusal. Frame
  grants, request delivery/coalescing/cancellation, pager-death propagation,
  wired bootstrap mappings, and the EL0 page cache remain open C6 scope;
  syscalls 61-65 still return `NOT_SUPPORTED`. The warning-clean build and all
  28 host tests pass. Canonical QEMU regression passes 63/66/70 checks at
  1/4/8 vCPUs plus a second consecutive clean 70-check SMP-8 run.
- C6d implements the internal typed `FrameGrant` lifecycle needed before a
  pager fault cookie can be exposed to EL0. Each grant binds an exact
  Pager/VMO/generation/page/cookie tuple, owns one zeroed private frame, retains
  both authority objects, and leaves request accounting to its owning request.
  Its typed query exposes immutable identity; map creates one wired, non-executable,
  non-inheritable reserved pager VMA per service thread and charges pinned-page
  quota. Explicit unmap, exec, process teardown, quota rejection, metadata,
  frame, and page-table failure paths restore exact VMA/quota, PMM reference and
  pin, object-reference, and Pager-counter baselines. Host tests also prove
  ordinary `munmap` cannot remove the reserved grant view. No grant or cookie is
  yet published to EL0: object-backed file mapping, request delivery,
  coalescing/cancellation, grant transfer/consumption, pager-death propagation,
  and the EL0 page cache remain open; syscalls 61-65 still return
  `NOT_SUPPORTED`. The warning-clean build and all 29 host tests pass. Canonical
  QEMU regression remains 63/66/70 checks at 1/4/8 vCPUs plus a second
  consecutive clean 70-check SMP-8 run.
- C6e implements the bounded internal pager-request state machine. A
  `PREPARING` record reserves the exact VMO identity/generation/page key and one
  Pager in-flight charge before frame allocation, so a concurrent duplicate
  returns `BUSY` without allocating a second frame. Active duplicates coalesce
  onto the same monotonic nonzero cookie and `FrameGrant`; reference and request
  bounds fail closed. Metadata/frame OOM and stale revalidation restore exact
  request, frame, object-reference, and counter baselines. The internal terminal
  failure path accepts only the frozen error set, revokes an exact wired mapping
  and owned frame, decrements the request charge once, rejects cookie reuse, and
  retains terminal metadata until all snapshots drain. Failed mapped-thread
  validation restores the grant and request to active state. The focused host
  test repeats a controlled concurrent collision twenty times. The warning-clean
  build, all 29 host suites, and all eight sanitizer-backed fuzz domains pass.
  Canonical QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including two
  consecutive clean 70-check SMP-8 runs. No fault waiter, service request,
  grant, or cookie is published to EL0: object-backed mapping, waiter
  blocking/cancellation, pager-death propagation, grant transfer and supply
  consumption, and the EL0 page cache remain open; syscalls 61-65 still return
  `NOT_SUPPORTED`.
- C6f implements the internal fault-waiter lifetime layer beneath production
  fault blocking and pager delivery. Each request owns a bounded 64-entry FIFO;
  every admitted waiter retains the exact scheduler thread and address space and
  snapshots its virtual page, access, VMO generation, and page index. Duplicate
  admission by one thread, bound/reference exhaustion, metadata OOM, closed
  address spaces, and dying threads fail without changing FIFO, lifecycle-pin,
  address-space-pin, frame, or request baselines. Terminal failure drains the
  exact frozen status in FIFO order and retains request metadata through the
  final waiter. Removing the last active waiter claims and cancels the request
  atomically, so no new waiter can enter between unlink and cookie termination.
  Focused host coverage exercises FIFO order, exact pin release, terminal
  ownership, bounds/OOM, and last-waiter cancellation, including twenty
  consecutive runs. The warning-clean build, all 29 host suites, and all eight
  sanitizer-backed fuzz domains pass. Canonical QEMU regression remains
  63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean 70-check
  SMP-8 runs. This slice does not yet attach waiters to
  `SchedulerWaitRecord`, block or wake a faulting thread, validate production
  pager VMAs, or publish a request/grant to EL0; object-backed `mmap`, service
  delivery, supply commit, pager-death propagation, and the EL0 page cache remain
  open, and syscalls 61-65 still return `NOT_SUPPORTED`.
- C6g attaches the internal C6f waiter to a scheduler-owned pager block without
  publishing the request protocol. Blocked admission links the waiter and
  installs the exact `SchedulerWaitRecord.source` in one Pager-to-scheduler lock
  transaction. The scheduler owns a separate waiter reference; terminal failure
  clears only the matching record, makes the thread runnable, queues `SIGBUS`,
  and releases scheduler/FIFO ownership outside the scheduler lock. Signal,
  rollback-unblock, and process-stop cancellation detach scheduler state and
  transfer its reference first, then unlink under the Pager lock, preventing both
  lock inversion and completion/cancellation use-after-free. Focused pthread
  coverage races terminal wake against scheduler cancellation twenty times per
  execution and proves that either side may win while the request, frame, thread,
  address-space, and quota baselines are restored exactly. This remains an
  internal pre-publication slice: the production fault path does not yet validate
  a pager VMA or enter this wait, no service request or grant is published, and
  pager-death/mapped-grant cancellation, object-backed `mmap`, supply commit, and
  the EL0 page cache remain open. The focused test passes twenty consecutive
  executions (400 controlled races); the warning-clean build, all 29 host suites,
  and all eight sanitizer-backed fuzz domains pass. Canonical QEMU regression
  remains 63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean
  70-check SMP-8 runs. Syscalls 61-65 still return `NOT_SUPPORTED`.
- C6h implements the reply-decoupled kernel-to-pager delivery seam. One
  `pager_request_publish` claim queues one exact `NevaPagerFaultV1` on the
  Pager's retained service-port generation under the fixed `NEVAPAGE`
  interface identity. Receive installs a rights-attenuated, nontransferable
  receiver-local `FrameGrant` handle and patches only that local token into the
  delivered record. Unlike ordinary borrowed service handles, the grant remains
  owned by the pager after reply; reply acknowledges delivery but neither
  completes the cookie nor wakes a fault waiter. Last-waiter cancellation and
  binding retirement remove queued or dispatched delivery, revoke any exact
  mapped grant through its pinned owner or dying-thread external-map reaper,
  terminalize the request, and
  drain blocked waiters with `SIGBUS`. The receive/cancel handoff publishes the
  invocation and its handles under the port lock, so an SMP cancellation cannot
  strand an untracked grant. Focused host coverage proves single publication,
  exact record identity, durable grant ownership, reply decoupling, and
  fail-closed delivery failure. The warning-clean build, all 29 host suites, and
  all eight sanitizer-backed fuzz domains pass. Canonical QEMU regression
  remains 63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean
  70-check SMP-8 runs. The production trap path still does not admit a pager VMA
  or call this delivery seam; object-backed `mmap`, supply/fail syscalls, cache
  residency, and the EL0 page cache remain open. Syscalls 61-65 still return
  `NOT_SUPPORTED`.
- C6i implements the authorized terminal half of pager request completion.
  `PAGER_FAIL` requires an exact typed Pager handle with `ADMIN`, rejects a
  nonzero reserved register and statuses outside the frozen terminal set, and
  consumes one live cookie. Commit cancels outstanding delivery, revokes the
  exact grant or wired mapping, releases the in-flight charge, and drains every
  FIFO waiter with the same terminal status and `SIGBUS`; invalid input leaves
  the request active and repeated completion is `STALE`. The production FSD
  startup probe exercises wrong-handle, zero-cookie, invalid-status, and stale
  rejection through syscall 62, while focused host coverage proves successful
  completion and exact thread, address-space, frame, request, and quota teardown.
  The focused test passes twenty consecutive executions; the warning-clean
  build, all 29 host suites, and all eight sanitizer-backed fuzz domains pass.
  Canonical QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including two
  consecutive clean 70-check SMP-8 runs.
  Object-backed `mmap`, explicit wake-to-signal delivery on a resumed fault
  frame, production trap admission, supply/cache residency, executable demand
  paging, and the EL0 page cache remain open. Syscalls 61 and 63-65 still return
  `NOT_SUPPORTED`.
- C6j closes the scheduler-to-signal handoff required before a pager-backed
  fault may block. Terminal pager wake marks `SIGBUS` as a synchronous pending
  signal, and every assembly path that can restore a selected EL0 frame now
  passes through one return checkpoint. An installed unblocked handler receives
  a forged signal frame whose `SIGRETURN` continuation skips the failed AArch64
  instruction; default, ignored, blocked, and nested synchronous delivery
  terminates before `eret`, preventing a terminal pager failure from becoming a
  refault loop. EL1 frames remain untouched. A scheduler safe point retires the
  prior exception stack before a fatal handoff, preserving consecutive-switch
  ownership. Focused host coverage distinguishes synchronous from ordinary
  signal-PC semantics and exercises every terminal disposition. The
  signal-return and pager lifecycle suites pass twenty consecutive executions;
  the warning-clean build, all 30 host suites, and all eight sanitizer-backed
  fuzz domains pass. Canonical QEMU regression passes 63/66/70 checks at 1/4/8
  vCPUs, including two consecutive clean 70-check SMP-8 runs. Object-backed
  `mmap`, production trap admission, supply/cache residency, executable demand
  paging, and the EL0 page cache remain open. Syscalls 61 and 63-65 still return
  `NOT_SUPPORTED`.
- C6k implements the first object-backed `mmap` publication boundary. A typed
  pager VMO is accepted only with read authority, requested protection within
  the intersection of its immutable maximum and write/execute-map rights, and
  a complete rounded range within the object. Private and read-only shared
  mappings are accepted; writable shared and anonymous-VMO mappings remain
  explicitly unsupported. Each original mapping owns one retained VMO reference
  through a bounded mapping record, while partial-unmap splits and fork clones
  retain derived VMA references. Failed publication, VMO-handle close, fork
  rollback, child exec, parent unmap, and process teardown release exactly once;
  final object destruction is deferred until no VM lock is held. Focused host
  coverage exercises middle removal, fork cloning, rollback, and safe final
  destruction for twenty consecutive executions. The production EL0 probe maps
  an executable NevFS pager VMO, closes the handle, inherits the untouched VMA,
  discards it on child exec, and unmaps it in the parent. The VMA is intentionally
  not admitted into the pager fault path yet: touching it fails closed without
  publishing a request. The warning-clean build, all 30 host suites, and all
  eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
  regression passes 63/66/70 checks at 1/4/8 vCPUs, including two consecutive
  clean 70-check SMP-8 runs. Production fault admission, supply/cache residency,
  executable demand paging, and the EL0 page cache remain open. Syscalls 61 and
  63-65 still return `NOT_SUPPORTED`.
- C6l admits a production missing-page fault from that object-backed VMA into
  the established pager transaction. The trap path pins the address space and
  mapping owner, snapshots and revalidates the exact VMA/object/page/access,
  links a scheduler-owned waiter before one-shot delivery, and holds no VM or
  Pager lock while blocking or invoking the service. The delivered FrameGrant
  includes exactly the inspect authority needed for its immutable query and no
  transfer authority. NevFS validates the fault/grant tuple and calls
  `PAGER_FAIL(IO)`; delivery rejection is itself terminal, so an invalid pager
  reply cannot strand the waiter. Completion revokes the grant, restores every
  request/frame/address-space/scheduler owner, and resumes the fault frame
  through exactly one synchronous `SIGBUS` handler before the existing
  fork/exec/unmap lifecycle continues. Same-domain pager recursion is rejected
  before request creation. Focused host coverage exercises scheduler-admission
  rollback, synchronous delivery failure, explicit terminal completion, and
  exact ownership baselines for twenty consecutive executions. The
  warning-clean build, all 30 host suites, and all eight sanitizer-backed fuzz
  domains pass. Canonical clean-media QEMU regression passes 63/66/70 checks at
  1/4/8 vCPUs, including two consecutive clean 70-check SMP-8 runs. Successful
  supply/cache residency, filesystem page-in, dependency-chain recursion,
  executable demand paging, and the EL0 page cache remain open. Syscalls 61 and
  63-65 still return `NOT_SUPPORTED`.
- C6m implements successful clean-page supply and bounded kernel residency.
  `PAGER_SUPPLY` requires the caller's typed Pager administration authority and
  the exact writable FrameGrant for the live cookie. Commit removes the wired
  pager mapping, transfers its PMM owner into one generation-qualified VMO page
  record, zeroes a short final page, revalidates and installs read-only or
  read/execute object-backed leaves for all still-valid waiters, consumes the
  receiver-local grant handle, and wakes without a signal. Resident plus
  in-flight pages share the Pager's hard limit; later missing mappings acquire
  the cached frame without another EL0 request, while last VMO destruction
  releases the owner and Pager charge. Forced PTE-publication failure rolls back
  every installed leaf, frame, request, waiter, scheduler/address-space pin, and
  quota before terminal `SIGBUS`. NevFS maps the grant, reads the requested
  `bin/true` extent through blockd, and supplies its exact valid byte count. The
  production probe maps the VMO twice, closes its handle, observes ELF bytes
  from the first supply and the second mapping's cache hit, then preserves
  fork/exec and both-unmap lifecycle. The focused pager suite passes twenty
  consecutive executions; the warning-clean build, all 30 host suites, and all
  eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
  regression passes 63/66/70 checks at 1/4/8 vCPUs, including two consecutive
  clean 70-check SMP-8 runs. Cache eviction/invalidation, dirty/writeback
  coherence, dependency-chain recursion, executed-instruction demand paging,
  and the policy-bearing EL0 page cache remain open. Syscalls 63-65 still return
  `NOT_SUPPORTED`.
- C6n implements generation-qualified clean-unused invalidation through
  `VMO_INVALIDATE(PAGER_INVALIDATE_DISCARD_CLEAN)`. The syscall requires an
  explicit typed VMO capability with `ADMIN`, a nonempty page-aligned range,
  zero `new_size`, and the exact current generation. Under the VMO-to-Pager
  lock order, it rejects the whole transaction with `BUSY` if a selected page
  has a live request, PTE/reference, or PMM pin. Commit atomically detaches all
  selected residency records and decrements the VMO/Pager charges, then releases
  their frames and metadata outside both locks; stale, malformed, busy, pinned,
  and already-empty cases preserve exact baselines. The production probe keeps
  a rights-bounded administrative duplicate after closing the originating VMO
  handle, proves mapped invalidation is busy, unmaps both supplied/cache-hit
  mappings, discards the page, observes zero residency, and reads identical ELF
  bytes through a fresh NevFS/blockd refill before final unmap. Focused coverage
  also proves pinned-frame rejection and idempotent empty-range discard for
  twenty consecutive executions. The warning-clean build, all 30 host suites,
  and all eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
  regression passes 63/66/70 checks at 1/4/8 vCPUs, including two consecutive
  clean 70-check SMP-8 runs. Truncate invalidation, dirty/writeback coherence,
  dependency-chain recursion, executed-instruction demand paging, and
  deterministic EL0 victim selection remained open at the C6n boundary.
  Syscall 63 rejected truncate; syscalls 64-65 returned `NOT_SUPPORTED`.
- C6o implements ADMIN-authorized, generation-qualified aligned shrink
  truncate for `RESIZABLE` pager VMOs. The call must describe the exact removed
  suffix. Preparation lifecycle-pins every live address space, inventories its
  affected PTEs, requires clean suffix frames to have only their cache and
  inventoried mapping references with no pins, and rejects stale, malformed,
  unauthorized, preparing, or terminating state without mutation. Commit
  retags surviving prefix residency and active prefix requests, removes suffix
  PTEs with ASID-qualified invalidation, advances size and generation once,
  detaches exact VMO/Pager charges, and releases frames outside the locks.
  Beyond-EOF requests are claimed before commit, then their deliveries and
  grants are revoked and their waiters receive terminal `SIGBUS` only after the
  new EOF is visible. The production NevFS probe supplies the first and last
  pages of the three-page `bin/true` VMO, truncates the mapped suffix, observes
  one preserved prefix resident page at the next generation, rejects a new map
  at EOF, and completes clean discard plus byte-identical block-backed refill.
  Focused coverage additionally proves non-resizable/stale/malformed/pinned
  rollback, mapped suffix release, suffix-request cancellation, and surviving-request
  retagging for twenty consecutive executions. The warning-clean build, all 30
  host suites, and all eight sanitizer-backed fuzz domains pass. Canonical
  clean-media QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including
  two consecutive clean 70-check SMP-8 runs. Dirty/writeback coherence,
  dependency recursion, executed-instruction paging, and deterministic EL0
  victim selection remain open; syscalls 64-65 still return `NOT_SUPPORTED`.
- C6p enables capability-authorized writable `MAP_SHARED` pager VMOs without
  making clean pages writable eagerly. The first write permission fault
  revalidates the VMA, resident frame, object generation, and page index, then
  reserves the next nonzero pending dirty generation under the VMO lock. It
  drops kernel locks, enqueues one kernel-origin `DIRTY` request to the Pager's
  immutable service-port generation with the dirty generation in `fault_cookie`
  and no FrameGrant, then commits the exact VMO dirty-page count. Competing
  writers yield on the pending generation; after commit the kernel remaps the leaf
  writable with ASID-qualified invalidation. Later write faults on the same page
  observe that generation and do not duplicate the notification. Delivery
  failure is retained on the exact dirty page for the later writeback boundary;
  clean discard and dirty-suffix truncate return `BUSY`. The production NevFS
  overlay probe supplies a read/write PagerFile page, performs two shared writes,
  observes exactly one dirty page and one generation-qualified EL0 notification,
  unmaps, and proves clean invalidation still refuses the dirty frame. The
  warning-clean build, all 30 host suites, and all eight sanitizer-backed fuzz
  domains pass. Canonical clean-media QEMU regression passes 65/68/72 checks at
  1/4/8 vCPUs, including two consecutive clean 72-check SMP-8 runs. `MSYNC`,
  `WRITEBACK`, exact-generation `PAGER_MARK_CLEAN`, writeback error reporting,
  dependency recursion, executed-instruction paging, and deterministic EL0
  victim selection remain open; syscalls 64-65 still return `NOT_SUPPORTED`.
- C6q implements the first durable writeback half-cycle through a bounded
  one-page asynchronous `MSYNC`. The syscall accepts exactly one aligned page,
  `NEVA_MSYNC_ASYNC`, and a zero deadline; it lifecycle-pins every live address
  space, validates every shared writable mapping of the exact resident frame,
  and write-protects those leaves with ASID-qualified invalidation before moving
  the dirty generation into one Pager-owned writeback record. EL1 sends the
  fixed `WRITEBACK` request with that generation in `fault_cookie` and transfers
  a read-only FrameGrant retaining the resident frame. The grant advertises the
  new immutable flag, maps read-only, cannot transfer frame ownership, and is
  revoked by `PAGER_MARK_CLEAN`. The EL0 NevFS provider copies the page, commits
  its journal and flush ordering, then completes the exact object/page/generation;
  duplicates return `STALE`. A successful completion decrements `dirty_pages`
  only when no concurrent writer created a newer generation. Delivery failure,
  provider failure, or a service reply without prior mark-clean restores the
  snapshot as dirty and records I/O failure; clean or absent pages are no-op
  success, while in-flight writeback blocks invalidate/truncate. The production
  probe writes `C6`, observes exact-generation durable completion and zero dirty
  pages, discards the clean frame, refills the same bytes through NevFS/blockd,
  and proves them again after provider and vfsd restart. Focused host coverage
  proves the read-only grant ABI and ownership baseline. The warning-clean build,
  all 30 host suites, and all eight sanitizer-backed fuzz domains pass. Canonical
  clean-media QEMU regression passes 67/70/74 checks at 1/4/8 vCPUs, including
  two consecutive clean 74-check SMP-8 runs. Synchronous deadlines, multi-page
  and invalidate-after-sync semantics, explicit writeback-error query/reporting,
  dependency recursion, executed-instruction paging, and deterministic EL0
  victim selection remain open.
- C6r implements synchronous one-page `MSYNC` with an absolute monotonic
  deadline. Each writeback record owns a terminal event that retains its exact
  `OK` or `IO` result for both blocked and racing late waiters. Concurrent
  synchronous calls join the same kernel-private writeback-attempt identity;
  timeout unlinks only the caller and does not cancel or mutate the provider
  transaction. Failed completion restores the exact dirty generation and makes
  every later synchronous call return `IO` until an explicit asynchronous retry
  succeeds. Public completion binds the immutable FrameGrant ID, while a private
  monotonic attempt ID binds the delivery callback; together they prevent a
  delayed duplicate or callback from an earlier failed delivery from terminating
  a new retry of the same public dirty generation. The production NevFS probe
  delays `T6` to prove `TIMED_OUT` plus successful join, injects one `E6`
  durability failure and observes retained `IO`, retries it asynchronously, then
  synchronously persists `S6`. Clean
  discard and block-backed refill reproduce `S6`, and provider plus vfsd restart
  preserve it. Focused event-state coverage proves retained terminal results.
  The warning-clean build, all 30 host suites, and all eight sanitizer-backed
  fuzz domains pass. Canonical clean-media QEMU regression passes 69/72/76
  checks at 1/4/8 vCPUs, including two consecutive clean 76-check SMP-8 runs.
  Multi-page batching, invalidate-after-sync, dependency recursion,
  executed-instruction paging, and deterministic EL0 victim selection remain
  open.
- C6s implements synchronous `MSYNC` batches of two through eight pages within
  one shared writable VMA and pager-backed VMO. EL1 preallocates every new
  record, FrameGrant, delivery context, and completion object, then revalidates
  the full range and every shared alias before atomically publishing the batch
  under the VMO-to-Pager lock order. Clean pages are no-ops; already-active pages
  join without duplicate provider delivery. One retained aggregate event
  completes only after every page reaches its exact terminal result, reports
  `IO` if any page fails, and preserves all admitted transactions after caller
  timeout. Invalid ranges fail before dirty-state mutation. The NevFS journal
  now persists a genuine two-page mutable file: the production probe dirties
  both pages, proves a three-page VMA overrun leaves both charges intact,
  times out without cancelling a delayed second-page transaction, joins the
  live batch, then reproduces `M0` and page-one `M1` after clean discard/refill
  and after provider plus vfsd restart. The warning-clean
  build, all 30 host suites, and all eight sanitizer-backed fuzz domains pass.
  Canonical clean-media QEMU regression passes 70/73/77 checks at 1/4/8 vCPUs,
  including two consecutive clean 77-check SMP-8 runs. Asynchronous multi-page
  ranges, invalidate-after-sync, dependency recursion, executed-instruction
  paging, and deterministic EL0 victim selection remain open.
- C6t implements synchronous `MSYNC | INVALIDATE` for the complete bounded
  one-to-eight-page C6r/C6s range. One aggregate completion owns the post-sync
  action: only after every exact generation succeeds does EL1 lifecycle-pin all
  live address spaces, revalidate the VMO/Pager generation and every frame
  reference, remove matching PTEs with ASID-qualified invalidation, and release
  clean resident owners while preserving the VMAs. Clean or absent ranges evict
  immediately. I/O failure retains the dirty resident page; a newer dirty
  generation or other eviction conflict returns `BUSY` without partial eviction.
  Timeout removes only the caller, so admitted writeback and eventual eviction
  remain live. The production probe exercises one-page timeout/join, injected
  durability failure, final one-page eviction, and two-page eviction; each
  successful path observes zero residency and refaults persisted bytes through
  the original mapping. The warning-clean build, all 30 host suites, and all
  eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
  regression passes 71/74/78 checks at 1/4/8 vCPUs, including two consecutive
  clean 78-check SMP-8 runs. Asynchronous multi-page ranges, dependency
  recursion, executed-instruction paging, and deterministic EL0 victim
  selection remain open.
- C6u extends `NEVA_MSYNC_ASYNC` to bounded two-through-eight-page ranges by
  reusing C6s atomic prepare/revalidate/commit. The caller releases its aggregate
  observation reference after admission, while record-attached batch members
  retain the transaction to terminal completion. Already-active pages join
  without duplicate provider delivery; clean or absent ranges are immediate
  no-ops, later failures remain dirty and synchronously observable, and explicit
  async retry bypasses the retained I/O refusal. The production probe redirties
  both pages as `A0`/`A1`, returns from async admission while a deliberately
  delayed page-one generation is still charged, then joins with synchronous
  invalidate, observes zero residency, and refaults both bytes through the
  original VMA. Invalid three-page admission leaves both dirty charges intact,
  and provider plus vfsd restart preserve `A0`/`A1`. Dependency recursion,
  executed-instruction paging, and deterministic EL0 victim selection remain
  open. The warning-clean build, all 30 host suites, and all eight
  sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression
  passes 72/75/79 checks at 1/4/8 vCPUs, including two consecutive clean
  79-check SMP-8 runs.
- A C6u SMP-8 follow-up reproduced an intermittent false writeback `IO`: the
  stable ServicePort received by reusable array-slot order, so a newer
  `WRITEBACK` could occupy a lower slot and overtake its matching older `DIRTY`
  notification. The NevFS provider correctly rejected the unseen generation as
  `BAD_STATE`, and the batch surfaced `IO` before the delayed page later became
  durable. Every queued service call now carries a nonzero monotonic admission
  sequence; receive dispatches the oldest sequence regardless of storage-slot
  reuse, and exhaustion fails closed before publication. A focused host test
  reproduces the lower-slot reuse ordering. The full 82-check SMP-8 suite passes
  ten consecutive stress runs after the fix.
- C6v closes pager dependency-chain recursion without extending the userspace
  ABI. Kernel-origin pager dispatch stamps the source pager identity on the
  servicing thread. Before a missing target page can create or join a request,
  EL1 checks one thread-owned source-to-target edge in an allocation-free graph
  bounded by `NEVA_MAX_THREADS`; a path from target back to source returns
  `BAD_STATE`, increments the target Pager's bounded reject counter, becomes a
  synchronous `SIGBUS`, and emits no recursive request. Terminal wake, scheduler
  cancellation, and pre-block rollback remove the exact edge. Focused host
  coverage proves three-edge acyclic admission, multi-hop and direct cycle
  rejection, one-edge-per-thread enforcement, middle-edge removal, and owner
  reuse. The warning-clean build, all 31 host suites, and all eight
  sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression
  remains 72/75/79 checks at 1/4/8 vCPUs, including two consecutive clean
  79-check SMP-8 runs. Those QEMU runs exercise the integrated dispatch stamp
  and wake/cancel paths but do not claim an executed cross-provider cycle;
  constructing one would require a test-only authority path absent from the
  production service graph. Executed-instruction paging and deterministic EL0
  victim selection remain open.
- C6w closes executed-instruction demand paging. After a provider's writable
  FrameGrant is revoked and its frame ownership is transferred, executable VMO
  supply cleans every data-cache line to the point of unification and
  invalidates every instruction-cache line using the CTR_EL0 line sizes before
  any RX leaf is published. The production NevFS probe locates a fixed
  position-independent leaf in the ordinary `/bin/true` file image, creates a
  fresh executable VMO, maps only the containing page RX, closes the VMO handle,
  and forks without reading the mapping. The child's first instruction fetch
  therefore produces an execute-class translation fault; EL0 supplies the page,
  the kernel performs cache maintenance, and the child resumes to return the
  exact sentinel before exiting successfully. Focused host coverage confirms
  executable supply performs one instruction synchronization and installs the
  RX object-backed mapping. The warning-clean build, all 31 host suites, and all
  eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
  regression passes 73/76/80 checks at 1/4/8 vCPUs, including two consecutive
  clean 80-check SMP-8 runs. Deterministic EL0 victim selection is the remaining
  C6 objective.
- [x] C6x closes C6 with a bounded policy-bearing page cache in EL0 `fsd`.
  Cache entries use `(filesystem ID, stable object ID, backing generation, page
  index)` rather than paths or transient handles. The provider retains one
  canonical administrative VMO capability per bounded backing entry and returns
  attenuated duplicates, so independent opens and mappings of the same backing
  identity share the same clean kernel residency. A dedicated two-page quota
  admits a miss only after deterministically invalidating the oldest clean FIFO
  entry; dirty entries are never selected, `BUSY` candidates are counted and
  skipped, and exhaustion fails the current request with `NO_MEMORY`. Kernel
  Pager statistics count successful cache hits, admitted misses, invalidations,
  and recursion rejects; the append-only `PagerFile.QUERY_CACHE` record exposes
  them together with the EL0 quota, resident-entry count, policy evictions, and
  busy victims. The service snapshots borrowed fault identity before terminal
  `PAGER_SUPPLY`, after which the delivery payload is no longer valid. Production
  QEMU coverage proves cross-mapping cache reuse, a real stable-key FIFO
  eviction, quota enforcement, exact counters, and preservation of the existing
  shared-dirty/writeback path. C6 is closed; C7 is next.
- [x] C7a freezes the complete v1 process/job-control mechanism contract and
  establishes the first production boundary on the existing stable typed
  Process capability. Syscall 66 and object types 38-39 are append-only
  allocations for capability-selected wait, JobControl, and ProcessGroup;
  group creation and wait remain explicit `NOT_SUPPORTED` boundaries.
  `Process.QUERY_JOB_CONTROL=6` requires `INSPECT`, validates the exact output
  record size and reserved argument, and reports a stable Process generation,
  nonzero monotonic state sequence, exact last transition, and opaque
  job-control identities that never authorize an operation. Normal publication
  starts running at sequence one, suspended resume advances to running, and
  exit advances to a terminal report under the Process lock. The production
  session manager
  queries the real shell Process and proves its exact running state plus zero
  unattached JobControl/session/group identity, while short-record and nonzero
  reserved calls fail before output. The warning-clean build, all 31 host
  suites, all eight sanitizer-backed fuzz domains, and reproducibility across
  106 artifacts pass. Full QEMU regression passes 75/78/82 checks at 1/4/8
  vCPUs with two consecutive clean SMP-8 runs. C7 remains open; JobControl
  authority creation and ProcessGroup lifecycle are next.
- [x] C7 closes the version-1 capability-native process/job-control boundary.
  Typed JobControl and ProcessGroup objects own generation-qualified identity,
  bounded membership, query-only recovery enumeration, attenuated signalling,
  and restart-stable manager ServicePort authority. Capability-selected wait
  accepts only exact direct-child Process or ProcessGroup capabilities and
  returns ordered, at-most-once stop/continue/exit reports; a retained retired
  group remains a valid selector for reports already queued before detach but
  cannot signal or mutate. `SIGSTOP` and `SIGKILL` are uncatchable, `SIGCONT`
  resumes atomically, and stopped processes preserve the underlying event, IPC,
  child, sleep, or pager wait state even when stop races the wait commit.
  Nonterminal report saturation fails without a state transition, while exit
  retains its dedicated terminal slot. Fork publishes a stable child Process
  capability, inherits the exact group and ServiceDomain accounting, and rolls
  back transactionally; suspended spawn attaches before first execution, exec
  preserves membership, and exit detaches it. Initd retains JobControl and the
  manager ServicePort. A replacement sessiond validates query-only enumeration,
  recovers only the exact group generation, rebinds the next port generation,
  and serves the same scoped Remote already held by the live shell. Libsilt
  exposes the documented `getpgrp`/`getpgid`/`getsid`/`setpgid`/`setsid`/
  `killpg` subset through that EL0 manager without numeric authority. Production
  probes cover forged and stale selectors, rights attenuation, FIFO saturation
  and order, stop/continue over a concurrently committing IPC wait, fork/exec
  preservation, manager failure/recovery, and post-restart service calls. The
  warning-clean build, all 32 host suites, eight sanitizer-backed fuzz domains,
  reproducibility across 106 artifacts, canonical QEMU at 1/4/8 vCPUs with
  80/83/87 checks, two consecutive clean SMP-8 runs, and the injected VM
  rollback matrix at 1/4/8 vCPUs pass. C7 is closed; C8 is next.
- [x] C8 closes the version-1 EL0 TTY/PTY boundary. Object
  types 40-42 identify a controller, PTY master, and PTY slave transported by
  restart-stable typed ServicePort remotes. The contract fixes bounded queues,
  canonical/raw editing, echo and control characters, byte/EOF encoding,
  Event-backed retry, peer retirement, UART IRQ wakeup, PTY master leases,
  signal-only foreground ProcessGroup delegation, shell job capabilities, and
  rendered GUI acceptance. Numeric PIDs, session IDs, and group IDs remain
  metadata rather than authority.

  Supervised EL0 `ttyd` now owns the UART line discipline and eight bounded PTY
  pairs. PL011 receive interrupts wake an Event; canonical/raw input, exact
  erase/kill/EOF/echo, window state, atomic backpressure, master leases, and
  hangup remain outside EL1. Typed controller/master/slave remotes survive
  service replacement. Binding retirement completes the shared state Event,
  clients reacquire the replacement Event, and sessiond restores exact
  foreground ProcessGroup authority after ttyd restart.

  Libneva uses the inherited terminal slave for standard I/O with early-console
  fallback only during bootstrap failure. The shell retains bounded Process and
  ProcessGroup job records and implements `jobs`, `fg`, `bg`, foreground wait,
  and trailing `&`; foreground assignment precedes `SIGCONT`, avoiding fast-exit
  group retirement races. Real UART input drives `^Z`, `SIGTTIN` on a background
  read, `bg`, `fg`, and `^C`, then verifies that the shell regains its group.
  The compositor terminal owns a PTY master, drains output into its pixel grid,
  forwards keyboard input, refreshes the lease, and commits a changed surface;
  the retired PID-bound `IpcConsole` path is not used.

  The expanded supervised graph remains statically bounded at 48 threads and
  128 process-local handle slots. Focused ABI and runtime probes reject wrong
  object type, attenuated signal authority, and stale group generations, and
  cover line editing, raw mode, EOF, echo, window round-trip, queue saturation,
  explicit hangup, lease expiry, ttyd death/rebind, and foreground restoration.
  C8 is closed; C9 supplies the final Item C integration and audit gate.
- [x] C9 closes Item C integration, performance, observability, and superseded
  compatibility paths. All shipped EL0 images now use page-congruent 4 KiB
  `PT_LOAD` layout. Ordinary execution resolves a PagerFile VMO in EL0,
  prefaults only its bounded metadata and writable initializer pages, and asks
  EL1 to publish immutable segments as pager-backed VMAs. Writable initial data
  is private, BSS is first-touch, generation changes fail closed, and every
  failed loader transaction removes its areas, mappings, frames, backing
  references, and quota charges before the old image resumes. Verified
  BootBundle `File` loading remains the fixed pre-pager bootstrap exception.

  PagerFile method 3 and ServicePort method 5 are now reserved ABI holes; fsd's
  whole-executable buffer and the EL1 executable-snapshot implementation are
  removed. The shell and production filesystem probe execute the real
  `/bin/true` VMO and cross instruction-page boundaries through EL0 pager
  supply. Libneva console input now waits on the PL011 read Event instead of
  sleeping and polling. Earlier C3/C4/C8 gates already removed eager fork,
  polling child wait, and terminal polling from their production paths.

  `SYSTEM_RPC_ITEM_C_DIAGNOSTICS` exposes the fixed 152-byte
  `NevaItemCDiagnosticsV1` record: minor/COW/pager faults, live resident and
  committed-private pages, quota rejects, pager hit/miss/eviction and
  writeback outcomes, and event wake reasons. The record contains no pointer,
  address, PID, thread, or object identity. PTY master method 9 and slave method
  10 expose packed cumulative input/output backpressure rejection counters.
  Host ABI assertions freeze every new numeric value and layout.

  The `c9bench` shell probe validates live counter deltas and records a
  QEMU-relative regression baseline. The final measured tick coordinates were:

  | vCPU | touch 8p | copy 8p | COW | event x32 | pager miss | pager hit | TTY 32 B |
  | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
  | 1 | 24,951 | 12,154 | 526,386 | 9,981 | 146,752 | 25,635 | 699,674 |
  | 4 | 11,714 | 13,096 | 798,649 | 90,756 | 221,729 | 9,378 | 2,288,258 |
  | 8 | 27,691 | 17,391 | 1,484,052 | 138,522 | 1,317,703 | 10,726 | 6,090,670 |

  These are QEMU Cortex-A72/TCG regression coordinates with uncontrolled host
  placement, not hardware performance claims. The miss/hit columns time a
  real PagerFile tail-page round trip followed by a resident-cache fault; live
  diagnostic deltas distinguish those paths. Eviction policy remains
  independently exercised by the C6x two-page-cache probe.

  Closure evidence is the warning-clean build plus no-op rebuild, all 32 host
  suites, eight sanitizer-backed fuzz domains, 107-artifact reproducibility,
  full QEMU runs with 92/95/99 checks at 1/4/8 vCPUs, and two consecutive clean
  final 99-check SMP-8 runs. The exact-accounting injected VM matrix passes
  87/90/94 checks at 1/4/8 vCPUs. Fault-access, structured-panic, and all three
  corrupt-media fail-closed tests pass. Every QEMU run uses private temporary
  media. Item C is complete.

## Observed verification baseline

- The pinned Arm GNU 15.3.Rel1 toolchain completes the warning-clean cross-build;
  an immediate incremental build is a no-op, and generated dependency records
  track kernel and userspace headers.
- Two isolated builds produce identical SHA-256 digests for all 107 shipped
  kernel, application, runtime, and filesystem artifacts. Kernel ELF load
  segments are independently checked as RX, R, and RW.
- All 32 host suites pass. Sanitizer-backed libFuzzer harnesses eight domains for
  5,000 ELF, DTB, filesystem, init-manifest, boot-bundle, filesystem-service,
  service-format, and network-protocol inputs without a finding.
- Full QEMU runs pass 92 checks at 1 vCPU, 95 at 4 vCPUs, and 99 at 8 vCPUs,
  including exact IPC pairing, real TCC output execution, revocation identity,
  hostile pointers, handle exhaustion, transactional C1 VM operations, C2 quota
  and demand-fault behavior, C3 COW fork, C4 event/blocking-wait behavior, C5
  close-on-exec commit/rollback behavior, C6 typed pager lifecycle, C7 typed
  process groups, ordered reports, blocked-stop restoration, fork/exec
  inheritance, manager restart, C8 UART and GUI TTY paths, PTY lifecycle,
  capability-backed shell job control, capability-qualified background job
  signals, foreground restoration, VMA ownership
  and return-handoff behavior, the Item B baseline, and SMP stress. The current
  C9 tree passes two consecutive final full 99-check SMP-8 runs. The earlier
  FIFO-corrected tree passed ten consecutive full 8-vCPU stress runs, and the
  earlier C4 lifecycle handoff
  also passed five consecutive 8-vCPU runs. The injected VM kernel separately
  passes its 87/90/94-check capability-native allocation rollback matrix at
  1, 4, and 8 vCPUs, including two consecutive final SMP-8 runs. The B7 device
  gate also renders PTY output through the compositor while exercising the
  GPU/input/network workload.
  Test media remain byte-identical because each QEMU session uses private
  temporary copies.
- Fault-access and structured-panic injection pass. FAT32 oversized geometry,
  ext4 unsupported incompatibility bits, and inconsistent NevFS free counts all
  fail closed in dedicated corrupt-media boots.
