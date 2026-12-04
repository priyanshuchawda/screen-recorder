# M5 Optimization Consolidation and Final Validation Plan

Status: source investigations M5.0–M5.8 are closed. The adopted resource
changes are the reusable audio mixer output buffer and interruptible
disk-monitor stop waiting. The shared power observer and opt-in incident trace
are reliability infrastructure, not demonstrated efficiency gains. M5.9
integrated comparison and the listed power/scheduling follow-ups remain
outstanding. No energy-saving claim is made.

## Consolidated M5 decisions

| Phase | Implemented production change | Investigated and retained/rejected | Evidence and open limitation |
| --- | --- | --- | --- |
| M5.0 performance audit | None | Use measurements before optimization. | Matched exploratory motion profiling was completed; earlier adaptive CPU-overhead figures varied by run and are not treated as representative. |
| M5.1 power observation | Shared read-only AC/DC, Energy Saver, scheme, notification, and reconciliation snapshots used by CFR and adaptive paths; no automatic runtime stream-format change. | Preserve user-selected quality and current startup behavior. Do not alter Windows power settings or apply blanket EcoQoS/affinity. | Normal/CFR AC-to-battery short check passed. Adaptive battery-to-AC notification arrived, but that workload missed 199/1,800 updates and included multiple transitions. One valid adaptive transition is still pending. |
| M5.2 scheduling | Opt-in bounded controller/audio incident histories and structured export. | No affinity, core unparking, priority escalation, or EcoQoS change. | The seven missed CFR deadlines in the 32m32s battery recording clustered in one incident; its cause remains unknown. The new desktop incident trace has not yet captured a recurrence. |
| M5.3 GPU conversion | None. | Retain D3D11 WGC conversion, cached input views, and preallocated NV12 outputs. | `VideoProcessorBlt` API wall-time probe did not measure GPU execution. No production conversion waste was demonstrated in the tested motion run. |
| M5.4 Quick Sync | None. | Keep Intel Quick Sync H.264 and low-latency mode enabled; no oneVPL, D3D12 Video, HEVC, or MFT-selection rewrite. | Low-latency-off had higher output latency and one 70 ms A/V marker outlier (14/15 passed); different build provenance prevents a causal efficiency comparison. |
| M5.5 GPU memory | None. | Keep the ownership-safe 18-surface pool. | An isolated smaller-pool probe reduced DXGI allocation, but safe capacity under maximum concurrent ownership was not established. |
| M5.6 audio | Reuse the mixer output vector after warm-up in CFR and adaptive modes. | Reject tracked Media Foundation sample pooling; keep fresh MF samples/buffers. | Mixer allocation churn fell from 360,000 output allocations/hour to zero after warm-up; no consistent processing-time speedup was demonstrated. The tracked pool used more measured cycles. |
| M5.7 writer/storage | Disk monitor now waits interruptibly to its deadline and is notified on Stop. | Retain asynchronous writer, bounded queue limits, default Sink Writer throttling, disk-space threshold, and 10-second check interval. | Sustained recording had complete writer accounting and no writer failures. No physical disk I/O or energy attribution was collected. The 15-second drain deadline is not a hard upper bound on blocked vendor calls or `Finalize`; recovery remains M6. |
| M5.8 compiler | None. | Retain standard MSVC Release; defer LTCG, PGO, global AVX2, and targeted SIMD. | LTCG mixer medians were about 7.5% slower in the isolated probe; the app binary was slightly smaller, but this did not establish a whole-recorder benefit. |
| M5.9 integrated validation | Pending. | Compare earlier accepted baseline against latest clean Release, then fill only unresolved reliability cells. | Exact bounded matrix is below. |

Production adaptive mode remains opt-in; Normal/CFR remains the default. The
installed recorder, desktop shortcut, and `main` have not been changed by this
work.

## Wakeup review and change

The recording controller's waits are deadline- or work-notification-driven.
The power observer waits on notifications and reconciles every 60 seconds. The
diagnostics monitor samples at its configured five-second interval. The UI
refresh timer is 500 ms while a session is active and 2 seconds while idle; it
also refreshes camera-preview power information every five seconds. Those
periodic paths have product or monitoring behavior and were not changed here.

The disk-space monitor checked stop state by sleeping in 500 ms increments
between its configured 10-second disk checks. It now uses a shared, bounded
poll-state object and a condition-variable `wait_until`; Stop changes the state
and notifies while holding the wait mutex, preventing a notification from
falling between predicate evaluation and blocking. The worker waits behind a
publication gate until its thread handle and poll state are visible, so an
immediate callback-triggered Stop is safe. Concurrent Stop calls serialize
thread-handle ownership, then join outside the wait, thread, and poll-state
locks. The first disk check, threshold, interval, callback, restart, and
re-entrant stop behavior remain. Focused tests cover the wait-entry race,
prompt Stop during a long interval, immediate callback Stop, concurrent Stop,
restart, and destruction. `DiskSpacePollingTest.UsesConfiguredPollingDeadline`
checks that a 200 ms interval is honored rather than delayed to the former
500 ms cadence. Debug and Release CTest each pass 473/473. This establishes
the wakeup behavior by source and test; CPU/energy benefit has not been
measured. No other recurring wakeup change was justified by this audit.

