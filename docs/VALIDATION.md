<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Validation

Validation policy is defined by the executable verification suite together with [Architecture](ARCHITECTURE.md). `make check` is the authoritative regression and quality-verification entry point, and `.github/workflows/ci.yml` verifies the exact `main` revision used for release qualification. CMake intentionally validates the application build rather than carrying a second copy of the regression-test graph.

The source/repository audit protects architectural ownership as well as formatting: source manifests must be complete, shared source groups must remain subordinate to the canonical source inventory, the private-application-state allowlist must exactly match its deliberate direct consumers, platform details must not cross declared presentation contracts, and build/release owners are checked by their durable responsibilities rather than retired implementation spellings.

Compilation, deterministic tests, sanitizers, portability checks, runtime GTK smoke tests and physical-device evidence cover different contracts and are not interchangeable. The Linux Verify job compiles the actual GTK typography/chrome probe and the clean-host installer job executes it after installing the real package and font catalogue. The test checks Pango-resolved families, Day/Night header contrast, window-control state colours and Settings activation, not CSS source spelling. Real canonical-name decimal clock and Hebrew calendar modules from the
pinned Common revision are installed during release qualification, and the
production presentation API is exercised with both Standard and decimal time
plus non-Gregorian dates. Missing installed calendar IDs must fail closed; they must not affect
time-only output. The regression tests cover civil-date rollover across a
deterministic UTC+10 zone and insufficient destination capacity without
truncated output. The application's shared timestamp capacity is statically
checked against Common's resource ABI maxima. The ordinary source smoke
independently exercises absent resources. Native Gregorian fallback and
System Settings' explicit Standard/Gregorian selection are both exercised
with undersized output buffers: failed libc formatting must leave "N/A"
intact and must not write beyond the supplied capacity. The authoritative
documentation gate fails closed if Clang or Doxygen is unavailable. Unsupported or inaccessible telemetry remains unavailable rather than being inferred from an untested environment.

Dependency preparation is outside verification. Git checkouts must already contain the parent-pinned Common revision, normally through recursive checkout or an explicit `make common-bootstrap`; Make and CMake validate that revision without performing hidden network or source-tree mutation.

Three offline build-time fonts must match the exact Common SHA-256 manifest; the retired, incompatible 1.000 archive is rejected. These build inputs are not installed as duplicate product-owned font resources, and no implicit network fetching occurs during ordinary verification.

Linux release qualification builds the installable artifacts once. Its artifact bundle also carries the authoritative `support/VERSION` and verified typography assets needed by downstream qualification, so clean-host installer testing and release sealing consume the qualified installer and typography artifacts. The source-download installer fetches System Monitor and Common at their embedded exact commit identities; clean-host qualification exercises those real HTTPS downloads, compilation and package installation before publication.

The bootstrap prerequisite regression executes the real bootstrap with an isolated
command PATH and no package-manager changes. It verifies that the ordinary
qualification path requests CMake, C++ compilation, Clang, Doxygen, Xvfb and
xauth while the explicit skip-tests path does not require test-only tools.
The installed package build retains CMake as a non-optional prerequisite.
The GPU active-clock reader independently closes its stream after read errors;
both the read status and close status must succeed before publishing data.

The production native installer has one optimisation policy: CPU-native tuning, LTO and trained two-pass PGO. The bootstrap fixes that policy for every production invocation, so caller options cannot select a weaker build; `--system-package-mode` changes only the privilege handoff used by managed installation and does not change optimisation.

Publish consumes only the sealed Verify bundle. New releases are staged as mutable drafts, their remote assets are byte-compared with the qualified bundle before publication, and an interrupted draft can restore those expected assets in place from the same sealed bundle without deleting repository state. Published releases identify the exact tested revision and remain immutable; publication and idempotent reruns both byte-compare every remote binary with the qualified bundle before succeeding. If a qualified current `main` carries a version whose tag already identifies another commit, publication is a no-op only when the intervening changes are confined to release-workflow maintenance; product-source reuse of an existing version is an error and must advance `support/VERSION`.

