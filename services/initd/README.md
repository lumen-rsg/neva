# Neva initd

`services/initd` is the production capability-native service manager for Audit
Item B. The transitional `apps/init.c` is no longer in the boot path.

The project owns:

- the bounded `NevaUnitManifestV1` wire format and fail-closed freestanding
  parser;
- dependency closure, conflict detection, and deterministic transaction
  planning;
- the generation-aware service state, readiness, watchdog, restart/backoff, and
  rate-limit engine;
- the host-side `unitc.py` compiler and declarative unit sources;
- the Neva-specific process/control backend; and
- native contract and state-machine tests.

The core under `src/` has no allocator or hosted-library dependency and is built
unchanged into native tests and the EL0 image. Platform operations are behind
`InitBackendVTable`; unit policy must not call Neva syscalls directly.

## Current integration status

The component builds `initd.elf` and a compiled manifest into the authenticated
kernel-embedded BootBundle. EL1 loads only fixed initd. The capability backend
opens service images through BootBundle, creates per-unit service domains, injects
the complete named capability set atomically, and authenticates readiness and
watchdog messages through dedicated stable ports. The former legacy backend has
been removed.

## Unit source

Unit source uses bounded INI sections. `unitc.py` rejects unknown sections and
keys, duplicates, missing references, self dependencies, hard/ordering cycles,
invalid limits, overlapping writable filesystem grants, and record/string limit
overflow. Named root identities are serialized explicitly. Nonempty filesystem
sources and all presentation targets must be canonical absolute paths without
empty, `.` or `..` components; the freestanding decoder rechecks this boundary.
Initd consumes only the compiled manifest during early boot.

Requirement edges and ordering edges remain distinct in the source. In manifest
v1, a hard `Requires=` dependency must reach readiness before its dependent starts;
`After=` and `Before=` add ordering without pulling a unit into a transaction.

## Build and test

The root Meson build produces the manifest and EL0 image. The same build registers
the native `initd-core` and `initd-unitc` tests. Focused verification is:

```sh
meson compile -C build-meson initd-app initd.manifest
meson test -C build-meson --print-errorlogs initd-core initd-unitc
```

The full native gate remains:

```sh
meson test -C build-meson --print-errorlogs
```