`StorageManager::stopDiskSpacePolling` prevents concurrent callers from
joining the same `std::thread`, but it is not a completion barrier: a caller
that finds another caller already owns the moved join handle can return while
that other caller is still joining. Standalone callers must serialize restart
and object destruction against completion of the joining Stop. The production
`SessionController` lifecycle does this: `SessionMachine` permits only one
Recording/Paused-to-Stopping transition, rejects Start while Stopping, and
returns to Idle only after disk-monitor Stop has returned. Concurrent object
destruction remains outside the supported `StorageManager` contract.

## M5.9 bounded final validation matrix

The matrix separates a build-to-build comparison from current-build power
coverage. It does not compare unlike power states or treat app Power Saver as
Windows Energy Saver. Reuse accepted results listed under “Existing evidence
to reuse” rather than repeating them.

### 1. Matched build comparison — AC/Balanced, Windows Energy Saver off

Use the previously accepted clean Release baseline `75c271e` and one latest
clean Release build from the final M5 source checkpoint. Build both locally;
record commit, executable SHA-256, effective configuration, and runner hash.
Use one frozen 60-second, 1280x720, 60-update/s continuous-motion workload,
5 Mbps H.264 Quick Sync, loopback-only PCM, camera off, dirty-region filtering
off, and the same 15 discrete audio/visual marker schedule. Run four recordings:

| Build | Normal/CFR | App Power Saver/adaptive |
| --- | --- | --- |
| Baseline `75c271e` | 1 × 60 s | 1 × 60 s |
| Latest clean Release | 1 × 60 s | 1 × 60 s |

Minimize other applications before each desktop capture; keep the screen
coverage guard enabled. Compare CPU seconds, normalized CPU, private bytes,
working set, captures/conversions, encoder submissions, queue/surface peaks,
writer latency, file size, workload accounting, and media correctness. This
four-run single pair remains exploratory; repeat only an invalid leg or a
material result that requires confirmation. It does not establish energy
savings.

### 2. Current-build reliability cells

Run only these unresolved cells, each with a controlled marker workload and
independent verification:

| Cell | Power condition and recording mode | Duration / purpose |
| --- | --- | --- |
| Battery motion | Normal/CFR, 1280x720 60 FPS, Windows Energy Saver off, battery at or above 30% | 60 s; target the unresolved 720p60 battery-motion reliability issue. |
| Adaptive transition | App Power Saver/adaptive, battery to AC, one user-controlled transition, Windows Energy Saver off | 30 s; require complete workload events and exactly one transition, resolving the prior 199-missed-update trial. |
| Energy Saver steady state | Normal/CFR on battery with Windows Energy Saver on | 30 s; verify observed power state, unchanged requested stream configuration, accounting, decode, and A/V. |
| Energy Saver steady state | App Power Saver/adaptive on battery with Windows Energy Saver on | 30 s; same checks and explicit distinction between app mode and Windows state. |

Do not change power plans or Windows settings automatically. Perform physical
AC transitions and Energy Saver actions manually. If battery level or system
state is unsuitable, defer that cell; do not substitute a different condition.
Keep windows/apps minimized during each desktop capture and restore them after
the run. No long recording or broad workload matrix is planned.

### Acceptance for each recording

- Full workload accounting and valid full-screen coverage.
- Normal/CFR has zero missed scheduled slots in an accepted trial.
- No unexpected capture, encoder, writer, or unresolved-sample losses.
- Strict per-stream packet timestamp ordering and stop-boundary checks; full
  decode; audio continuity and marker A/V offset no greater than 40 ms.
- Correct resume keyframe where lifecycle action applies; all capture-surface
  leases released after teardown.
- Bounded queue/memory behavior and successful finalization.
- Start, transition, and stop power snapshots match the user-controlled state;
  resolution, codec, bitrate, and configured stream FPS remain unchanged.

If a failure occurs, preserve MP4, sidecar, workload event log, diagnostics,
power snapshots, executable hashes, and verifier output before changing code.
Do not repeat already accepted CFR transition, short normal-mode AC/battery,
adaptive battery A/V, storage, compiler, or encoder experiments.

## Existing evidence to reuse

- Normal/CFR short 720p60 functional runs on AC and battery, plus the corrected
  CFR battery stop-boundary/A/V acceptance.
- App Power Saver/adaptive battery marker trial: 7/7 pairs, 29.833 ms maximum
  decoded A/V offset, complete accounting; this is not a transition trial.
- Normal/CFR AC-to-battery notification smoke: valid workload and decoded
  media; no marker workload was included.
- One 32m32s Normal/CFR battery recording that crossed Windows Energy Saver:
  playable and fully decoded, zero writer failures, but seven missed deadlines
  leave the session incomplete.
- M5.7 writer audit and M5.8 compiler audit decisions in their linked reports.

These are configuration-specific evidence, not a substitute for the four
M5.9 cells above. In particular, they do not resolve the earlier intermittent
approximately 320 ms A/V displacement, sustained 720p60 battery motion, or
the cause of the clustered seven-deadline incident.

## M6 handoff

Once the bounded M5.9 cells pass or have explicit preserved, reviewed failure
reports, begin M6 crash recovery. M6 should address process termination during
MP4 writing, `.partial.mp4` discovery and recovery, durable finalization, device
loss, and the fact that synchronous Sink Writer calls cannot safely be
force-cancelled by the current 15-second queue-drain deadline.
