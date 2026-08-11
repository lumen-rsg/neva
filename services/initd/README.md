# Neva initd

`services/initd` is the capability-native service manager project for Audit Item
B. It is deliberately separate from the transitional `apps/init.c` boot script.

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

The component builds an `initd.elf` image and a compiled `initd.manifest`, but the
kernel continues to boot the transitional `init.elf`. The new image must not become
the production init until Item B B1 supplies atomic spawn-from-capability,
service-domain, stable service-port, and named bootstrap-handle mechanisms. The
temporary Neva backend is explicitly isolated so it can be deleted at that cutover.

This staging is intentional: replacing the boot image while readiness and
capability injection are unavailable would turn declared contracts into timing-
based behavior.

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
