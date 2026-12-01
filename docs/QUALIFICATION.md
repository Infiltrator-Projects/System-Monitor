<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Production qualification coverage register

The former smoke-test regime has been removed from the current tree. The new
tests exercise production outcomes and are mandatory. This register records
remaining independent evidence, not a declaration that all domains are complete.
No check is considered passed merely because it was implemented or compiled.

| Contract | New qualification coverage | Outstanding independent evidence |
| --- | --- | --- |
| CPU accounting | Baseline, known arithmetic, idle, counter rollback, malformed record | QUALIFIED: 1.0.269 Verify run 46346291681, source job 141609242504, passed counter arithmetic, core disappearance/reappearance, overflow, missing event counters, native pinned workload and independent scheduler-counter comparison, including ASan/UBSan. These tests remain mandatory. |
| Memory | Exact kernel total, fixture availability, native consistency | QUALIFIED: 1.0.267 Verify run 46343600145, job 141600683537, passed native memory consistency, exact detail fields, refresh/missing values, overflow rejection, exact SMBIOS inventory and every truncated prefix; repeated under ASan/UBSan. These tests remain mandatory. |
| Storage | Sector conversion, latency, activity, counter rollback | Physical topology changes, device identity and real I/O load |
| Network | Native inventory bounds | Native interface identity and bracketed independent sysfs RX/TX byte-counter oracle passed in 1.0.271 Verify run 46540787122, source job 142278598632, including ASan/UBSan. Controlled network workload and link transitions outstanding; loopback is intentionally excluded from product inventory. |
| Pressure | True zero, missing full metric, invalid numeric input | Native pressure/load correlation, malformed permutations |
| Filesystems | Independent capacity, blocked reader, deduplication, recovery, malformed membership | QUALIFIED: 1.0.268 Verify run 46345620010, source job 141607099404 and Linux job 141607969579, passed native local capacity, blocked-provider deadline, deduplication and recovery, malformed membership, 96-mount four-collector stress and binary corruption rejection, including ASan/UBSan and ThreadSanitizer. These tests remain mandatory. |
| GPU / NPU | Explicit zero vs unavailable and thermal boundary | Generic accelerator and IVPU fixtures passed in 1.0.267, including ASan/UBSan; NVML, Intel and AMD GPU providers and physical hardware outstanding |
| Battery and peripherals | Native inventory bounds | HID++ wire-format fixtures passed in 1.0.267, including ASan/UBSan; power-supply, BlueZ and device removal outstanding |
| Process identity/control | Linux and Windows disposable child, stale identity, priority and affinity, forced end | Linux tree control and CPU/I/O policy restoration, Windows reversible CPU priority and EcoQoS, stale identity and repeated activation passed in 1.0.272 Verify run 46543275341, Windows job 142288240328; Windows efficiency failure recovery, native I/O policy, tree races and graceful tree edge cases remain outstanding; native graceful close and suspend/resume passed in 1.0.263; snapshot-based native tree suspend/resume/end with real descendants passed in 1.0.264 but regressed intermittently in 1.0.266; precise-clock discovery and bounded pre-action retries plus independent descendant thread verification passed in 1.0.267, Windows job 141601601868 |
| Process worker | Burst requests, repeated lifecycle, sanitizer and race execution | Deterministic failure injection and abandoned-worker ownership |
| History, recording and exports | Real persistence generation order, ring wrap and gap, recorded metrics, stale export selection, snapshots | Malformed CSV reload, exact TSV field normalization and atomic write failure preservation fixtures passed in 1.0.270 Verify run 46355882233, source job 141639740382, including ASan/UBSan; exact CSV schema/escaping, permissions and atomic preservation passed in 1.0.275 Verify run 46549351519, source job 142308352624, including ASan/UBSan. Production model reload, embedded-NUL/overlong/torn row recovery, duplicate recency and subsequent cumulative deltas passed the native and ASan/UBSan functional contracts in 1.0.278 Verify run 46550826442, source job 142313418733; Windows App History remains outstanding |
| Startup | Isolated system/user overrides, enable/disable, path containment | Application catalogue precedence, aliases and masking passed in 1.0.269, including ASan/UBSan. Desktop visibility, TryExec and startup precedence fixtures passed in 1.0.270 Verify run 46355882233, source job 141639740382, including ASan/UBSan; native Windows startup integration remains outstanding. |
| Services and users | GTK pages constructed | Typed D-Bus reply validation and failure-atomic inventory passed in 1.0.274 Verify run 46548441803, source job 142305236773: isolated native service merge, five action payloads, malformed replies, denial, reload failure and cancellation, including ASan/UBSan. Native Windows SCM service inventory and actual Services page passed in 1.0.280 Verify run 46555372669, Windows job 142330426996. Native service start/stop/restart and startup policy controls with a disposable SCM service contract added in 1.0.281 (execution pending). User-session lifetime, service permission and transition-failure recovery remain outstanding |
| UI | Real GTK all-nine-page navigation and small-display layout | Theme/font/graph/search/sort/dialog tests; Windows native physical-volume list and independent actual-system-volume GUI navigation contract passed in 1.0.278 Verify run 46550826442, Windows job 142315022159; full mount parity remains outstanding. Native Details page and independent live process identity, handles and Unicode executable-path GUI contract passed in 1.0.278 Verify run 46550826442, Windows job 142315022159; full details column/search/sort parity and remaining Windows pages outstanding |
| Time and calendars | No new independent tests yet | Civil offsets, duration, canonical independent resource integration |
| Installation | New archive fixture and CI package operations | QUALIFIED: 1.0.265 Verify run 46339424994, jobs 141588339018 and 141588971328, passed exact artifact integrity, disconnected installation, historical upgrade from hash-pinned 1.0.244, native rebuild/reinstall, launch, removal, and installed-state preservation after both corrupt archive cases. These checks remain mandatory for every revision. |
| Platform compatibility | Strict native-header compilation and native/i386 ABI probe | New 32-bit, sanitizer and dependency compatibility results |
| Long-run cost | Repeated worker lifecycle | Measured sustained CPU, memory, handle and thread growth |

The current Windows application is a preview with incomplete pages and operations.
The new Windows executable reports these gaps as **NOT QUALIFIED**, not as
successful feature checks. Full release qualification remains blocked while any required domain is OPEN.

`make qualification-check` executes non-GUI Linux product contracts.
`make qualification-gui` drives the real GTK application under Xvfb.
`make qualification-workers` isolates worker and blocked-storage lifetime tests
for ThreadSanitizer. The Windows build recipe executes the independent native
Windows runner against the actual backends. These are the sole native test suites. The full qualification gate must also pass before release sealing.

The authoritative completion status lives in `support/qualification-scope.txt`. Each OPEN entry requires independently executed, documented coverage before being changed to QUALIFIED. Missing evidence is a release blocker, not a waived test.