Generated build trees, package outputs and qualification scratch state are local workspace state rather than repository material. The Windows release recipe keeps intermediate files under `build/`, emits the qualified executable directly under its versioned release name and removes its startup-smoke marker after qualification; the root `.gitignore` is a narrow final guard against accidentally staging supported build outputs.

Optimized qualification retains executable checks in the desktop/presentation regression paths. These checks report a failing expression and terminate unsuccessfully independently of `NDEBUG`; Release compilation cannot silently turn the suite into a successful no-op.

## Windows message-loop termination

The Win32 shell must use a WM_QUIT payload only when GetMessageW returns zero.
An API error (-1) must return failure and synchronously destroy any live main
window so worker shutdown follows the same WM_DESTROY ownership path.
The native GUI startup smoke exercises normal window creation and destruction;
error-return injection remains outside automated Windows qualification.

## Windows registry metadata integrity

The native Windows backend probe uses a uniquely named volatile HKCU test key
and the production registry reader to exercise terminated and unterminated
REG_SZ, redundant trailing NULs, embedded NULs, empty values, REG_EXPAND_SZ,
wrong types and insufficient destination capacity. Invalid values clear the
destination; the test key is closed and removed on every result. No physical
GPU or administrator access is required.

## Windows process-worker restart

The native Windows backend probe exercises two complete worker
start/snapshot/stop cycles on the same runtime, verifying that a clean stop
does not poison the next worker with a stale stop request. It also checks
that an already-terminated worker handle is unavailable and that start()
reaps and replaces that terminated worker. The Win32 shell retries a failed
or terminated backend from its UI timer after a five-second monotonic delay
rather than retaining a permanent attempted flag. If cancellation
cannot finish within the bounded shutdown wait, the probe retains the
worker-owned allocation until process exit instead of risking use-after-free.

## Linux pressure telemetry integrity

The metrics regression rejects duplicate PSI keys and repeated `some`/`full`
records, malformed tokens, incomplete known records and an unterminated final
record (including a valid `some` record followed by truncated `full`). It verifies that
well-formed unknown extension fields and tab-separated records still parse,
and that rejected snapshots leave both availability flags cleared. The parser
owns native PSI semantics; generic numeric parsing remains Common-owned.

## Cached storage metadata completeness

The storage regression requires newline-terminated device-manager records and complete recognized property values. An unterminated record, oversized unrelated record after a valid prefix, or filesystem type exceeding its representation limit must reject the cache file and clear the output label. The reader checks both read and close results, and short caller buffers must fail without publishing a partial label; exact-fit buffers succeed. Test fixtures also close their streams on write failure.

## Thermal warning/fault boundary

The metrics regression checks that independently reported sensor warning and critical limits never collapse to equal thresholds at the accepted 50 C critical-input floor, including critical-only and equal-pair inputs. It separately verifies the 150 C warning-only saturation case. The input acceptance floor is not an output floor for a derived warning; a valid critical point at that floor must remain distinguishable from the earlier warning point.

## Recorded-process graph fidelity

The GTK graph-scale smoke verifies the existing renderer's real maximum-axis
contract under Xvfb. A dual-series plot starts at 100% for ordinary memory
percentages but must expand to represent a single process using more than one
logical core; the scale is quantised in 100-point increments. This test is
part of `make check`, not an alternative production renderer or a
source-spelling assertion. Recording format and parser validation remain
owned by the asynchronous-worker suite.

## Linux mountinfo completeness

The storage regression validates optional propagation fields and kernel
escaped paths, then checks corrupt IDs, device numbers, incomplete or
unrecognised octal escapes, embedded NUL, unexpected trailing fields, missing
the required separator and truncated final records. Valid prefixes followed
by malformed records must fail the visitor contract; the filesystem
collector must discard the prefix and reset its outputs. A valid empty file
is separately distinguished from incomplete input and a failed file read.
Independent statvfs failures continue to invalidate only their capacity.

## Maintained documentation updates

The already-published version guard compares executable and release-affecting source, while allowing standalone README and `docs/**` maintenance without fabricating a new binary version. Workflow-only fixes also remain exempt. All application source, build configuration, packaging and other non-documentation changes still require an advanced `support/VERSION` after publication. These exclusions must stay narrow; a document or build file must not be used to smuggle altered release assets under an old version.

