# Item B8 User Session and Process-Policy Contract

Status: frozen v1 and implemented for B8.

This contract defines the boundary between supervised system units, authenticated
user managers, and user jobs. Authentication and session policy run in EL0. EL1
retains only credential application, typed process/domain objects, atomic spawn,
and bounded factory enforcement.

## Authority graph

Initd starts `sessiond` as a normal supervised service. Its atomic startup page
contains only:

- console and read-only System capabilities;
- a manifest-derived namespace view;
- authd's activation remote and one moved autologin proof;
- one immutable `shell` executable capability; and
- one moved, derived user `ProcessFactory`.

The autologin proof is a child `RemoteObject` minted from authd's existing port.
Only initd holds that port's administrative capability. Authd accepts the proof
through typed service IPC, checks its interface and object identity, reads the
locked `session` account through its account-only filesystem view, and returns a
one-shot credential token bound to the calling sessiond PID. Password requests
continue to use authd's existing bounded IPC endpoint; passwords and shadow data
never enter initd, sessiond, named, or the child shell.

The session namespace starts empty and grants only `/bin`, `/boot`, `/test.txt`,
`/etc/passwd`, `/etc/group`, the session manager's private temp, and its state
directory. `/etc/shadow` is not present. Sessiond may transfer this exact view to
its child but cannot mint or widen namespace policy.

## Derived user factory

`PROCESS_FACTORY_RPC_DERIVE_USER` is method 4. Only the kernel-recognized
bootstrap init process may call it on the root factory. The 88-byte
`NevaUserFactoryCreateV1` record contains a domain ceiling plus maximum domain
and port counts. Unknown flags, reserved data, critical-domain authority, and
limits above the root ceiling fail before publication.

The derived factory:

- rejects every operation while its caller has effective UID zero;
- binds on first successful operation to one non-root PID and effective UID;
- rejects use by a forked process, another UID, or a replacement PID;
- creates only domains owned by that exact factory;
- refuses spawn into initd or another factory's domain;
- creates nontransferable domain and port administration handles;
- permits only `NEVA_USER_CATALOG_INTERFACE_BASE + euid` ports; and
- enforces one session domain, one catalog port, eight processes, 128 handles,
  and the recorded VM ceilings for the production session manager.

Domains and ports retain their derived factory while live. Their destructors
release exact factory counters, so closing the manager's factory handle cannot
leave a dangling owner or bypass later accounting.

## User catalog and child boundary

Sessiond creates one non-activatable catalog port after applying its credential.
Method 2 reports one bounded entry. Method 1 accepts a numeric UID and returns a
duplicate of the session catalog only when it equals the manager's effective UID;
zero/system and foreign UIDs return `ACCESS_DENIED`.

The shell receives console, System, its namespace view, and the catalog client.
It does not receive auth, the autologin proof, the executable source, a process
factory, sessiond's process handle, or an administration handle for sessiond's
manager domain. Atomic spawn still installs the shell's intrinsic Process and
ServiceDomain capabilities for its own job domain. The runtime probe checks its
UID, own/foreign/system catalog outcomes, and passwd-visible versus shadow-denied
filesystem view before publishing the prompt.

## Lifecycle and Item C7

A service domain is a resource, capability-accounting, and teardown container.
It is not a POSIX session or process group. Item C7 implements job-control
membership and group signalling through separate typed capabilities; no
membership is inferred from a service-domain ID. C8 remains responsible for
foreground-group selection and terminal policy.

Sessiond owns the child Process and ServiceDomain capabilities and an attenuated
copy of initd's retained JobControl. It duplicates typed exit and empty events,
serves its catalog until the child exit event fires, requests domain termination
through the domain capability, waits for the empty event, and verifies zero
members. No B8 management message contains a PID as authority. Teardown ordering
is child Process exit, job-control group/session detach, domain termination, then
the empty event; the two membership locks are never held while invoking the
other subsystem.

## Acceptance gate

B8 is closed only when the strict build and host suite pass and QEMU at 1, 4,
and 8 vCPUs proves non-root factory binding, foreign-domain denial, exact user
catalog isolation, shadow denial, and event-driven teardown. Lifecycle-sensitive
SMP-8 runs must pass consecutively. B9 subsequently deleted the production EL1
and compatibility paths; its ELF-symbol and runtime gates, rather than source
relocation alone, provide the closure evidence.
