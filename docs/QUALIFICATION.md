<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Production qualification coverage register

A clean-sheet replacement must test the product's observable contracts, not simply
reproduce the previous collection of smoke tests. During migration the old
qualification gates remain mandatory. Retire them only when replacement tests
cover the corresponding production contract and pass on the relevant platform.
No check is considered passed merely because it was implemented or compiled.

| Contract | New qualification coverage | Outstanding independent evidence |
| --- | --- | --- |
| CPU accounting | Baseline, known arithmetic, idle, counter rollback, malformed record | Per-core holes, overflow, hotplug, workload comparison |
| Memory | Exact kernel total, fixture availability, native consistency | All accounting fields, malformed and overflow boundaries, SMBIOS |
| Storage | Sector conversion, latency, activity, counter rollback | Physical topology changes, device identity and real I/O load |
| Network | Native inventory bounds | Independent interface counters, loopback workload, link transitions |
| Pressure | True zero, missing full metric, invalid numeric input | Native pressure/load correlation, malformed permutations |
| Filesystems | Independent capacity, blocked reader, deduplication, recovery, malformed membership | Large namespace and concurrent collector stress |
| GPU / NPU | Explicit zero vs unavailable and thermal boundary | NVML, Intel, AMD, accelerator driver fixtures; physical hardware |
| Battery and peripherals | Native inventory bounds | Power-supply, BlueZ, HID++ protocol and device removal fixtures |
| Process identity/control | Linux and Windows disposable child, stale identity, priority and affinity, forced end | Linux tree control and CPU/I/O policy restoration, Windows suspend/resume, tree and graceful control |
| Process worker | Burst requests, repeated lifecycle, sanitizer and race execution | Deterministic failure injection and abandoned-worker ownership |
| History, recording and exports | Real persistence generation order, ring wrap and gap, recorded metrics, stale export selection, snapshots | Full schema/escaping, interrupted writes, collision/permission and reload tests |
| Startup | Isolated system/user overrides, enable/disable, path containment | Desktop visibility/TryExec, invalid precedence, app catalogue |
| Services and users | GTK pages constructed | Isolated D-Bus action/reply fixtures, permissions, session lifetime |
| UI | Real GTK all-nine-page navigation and small-display layout | Theme/font/graph/search/sort/dialog tests; Windows all-page parity |
| Time and calendars | No new independent tests yet | Civil offsets, duration, canonical independent resource integration |
| Installation | Existing gates retained | New artifact-focused package verification, corrupt archives, offline install, upgrade, rollback and removal |
| Platform compatibility | Existing strict build and portability gates retained | New 32-bit, sanitizer and dependency compatibility results |
| Long-run cost | Repeated worker lifecycle | Measured sustained CPU, memory, handle and thread growth |

The current Windows application is a preview with incomplete pages and operations.
The new Windows executable reports these gaps as **NOT QUALIFIED**, not as
successful feature checks. The release pipeline's existing preview policy is not
changed by introducing the replacement harness.

`make qualification-check` executes non-GUI Linux product contracts.
`make qualification-gui` drives the real GTK application under Xvfb.
`make qualification-workers` isolates worker and blocked-storage lifetime tests
for ThreadSanitizer. The Windows build recipe executes the independent native
Windows runner against the actual backends. All are mandatory in CI alongside
the older gates until the coverage migration is finished.