## Exact civil UTC offsets

The temporal-presentation smoke fixture supplies a synthetic POSIX zone with a
seconds-bearing historical UTC offset (+00:19:32). It compares System Monitor's
rendering against Common's clock formatter with the exact +1172-second offset
and checks that an explicitly requested timezone label retains +001932.
This protects the Linux native-time adapter and the installed Common clock-resource path against the minute-only truncation
of `strftime("%z")` without coupling the test to a distribution's tzdata
release. Common remains the authority for nonstandard clock semantics.

## XDG TryExec lookup semantics

The isolated startup regression checks the native executable-availability
predicate against a real executable reachable only through a trailing empty
PATH component and an entirely empty PATH (current working directory). It also verifies that a directory
with search permission is not accepted as TryExec, without executing either
candidate. The backend owns this interpretation; GTK receives only the
resulting enabled state.

## XDG startup precedence and write containment

The startup backend smoke uses isolated XDG user/system autostart directories.
It verifies that a malformed higher-priority desktop entry masks a valid
system entry, a valid user Hidden override remains authoritative, an absent
user override reveals the system entry, and disabling a system entry writes
only a user-owned override. Invalid desktop IDs and mismatched source/origin
basenames must not result in writes or create paths outside autostart. The
regression runs as part of the canonical Make verification graph.

## XDG application catalogue precedence

The isolated catalogue regression verifies user-versus-system desktop-file
basename precedence independently of executable names. Hidden, malformed and
non-application user entries must suppress valid lower-priority files; a
user entry changing Exec must not retain the superseded system executable
alias. Ordinary executable, window-class and cgroup lookups must continue to
resolve only effective entries. Discovery never executes desktop commands.

## Unified process export selection

The selected-process regression exercises the same exported membership and
count functions consumed by both CSV and clipboard projection. It covers an
explicit group without a highlighted representative PID, a stale group member,
single-process identity matching, missing instance identity and incomplete
process/selection arrays. Empty or malformed selection never becomes a
plausible successful export; no GTK code owns another membership predicate.

## GTK process export reentrancy

The CSV save chooser runs a nested GTK event loop. A background scanner can
publish a replacement snapshot while the chooser is open, invalidating
previously borrowed process rows and group identities. Export must use the
current process selection only after the chooser closes; a selection withdrawn
during the dialog must fail explicitly rather than exporting stale data.
The plain-C export regression verifies PID/instance identity and CSV semantics,
but does not itself exercise GTK modal-event reentrancy. An interactive Xvfb
regression for that boundary remains additional coverage, not an existing
qualification claim.

## Process recording collision safety

The asynchronous recording smoke creates a previous CSV fixture, attempts to
open that exact destination through the production recorder, requires EEXIST,
and byte-verifies that its original content survives. The same suite then
opens a fresh destination and verifies queued samples drain in order. Filename
suffix selection remains with the GTK process-action owner and is bounded;
only an existing-name collision is retried. Permission and I/O failures are
reported rather than reclassified as collisions.

The same production asynchronous-worker smoke now verifies the recorder's
real emitted header and sample rows using the graph import parser. It checks
a PID exceeding 32-bit signed range, CPU usage exceeding one core, ASCII
decimal conversion independent of libc scanf locale, LF/CRLF records and
failure-atomic rejection of missing fields, excess columns, unterminated
rows, comma decimals, negative/NaN percentages, out-of-range memory and
integer overflow. The importer separately discards oversized physical
lines in full, refusing to reinterpret their fragments as new samples. Its
schema regression also rejects malformed local timestamps, impossible
Gregorian days, invalid clock/offset components and trailing timestamp data,
while accepting leap days and seconds-bearing historical UTC offsets.

## Background scan coalescing and upgrade recovery

The `scanner-coalescing-smoke` fixture blocks a synthetic backend scan, changes
requested enrichment through the public scanner API and proves that a request
already satisfied by in-flight work invalidates stale queued work. It also
verifies that the latest distinct request survives coalescing. The test uses
the production scanner implementation without depending on procfs timing;
live-backend and sanitizer qualifications remain independent.

