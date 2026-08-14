# Item B3 EL0 Named and Activation Contract

Status: frozen v1 and implemented for B3.

This contract defines the normal-runtime discovery boundary. `named` is a
supervised EL0 service. EL1 retains only a fixed bootstrap mapping for the exact
name `named`; it is not a dynamic system-service registry.

## Bootstrap and authority

- Only the kernel-bootstrapped initd process may publish `named` through
  `SYS_NS_REGISTER`.
- `SYS_NS_LOOKUP` accepts only the exact bootstrap name `named`. All other names
  fail with an invalid handle.
- The bootstrap capability is the public catalog `RemoteObject`. It supports
  `NAMED_RPC_LOOKUP` only and is not transferable by callers.
- Initd constructs catalog ports and stable activation ports before starting
  units. System units receive their declared capabilities directly in the
  atomic B1 spawn transaction and do not perform textual discovery to start.

## Catalog views

Names are 1-31 bytes, NUL terminated, and contain only ASCII letters, digits,
`.`, `_`, or `-`. The catalog contains at most 16 entries.

| View | Lookup | Enumeration | Holder |
| --- | --- | --- | --- |
| public | bounded compatibility entries | denied | legacy EL0 clients |
| system | denied; dependencies are direct spawn bindings | denied | supervised units |
| admin | bounded entries | `NAMED_RPC_COUNT` | initd only |

Public entries are exactly the precomputed compatibility set: `console`, `vfs`,
optional `kmsg`, plus the stable activation objects `auth`, `compositor`, and
`tcpip`. B7 retired the `fb0`, `input0`, and `net0` aliases when their drivers
moved to explicitly granted EL0 device services. Unknown or hidden names return
`NOT_FOUND`.
`named` duplicates a retained master with the entry's fixed rights. Duplication
uses append-only syscall 55 (`SYS_HANDLE_DUP`) and intersects requested and
source rights, so publication cannot amplify authority. Unknown rights bits are
rejected and a stale source returns an invalid handle.

## Activation protocol

`SERVICE_ACTIVATION_RPC_RESOLVE` is method 1 on a stable activation
`RemoteObject`. A successful reply transfers a write-only legacy IPC endpoint.
Activation remotes permit synchronous and asynchronous calls. Their ports are
activatable, with queue and inflight limits of eight.

The port outlives each service process. A service receives the port and its own
domain capability from initd, queries the current generation, and binds using
that exact generation. Bind increments the generation. A stale expected
generation is rejected. When a binding disappears, already-dispatched calls
complete with `PEER_RESTARTED`; queued calls remain on an activatable port and
may be received by the next valid generation. Deadlines and per-caller slot
limits remain those of the B1 service ABI.

## Readiness authentication

Initd uses one bounded control port. `SYS_SERVICE_RECV` returns the immutable
caller PID in `x7`; initd accepts readiness or watchdog traffic only when that
PID matches the currently supervised process for the supplied unit ID and the
reported instance generation is current. A sibling unit therefore cannot forge
another unit's readiness even though the control transport is shared.

## Compatibility boundary

`neva_catalog_lookup()` is the bounded compatibility helper for ordinary EL0
applications. `neva_service_resolve()` performs catalog lookup followed by
activation resolution. Supervised system services instead consume exact startup
handles (`vfs`, devices, activation port, control, and intrinsic domain/process
objects). Dynamic kernel nameserver registration and inventory lookup are not a
normal service path after B3.

## Acceptance evidence

The B3 QEMU probe verifies the fixed bootstrap boundary, denied public
enumeration, hidden-name denial, attenuation without amplification, and live
resolution of all three activation services. Initd additionally terminates the
compositor, queues an asynchronous resolver while no binding exists, restarts
the service, observes a newer port generation, and receives the endpoint reply
through the original stable activation capability.
