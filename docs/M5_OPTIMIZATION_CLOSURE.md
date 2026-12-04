# M5 Optimization Consolidation and Final Validation Plan

Status: source investigations M5.0–M5.8 are closed. The adopted resource
changes are the reusable audio mixer output buffer and interruptible
disk-monitor stop waiting. The shared power observer and opt-in incident trace
are reliability infrastructure, not demonstrated efficiency gains. The four
M5.9 AC comparison recordings are complete as exploratory single-pair
evidence. A later 48m14s Normal/CFR run completed across battery, Windows
Energy Saver, and AC transitions with zero missed CFR slots and full media
accounting; it was 1080p30, lacked discrete A/V markers, and does not close the
remaining M5.9 cells. See
[`REAL_WORLD_POWER_TRANSITION_RECORDING_2026-12-04.md`](REAL_WORLD_POWER_TRANSITION_RECORDING_2026-12-04.md).
A later 16m40.5s clean Release Normal/CFR battery recording at the same 1080p30
profile also had zero missed slots, a complete full decode, and strictly
increasing packet timestamps; its decoded-content marker check and loopback
activity are unverified. See
[`REAL_WORLD_BATTERY_RECORDING_2026-12-04_16-50-59.md`](REAL_WORLD_BATTERY_RECORDING_2026-12-04_16-50-59.md).
Remaining M5.9 transition/marker cells are still outstanding. No energy-saving
claim is made.

## Consolidated M5 decisions

| Phase | Implemented production change | Investigated and retained/rejected | Evidence and open limitation |
| --- | --- | --- | --- |
| M5.0 performance audit | None | Use measurements before optimization. | Matched exploratory motion profiling was completed; earlier adaptive CPU-overhead figures varied by run and are not treated as representative. |
| M5.1 power observation | Shared read-only AC/DC, Energy Saver, scheme, notification, and reconciliation snapshots used by CFR and adaptive paths; no automatic runtime stream-format change. | Preserve user-selected quality and current startup behavior. Do not alter Windows power settings or apply blanket EcoQoS/affinity. | Normal/CFR short AC-to-battery check passed. The 48m14s Normal/CFR recording also completed battery-to-AC and Energy Saver transitions with six notifications, no stale/overflow notifications, and unchanged stream configuration. Its saved per-transition latency field was stale; source fix and deterministic regression are included in this checkpoint. Adaptive battery-to-AC notification arrived in the earlier trial, but that workload missed 199/1,800 updates and included multiple transitions; one valid adaptive transition is still pending. |
| M5.2 scheduling | Opt-in bounded controller/audio incident histories and structured export. | No affinity, core unparking, priority escalation, or EcoQoS change. | The seven missed CFR deadlines in the 32m32s battery recording clustered in one incident; its cause remains unknown. The new desktop incident trace has not yet captured a recurrence. |
| M5.3 GPU conversion | None. | Retain D3D11 WGC conversion, cached input views, and preallocated NV12 outputs. | `VideoProcessorBlt` API wall-time probe did not measure GPU execution. No production conversion waste was demonstrated in the tested motion run. |
| M5.4 Quick Sync | None. | Keep Intel Quick Sync H.264 and low-latency mode enabled; no oneVPL, D3D12 Video, HEVC, or MFT-selection rewrite. | Low-latency-off had higher output latency and one 70 ms A/V marker outlier (14/15 passed); different build provenance prevents a causal efficiency comparison. |
| M5.5 GPU memory | None. | Keep the ownership-safe 18-surface pool. | An isolated smaller-pool probe reduced DXGI allocation, but safe capacity under maximum concurrent ownership was not established. |
| M5.6 audio | Reuse the mixer output vector after warm-up in CFR and adaptive modes. | Reject tracked Media Foundation sample pooling; keep fresh MF samples/buffers. | Mixer allocation churn fell from 360,000 output allocations/hour to zero after warm-up; no consistent processing-time speedup was demonstrated. The tracked pool used more measured cycles. |
| M5.7 writer/storage | Disk monitor now waits interruptibly to its deadline and is notified on Stop. | Retain asynchronous writer, bounded queue limits, default Sink Writer throttling, disk-space threshold, and 10-second check interval. | Sustained recording had complete writer accounting and no writer failures. No physical disk I/O or energy attribution was collected. The 15-second drain deadline is not a hard upper bound on blocked vendor calls or `Finalize`; recovery remains M6. |
| M5.8 compiler | None. | Retain standard MSVC Release; defer LTCG, PGO, global AVX2, and targeted SIMD. | LTCG mixer medians were about 7.5% slower in the isolated probe; the app binary was slightly smaller, but this did not establish a whole-recorder benefit. |
| M5.9 integrated validation | Four AC comparisons, one 48m14s transition recording, and one 16m40.5s clean Release battery recording completed. | Keep conclusions exploratory; do not infer causal build improvements from one pair. | The 16m40.5s actual MP4 was independently full-decoded; 30,015/30,015 video samples and 130,062/130,062 writer samples, zero missed slots, strictly increasing packet timestamps. No decoded-content markers. See the linked battery report. Remaining bounded marker/power-transition cells remain open. |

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