Native installation delegates package replacement to a single `dpkg --install`
operation. Removing the working package first is prohibited because it creates
an unnecessary failure window. This does not imply fully transactional rollback
of failed Debian maintainer scripts: their recovery remains dpkg-owned.

## Linux efficiency-mode restoration

The process smoke test requires exact CPU-priority restoration after successful activation, rejects disable without a captured process instance, and verifies that activation never raises an already lower-priority process. When the kernel will not permit restoring the prior nice value, activation must fail before modifying scheduling state. The regression exercises both the permission-dependent path and a child already at low priority; an accepted activation may no longer pass with a failed restore.

## Windows handle-bound process operations

The native backend probe creates a disposable child process, verifies that a stale creation-time identity cannot change its priority or terminate it, applies a native priority class, round-trips its affinity on single-group hosts, and verifies forced termination. The portable affinity mask cannot describe multiple processor groups, so that boundary rejects the operation. The Windows Processes list exposes priority and explicit forced termination through a context menu; it captures the instance token before any nested menu or confirmation loop. Unix nice values, graceful termination, suspension, tree operations and efficiency policy remain separate unsupported contracts in this revision.

## Native source archive integrity

Release generation retrieves the exact parent and Common archives from GitHub codeload, records their SHA-256 digests in the small native installer, and requires successful independent verification before extracting or executing either archive. Missing or malformed digests prevent generator output. The offline installer regression generates deterministic fixtures and rejects a structurally valid tar archive with the wrong digest. An upstream byte-level archive regeneration requires a newly qualified installer; the installer never falls back to an unverified download.

## Offline Debian font provisioning

Package assembly uses the existing pinned font manifest and shared helper to prepare a verified 23-face seed. The package owns the deterministic compressed transport, not the shared font cache. Configuration extracts into a private temporary directory, verifies all 23 hashes before invoking the original helper, then removes the temporary seed. Release qualification verifies the archived seed and installs the native Debian package in a fresh network namespace with no external network access. Package assembly may retrieve missing font assets; ordinary build and regression targets do not.

## Bounded filesystem capacity sampling

Mount membership is validated before any capacity work is scheduled. Local and potentially remote or userspace mounts have independent detached-worker quotas and monotonic 350 ms collection deadlines. Timed-out records retain their identity but show unavailable capacity; a blocked worker cannot write into a retired caller snapshot, consume an unlimited thread count, or repeatedly occupy new slots for the same mount identity. The storage regression injects a deliberately blocked network reader, confirms local capacity and mount membership remain available, checks in-flight deduplication across refreshes, then releases the reader and requires capacity recovery.

## Replacement qualification programme

The new outcome-oriented programme is developed independently of the retired smoke-test design. During migration both gates are mandatory: the previous suite is not deleted until equivalent replacement contracts have been implemented and qualified. The new harness links the actual product objects, uses the real GTK toolkit, runs controlled native operations only on disposable children, and fails on incorrect observed outcomes. Its worker mode is suitable for sanitizer and race qualification. Test-only production state and permissions are not fabricated.

Required final coverage includes Linux and Windows telemetry accuracy, all supported process operations and permission boundaries, service/startup/session operations in isolated environments, history/export/snapshot persistence, full interactive page and theme behaviour, hardware-provider capability/error injection, repeatable install and uninstall, package integrity, and sustained workload/resource use. Unsupported platform features are recorded separately from passes. No completeness claim follows from a green build alone.

The replacement Windows runner independently compares physical memory with GlobalMemoryStatusEx, validates the identity of a disposable child against its creation FILETIME, changes its real priority and affinity, rejects stale identity operations, terminates it, and restarts the worker repeatedly. Known unsupported Windows pages and controls are reported as not qualified, never as passes. Linux additional contracts cover durable generation ordering, history retention and missing samples, real process recording and snapshot output, reversible XDG overrides without modifying the system original, and thermal/GPU availability.

See [Production qualification coverage register](QUALIFICATION.md) for the replacement coverage and remaining migration gaps. The new Linux tests are included in `make check` and run again under AddressSanitizer/UndefinedBehaviorSanitizer; the worker contracts also run under ThreadSanitizer. The pre-existing release and compatibility checks remain in force until retirement criteria are met.