The four planned recordings have been run using the previously accepted clean
Release baseline `75c271e` and latest clean Release checkpoint `88fc162`.
Both used 1280x720, 60 FPS, 5 Mbps H.264 Quick Sync, loopback-only 48 kHz PCM,
camera off, dirty-region filtering off, and the same synthetic continuous
motion workload. AC was connected, Balanced was active, and Windows Energy
Saver was off at both boundaries of each run. The workload delivered 3,600 of
3,600 updates in every run. However, the performance runner used continuous
PCM and did not emit the 15 planned discrete audio/visual markers. Therefore
these runs do not establish decoded-content A/V marker acceptance.

### M5.9 AC comparison results

Local raw evidence is preserved outside Git at
`C:\Users\Admin\Videos\Recordings\M5.9-final-20261204`. Baseline executable
hashes and run artifacts are in `baseline-75c271e`; latest artifacts are in
`latest-88fc162`. Both binaries were x64 MSVC 19.52.37029 Release builds with
Windows SDK 10.0.26100 and `/O2 /Ob2 /DNDEBUG`; source and executable hashes
are recorded in the local `build-provenance.json` and per-pair manifests.

| Build and mode | Recorder CPU | Wall interval | CPU utilization | Peak private | Peak working set | Video submitted/written | File size | Media check |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Baseline `75c271e`, Normal/CFR | 10.594 s | 60.765 s | 1.453% | 182.62 MiB | 183.83 MiB | 3,624 / 3,624 | 38.570 MB | Full decode, packet order, continuity, CFR stop boundary passed |
| Baseline `75c271e`, Power Saver/adaptive | 16.125 s | 60.718 s | 2.213% | 182.73 MiB | 183.92 MiB | 3,490 / 3,490 | 37.178 MB | Manual strict packet/cutoff/full-decode verification passed; marker check absent |
| Latest `88fc162`, Normal/CFR | 13.000 s | 60.563 s | 1.789% | 182.97 MiB | 185.16 MiB | 3,630 / 3,630 | 38.635 MB | Full decode, packet order, continuity, CFR stop boundary passed |
| Latest `88fc162`, Power Saver/adaptive | 12.469 s | 60.719 s | 1.711% | 183.11 MiB | 184.47 MiB | 3,331 / 3,331 | 35.531 MB | Strict VFR packet/cutoff/full-decode verification passed; marker check absent |

All four had complete workload accounting and zero workload missed updates.
Encoder and writer accounting balanced, with zero reported writer losses.
Surface lease high-water was 3/18 in the latest runs and no leases remained
after teardown/finalization. Adaptive heartbeat reported one refresh deadline
miss at 790.6 microseconds lateness in the latest run. Encoder output P95 was
4.096 ms for both latest modes; writer latency P95 was 128 microseconds CFR
and 256 microseconds adaptive. Adaptive packet-end A/V delta was 5.350 ms on
the baseline and 8.466 ms on latest. These are stream-end timing checks, not
decoded marker association.

| Build and mode | WGC captures | Encoder inputs/outputs | Writer samples (video + mixed audio) | Encoder output P95 | Writer P95 | Queue high-water | Surface leases |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseline Normal/CFR | 3,428 | 3,624 / 3,624 | 9,662 (3,624 + 6,038) | 8.192 ms | 128 μs | 2 packets | 3/18 peak; 0 final |
| Baseline Power Saver/adaptive | 3,492 | 3,490 / 3,490 | 9,528 (3,490 + 6,038) | 4.096 ms | 256 μs | 2 packets | 3/18 peak; 0 final |
| Latest Normal/CFR | 3,483 | 3,630 / 3,630 | 9,678 (3,630 + 6,048) | 4.096 ms | 128 μs | 3 packets | 3/18 peak; 0 final |
| Latest Power Saver/adaptive | 3,356 | 3,331 / 3,331 | 9,388 (3,331 + 6,057) | 4.096 ms | 256 μs | 3 packets | 3/18 peak; 0 final |

The writer's audio count in this table is mixed PCM submissions, not encoded
AAC packet count. Capture counts are WGC arrivals; adaptive coalescing was 2
captures on baseline and 26 on latest. No per-run GPU execution time was
collected.

The baseline adaptive runner's first verifier invocation was incompatible
with the current verifier's workload-event argument requirements and failed.
The failure and logs are preserved. The recording was then checked separately
with strict packet ordering, stop cutoff, and full decode; that verification
passed. This does not retroactively validate visual/audio marker content.

This remains an exploratory single pair: the baseline runs preceded the latest
runs, so build and run-order effects are confounded. Cross-build CPU differences
must not be attributed to the source changes. RAM was similar. No GPU engine,
physical energy, or battery-energy measurement was made. The workload event
logs contain no discrete marker events, so decoded-content A/V acceptance is
pending for all four comparison recordings.

The original planned 15-marker comparison is superseded for these preserved
trials by the actual continuous-motion/continuous-PCM workload description
above; do not describe the four runs as marker-verified. If marker validation
is still required for M5.9 closure, run only the specifically missing bounded
marker check rather than repeating these successful performance legs.

All four runs minimized other applications and retained the screen-coverage
guard. The comparison is exploratory and does not establish an energy saving
or a causal build-to-build performance change.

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
- One 48m14s Normal/CFR 1080p30 recording crossing battery, Windows Energy
  Saver on, AC connected, and Energy Saver off: full decode, zero missed CFR
  slots, balanced encoder/writer accounting, and zero surfaces after teardown.
  It had no decoded-content markers, loopback packets were not observed, and
  the saved per-transition latency field was stale; see the linked report.
- One 16m40.5s clean Release Normal/CFR 1080p30 battery recording: actual MP4
  independently decoded in full, with strictly increasing H.264/AAC packet
  timestamps, zero missed CFR slots, balanced encoder/writer counts, and zero
  surface leases at teardown. It had no controlled content markers; its
  9.321 ms stream-end difference is not the decoded-content A/V acceptance
  test. Loopback packets were zero and active system playback is unknown.
  See `REAL_WORLD_BATTERY_RECORDING_2026-12-04_16-50-59.md`.
- M5.7 writer audit and M5.8 compiler audit decisions in their linked reports.

These are configuration-specific evidence, not a substitute for the four
remaining power-condition M5.9 cells. In particular, they do not resolve the
earlier intermittent approximately 320 ms A/V displacement, sustained 720p60
battery motion, or the cause of the clustered seven-deadline incident.

## M6 handoff

M6 architecture and isolated feasibility work can proceed while the remaining
bounded M5.9 battery/Energy Saver cells and decoded-marker gap are tracked; do
not repeat the four completed AC performance recordings. See
[`M6_CRASH_RECOVERY_PLAN.md`](M6_CRASH_RECOVERY_PLAN.md). M6 should address
process termination during MP4 writing, `.partial.mp4` discovery and recovery,
durable finalization, device loss, and the fact that synchronous Sink Writer
calls cannot safely be force-cancelled by the current 15-second queue-drain
deadline. Close M5 only after its open validation items are passed or have
explicitly preserved, reviewed outcomes.
