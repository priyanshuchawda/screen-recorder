# M5 Power-Aware Recording Plan

Status: M5.1 shared power observation and policy foundation plus M5.2.1 bounded
incident diagnostics are implemented locally on `feat/m4.2-adaptive-capture`.
M5.1's adaptive Battery-to-AC workload acceptance remains pending. The incident
trace is opt-in and has not yet been exercised in a desktop recording. State
observation is read-only; no Windows power settings are changed and no Energy
Saver quality policy or energy benefit is claimed. See
[M5_SOURCE_PERFORMANCE_AUDIT.md](M5_SOURCE_PERFORMANCE_AUDIT.md) for source
audit confidence and the ranked optimization backlog.

## Existing behavior found in source

- `PowerStateMonitor` samples `GetSystemPowerStatus` and `PowerGetActiveScheme`.
  Unknown AC status and API failure stay explicit; a failed sample retains the
  last valid state and its timestamp instead of relabeling the system as AC.
- At session start, non-high-quality profiles are clamped on battery to at
  most 15 FPS, 1.5 Mbps, and 848x480. The explicit high-quality profile bypasses
  that clamp. The chosen stream profile is fixed for the file.
- A message-only observer registers for AC/DC, Energy Saver, active scheme, and
  explicit suspend/resume notifications using
  [`RegisterSuspendResumeNotification`](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-registersuspendresumenotification).
  It reconciles at startup, resume, notification, and every 60 seconds as a
  missed-event fallback. Window callbacks only copy bounded event data; API
  sampling and policy wakeups happen after message dispatch.
- CFR and adaptive use the shared `RecordingPowerPolicy`. Existing startup
  battery clamping remains limited to confirmed battery and non-HQ profiles;
  runtime transitions preserve the existing capture-cadence behavior. Encoder
  stream configuration remains fixed for each file.
- Audio capture threads register with MMCSS using the `Audio` task. The encode
  controller uses `THREAD_PRIORITY_ABOVE_NORMAL`. No process-wide or thread
  EcoQoS policy, processor affinity, or real-time priority is applied.
- WGC `MinUpdateInterval` is capability-checked and set from the selected
  capture FPS. Dirty-region conversion skipping remains an experimental,
  disabled path because the pilot observed no empty regions or conversion
  savings.
- Windows Energy Saver is observed and recorded, but does not alter recording
  configuration in this phase. Power scheme and battery telemetry are read-only.

## Evidence to carry forward

The three M4.2.7 AC/Balanced workload pairs are single-pair exploratory results.
Adaptive reduced recorder CPU and output size strongly for static content,
provided smaller files with near-flat CPU for scrolling, and showed little
submission/file-size reduction with higher CPU in one valid continuous-motion
pair. They establish neither repeatability nor energy savings. Keep the
separate battery 720p60 motion reliability issue open.

## Proposed policy boundary

Use one recording pipeline with a policy chosen before recording starts.
Keep codec, resolution, and container stream format fixed for the life of an
MP4. A runtime power transition may affect capture cadence and optional work
only when those changes preserve the declared timeline and visual-update
coverage. Always preserve audio continuity, timestamps, finalization, and the
user's explicit quality override.

Inputs for a future deterministic policy:

- AC, normal battery, or Energy Saver state.
- User-selected quality and explicit automatic-mode preference.
- Configured maximum FPS and resolution.
- WGC change cadence (conservative callback-based signal until validated
  dirty-region metadata is useful).
- Encoder capacity/backpressure and missed deadlines.
- Measured device capability and thermal/resource signals when trustworthy.

Use hysteresis and minimum dwell times to avoid policy oscillation. If a
requested quality cannot be sustained, report the measured limitation and
offer a user-controlled choice; do not silently change a high-quality stream
mid-file.

## M5 implementation and validation sequence

1. Add a power-state snapshot that distinguishes API failure, AC/DC/unknown,
   battery percentage, and Battery Saver/Energy Saver. Keep unknown explicit.
2. Prefer power-setting notifications for AC/DC and saver transitions, with a
   low-frequency poll fallback and lost-notification reconciliation.
3. Implement a pure policy with hysteresis, user override, and immutable
   per-file encoder configuration. Unit-test all transitions and failures.
4. Evaluate thread QoS narrowly. Preserve MMCSS for audio and deadline-critical
   work; measure any EcoQoS use on noncritical diagnostics or analysis threads
   independently. Never apply blanket process EcoQoS.
5. Compare matched static, scrolling, and motion profiles on AC, normal battery,
   and Energy Saver, including unplug/replug and saver transitions. Preserve
   the 30% battery floor when unplugged and use matched thermal conditions.
6. Measure recorder CPU time, thread scheduling, capture/conversion cadence,
   encoder queue residence, memory, GPU activity, and system energy only with
   reliable telemetry. Keep CPU, frame count, and battery percentage separate
   from energy claims.

## Expanded M5 scope

M5 covers the full capture-to-file path, not only power policy:

| Phase | Area | M5 question |
| --- | --- | --- |
| M5.0 | Integrated performance audit | Which costs are visible in source, and which are measured bottlenecks? |
| M5.1 | Power and scheduling | How should one recording behave on AC, battery, Windows Energy Saver, and the user's app mode? |
| M5.2 | CPU and hybrid-core scheduling | Which threads consume CPU or miss deadlines, and does QoS/core placement help? |
| M5.3 | Capture and GPU | How much time is spent acquiring WGC frames, converting BGRA to NV12, copying, and waiting on surfaces? |
| M5.4 | Hardware encoder | Is the current Quick Sync Media Foundation path limiting throughput or efficiency? |
| M5.5 | Memory and allocations | Which repeated allocations, retained samples, and surface leases matter at measured workloads? |
| M5.6 | Audio | What do packet, resampling, mixing, and synchronization costs contribute? |
| M5.7 | Writer and storage | Are queue residence, sink-writer blocking, or disk writes limiting the recorder? |
| M5.8 | Build optimization | Do release PGO, LTCG, or targeted SIMD changes improve measured hot paths? |
| M5.9 | Sustained system validation | Are performance, thermal behavior, and reliability stable across power conditions? |

Do not start an encoder-backend rewrite or broad compiler optimization before a
matched profile shows the relevant stage is material. Keep source-level
opportunities distinct from profiler-confirmed costs.

## Power-state vocabulary and policy boundary

The word “Power Saver” in the app is the opt-in adaptive recording mode. It is
not Windows Energy Saver. The policy and diagnostic model must keep these
independent dimensions separate:

1. **App mode:** Normal/fixed-CFR (the default) or app Power Saver/adaptive.
2. **Power source:** AC, battery, short-term/UPS, unknown, or API failure.
3. **Windows Energy Saver:** on, off, unsupported, or unavailable.
4. **Windows power scheme/personality:** observed system preference; the app
   must not change it.
5. **User recording selection:** requested FPS, resolution, bitrate, audio,
   and any explicit quality override.

The active MP4's codec and stream format stay fixed. A power transition may
change only a separately validated capture cadence or optional work. It must
not silently rewrite the user's explicit quality selection or switch encoder
mode mid-file. The existing startup battery clamp is a separate legacy policy
for non-HQ profiles; its limits and user-facing semantics should be reviewed
before redesign, not broadened by M5.

For future state detection, prefer registering for AC/DC and saver notifications
and reconciling from `GetSystemPowerStatus` after startup, resume, or missed
notifications. Microsoft documents `GUID_ACDC_POWER_SOURCE` and
`GUID_POWER_SAVING_STATUS` for these changes; the callback should publish a
small immutable state snapshot and wake policy code, not perform pipeline work
inside the window-message callback. Keep a low-frequency reconciliation path
until notification loss and lifecycle behavior are tested. See Microsoft's
[power event registration](https://learn.microsoft.com/windows/win32/power/registering-for-power-events),
[power-setting GUIDs](https://learn.microsoft.com/windows/win32/power/power-setting-guids),
[thread QoS guidance](https://learn.microsoft.com/windows/win32/procthread/quality-of-service),
and [SetThreadInformation](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-setthreadinformation).

Do not apply blanket EcoQoS, process-wide throttling, forced core affinity, or
real-time priority. Audio and deadline-sensitive encode work already have
special scheduling treatment; any QoS experiment must target a specific
noncritical thread and measure deadline impact as well as power. Retain MMCSS
for the audio capture worker unless evidence supports a carefully scoped
change. Windows says EcoQoS is intended for work that is not part of the
foreground experience; this is not a blanket recording-thread setting.

## M5.0 measurement gates

Before changing the hot path, establish a clean Release baseline using the
existing local benchmark runner and desktop verifier. Start with a small
matched set; do not run a full cross-product campaign. Hold build hash, profile,
workload events, audio sources, power scheme, power source, saver state, and
thermal starting conditions constant within each comparison.

Collect process CPU seconds over the actual recording-process lifetime and
normalized utilization from the exact wall interval. Also collect private bytes,
working set, frame callbacks/acquisitions, BGRA-to-NV12 conversions, encoder
inputs/outputs, queue high-water marks/residence, surface leases, writer wait,
output size, decoded content correctness, and keyframe interval including the
final unkeyed tail. Capture per-thread CPU and processor/core-class scheduling
in a separate sampled trace. Keep heap/ETW tracing out of the baseline run when
it changes timing; use it only to explain an already observed cost.

Measure GPU engine activity only with telemetry that identifies the video
encode, copy, and 3D engines for the active Intel adapter. Existing DXGI memory
budget/usage telemetry is memory accounting, not GPU utilization or encode
attribution. If engine attribution is unavailable or ambiguous, report it as
unavailable. Do not call fewer samples or lower CPU utilization “energy saved.”
Energy claims require a validated system-level energy measurement with matched
idle and workload controls; battery percentage alone is too coarse. Thermal
claims require named sensor provenance and sampling limits.

Use a staged plan: (1) validate the same-build instrumentation on one Normal/CFR
and one app Power Saver/adaptive short run; (2) compare static, intermittent
scrolling, and continuous motion only where the first measurements justify it;
(3) add AC, normal battery, and Windows Energy Saver comparisons after the
state snapshot is trustworthy; (4) repeat promising or regressing comparisons
three times before accepting a change. A source audit alone is not permission
to start long recordings. The battery testing floor and privacy-safe workload
rules remain in force.

## M5.0 first implementation candidate

The first narrow candidate is reducing per-sample adaptive bookkeeping
allocations, because the integrated adaptive loop constructs a shared source
object for each admitted capture, a shared payload object for each encoder
output, and performs per-ID ordered-map operations, while the earlier
continuous-motion pilot reported higher CPU in one single-pair experimental
comparison. This is a **candidate**, not an established cause: first capture
allocation counts and per-stage CPU in the integrated desktop path. If confirmed,
prototype reusable bounded slots for the already bounded pending-sample set and
compare correctness, allocations, CPU, and wakeups against the baseline. Do not
remove identity checks or weaken ownership accounting. The source-level audit
also identifies a recurring 10 ms audio-mixer block allocation; profile that
common path before selecting it over the adaptive-path candidate.

## M5 carry-forward issues

- Intermittent approximately 320 ms audio displacement: not established as
  fixed; later short passes do not erase the earlier evidence.
- Sustained 720p60 battery-motion reliability: open; the successful 33-minute
  720p30 battery recording is a different profile and does not close it.
- Continuous-motion adaptive CPU overhead: one exploratory probe comparison;
  integrated repeatability and cause remain unknown.
- Long-static keyframe spacing and final unkeyed tail: initial files showed
  long intervals; media-time keyframe policy remains unvalidated.
- GPU engine activity, system energy, and thermal attribution: not established
  by the existing frame-count, CPU, or DXGI memory measurements.
- Microphone, webcam, and less common lifecycle combinations: bounded coverage
  remains incomplete.
- No automatic power policy is accepted until transition correctness,
  configuration immutability, and reliability have been demonstrated.

## Acceptance gates

- CFR remains unchanged and remains the default until adaptive hardware
  lifecycle validation passes.
- No policy transition changes resolution, codec, bitrate, or MP4 stream
  format mid-recording.
- No loss of admitted audio/video samples, no timestamp gaps attributable to
  power transitions, bounded queues, and successful writer finalization.
- A manual high-quality override is never silently reduced by Energy Saver.
- Battery and Energy Saver profiles demonstrate repeatable reliability before
  any efficiency claim; energy savings require matched system-level measurement.

## M5.1 implementation boundary and validation

Implemented locally:

- A thread-safe snapshot represents AC, battery, UPS/short-term power, or
  unknown; Energy Saver on/off/unavailable; battery availability and charge;
  API error and last-valid QPC; active scheme; notification/reconciliation
  provenance; and registration/error counts.
- The observer registers for AC/DC, Energy Saver, and active power scheme
  notifications, plus explicit suspend/resume delivery to its message-only
  window. Its window callback only copies bounded event data. The observer
  reconciles outside the callback at startup, after resume or a power event, and
  every 60 seconds. Registration status/errors are recorded and all
  notification handles are unregistered on stop.
- Rapid notifications are held in a bounded queue and changed snapshots in a
  bounded transition history. Overflow is counted. CFR and adaptive consumers
  use the same recording policy and are woken by the shared pipeline signal.
- A release-published atomic generation guards the controller's unchanged-state
  path. That path returns before copying the snapshot or draining transition
  history. A single locked change batch keeps snapshot and transition history
  consistent when an event races the controller.
- Queued notifications are applied in arrival order before the later API
  reconciliation sample. Stale events cannot overwrite newer observations;
  on queue overflow, notification payloads cannot change current state and a
  successful API sample is authoritative; a failed sample retains the previous
  last-valid state while counting the dropped notifications.
  `GetSystemPowerStatus` cannot distinguish UPS from ordinary battery, so a more specific UPS
  notification is retained until a later source notification or AC/unknown
  observation. Notification callback-to-observation latency remains historical
  data; each reconciliation has its own QPC timestamp.
- If the monitor thread cannot start or exits, the recording loop performs a
  low-frequency reconciliation fallback. The normal active-observer path uses
  only atomic checks and performs no snapshot lock or scheme-string copy.
- Diagnostics write requested and effective profiles separately, plus power
  snapshots at recording start, transitions, and Stop. The timing sidecar also
  includes start and stop snapshots. Energy Saver is observed only; it does not
  change FPS, resolution, bitrate, codec, or Windows settings.
- The legacy non-HQ battery startup clamp is preserved for confirmed battery
  only. An unknown observation preserves the requested profile and is labeled
  `Unknown`; explicit HQ continues to bypass the legacy clamp.

Deterministic tests cover AC/battery/UPS/unknown mapping, Energy Saver changes,
duplicate and rapid events, missed-event reconciliation, API failure and stale
last-valid values, resume provenance/latency, shared CFR/adaptive policy,
explicit HQ override, stale notification rejection, API-versus-notification
ordering, historical latency, generation publication, suspend/resume
registration, and repeated observer start/reconcile/stop. The complete local
Debug and Release suites each pass 442/442. A short desktop transition check
remains the next validation step; no full power-state matrix is authorized by
this implementation phase.

An early preflight found AC disconnected, low battery, and Windows Energy
Saver active, so transition testing was deferred. A later read-only check
confirmed AC connected, Balanced plan, Energy Saver off, and 13% battery. No
power setting or saved recording profile was changed. Transition changes remain
user-controlled.

## 2026-12-03 AC-side desktop validation

Two short desktop recordings passed on AC/Balanced with Windows Energy Saver
off, 1280x720, maximum 60 FPS, 5 Mbps, loopback markers, microphone muted in
the recorder UI, webcam disabled, and a 14-second continuous-motion synthetic
workload. The privacy guard verified the primary workload and secondary-screen
cover throughout. Battery percentages in the sidecars were 57% for CFR and 48%
for adaptive while charging; these are separate trial snapshots, not a
comparison. Neither recording in this AC-side pair included a power transition.

| Mode | Video/audio packets | Writer accounting | Decoded A/V marker result | Media result |
| --- | ---: | --- | --- | --- |
| Normal / CFR | 847 / 662 | 2258/2258 total; video 847/847; audio 1411/1411 | 7/7 pairs; maximum absolute offset 6.667 ms | Full decode; no packet gaps, overlaps, timestamp errors, or FFmpeg warnings |
| Power Saver / adaptive | 804 / 658 | 2207/2207 total; video 804/804; audio 1403/1403 | 7/7 pairs; maximum absolute offset 33.667 ms (40 ms limit) | Full decode; no packet gaps, overlaps, timestamp errors, or FFmpeg warnings |

Both runs completed Stop and teardown; writer losses, rejections, discards,
drain timeouts, and sink failures were zero. The surface tracker ended at zero
leases in both runs (CFR high-water 4/18; adaptive high-water 2/18). The
synthetic workload accounted for all 840 expected 60 Hz updates with no missed
updates. Start/end power snapshots
remained AC, Energy Saver off, and the active scheme was Balanced. Source,
saver, and scheme notification registrations were reported successful.

The verifier still reports every audio marker outside the tighter renderer
source-reference tolerance (about 33.7 ms for CFR and 33.7–37.0 ms for adaptive),
while decoded-content A/V alignment passes. This does not establish physical
speaker/display latency or resolve the earlier intermittent 320 ms report; no
timestamp compensation was applied.

Runner setup exposed a Brave window covering a sampled primary-display pixel.
The privacy guard stopped the first attempts. One subsequent CFR attempt timed
out before the workload start gate and left a `.partial.mp4`; it is preserved as
failed evidence. The runner's best-effort stop budget was bounded, and a fresh
run passed after the identified Brave window was temporarily minimized and then
restored. Failed outputs, reports, and raw diagnostics remain local under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5.1-AC-topmost-c4322b8`; no raw media or ETW
data is committed. Temporary test INI files and the per-process environment
override are separate from the user's saved settings.

Build provenance for the accepted pair: source commit
`20376a38e0d0a7269840e13020dab31af52d2ebe`, Release, working tree marked dirty
because the manual runner was being updated. SHA-256:

- `ScreenRecorderPerfTest.exe`: `88F985D4C04DF4130E2B9462130DC5D417B1EE7CE6A14E04C986613493A59DC0`
- `benchmark_workload.exe`: `FA9F1ACCFCCBC915C1D48C73B5477A5F050DB049BFE9EF9D2BB7ED8F8C044135`
- `desktop_audio_trace_runner.exe`: `8FA4101E07C0D7416C798C8DC3B58596D149B6C4EBD521F951675E183DB9C1F4`

The full local Debug and Release suites each passed 442/442 after the runner
updates. The runner built in Debug and Release; the Release performance app,
workload, and runner also built successfully.

This closes the bounded AC-side recording check. The later transition trials
are documented below; M5.1 remains open for the partial adaptive workload and
any required follow-up. No power setting, installed app, shortcut, or
main-branch file was changed.

## 2026-12-03 power-source transition recordings

Two 30-second performance-harness recordings exercised opposite transitions.
The harness reports `performance_power_state_consistent=0` when a transition
occurs; this is expected for a transition diagnostic, not a matched-performance
result.

| Mode and transition | Power snapshots | Notification evidence | Workload/media outcome |
| --- | --- | --- | --- |
| Power Saver/adaptive, Battery to AC | Battery 76% at start; AC 76% at end | Source notification registered; end provenance `Notification`; 1.2913 ms notification-to-observation interval; no queue/history drops | 1601/1800 visual updates; 199 missed. Coverage and teardown passed; media decoded with monotonic timestamps and no gaps/overlaps. Partial evidence only. |
| Normal/CFR, AC to Battery | AC 78% at start; Battery 78% at end | Source notification registered; end provenance `Notification`; 0.4673 ms notification-to-observation interval; notification count rose 3 to 4; no queue/history drops | 1800/1800 workload updates; coverage, Stop, and teardown passed. 1824 video and 1425 audio packets decoded with no gaps/overlaps or timestamp-order errors. No marker workload was included. |

The CFR transition recording passed independent packet/decode verification.
Its 30.4-second stream end follows the 30.386-second stop cutoff on the 60 FPS
frame grid; no video frame began after the cutoff. This verifies the AC-to-
battery notification path for the tested run, not decoded-content A/V alignment.
The adaptive Battery-to-AC run confirms that a source notification was
observed, but its 199 missed workload updates prevent acceptance as a complete
transition trial.

Raw MP4s, sidecars, runner reports, and samples remain local under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5.1-power-transition`; no raw media or ETW
data is committed. Windows power settings, installed app, shortcut, and saved
user profile were not changed. M5.1 remains open pending a valid adaptive
Battery-to-AC workload run and final independent review.

After the asynchronous diagnostics writer is flushed before sidecar inspection,
the full local Debug and Release suites each pass 439/439. This validates the
software foundation, not live notification delivery during an active recording.

The bounded CPU/allocation attribution pass is complete. Sampled project stacks
covered controller, pacer, audio mixer, capture callback, encoder worker, and
pipeline wait, but did not identify a dominant application bottleneck. Driver
symbols and per-core frequency/P/E-core placement remained unresolved. Do not
repeat the same pair or implement allocation pooling without a new measurement
hypothesis.

## 2026-12-03 long battery recording: deadline incident

The user-produced recording `ScreenRec_2026-12-03_18-08-36.mp4` was made by the
clean `e4a6645` Release desktop build in Normal/CFR mode at 1280x720, 30 FPS,
5 Mbps, using Intel Quick Sync H.264. It ran for 1,952.448 seconds (32m32s)
while unplugged. Battery fell from 35% to 14%; Windows Energy Saver changed from
Off to On at 21% battery. This is useful incidental Windows Energy Saver
evidence, not a controlled power-transition or energy-efficiency benchmark.

The MP4 was independently decoded in full with FFmpeg. It contains 58,566 video
frames and 91,521 AAC packets. The diagnostics report exact encoder input/output
accounting of 58,566/58,566 and writer accounting of 253,809/253,809 total
accepted/written samples, comprising 58,566 video samples and 195,243 mixed PCM
submissions. The latter count is not an AAC packet count. The writer reported
zero rejections, discards, sink failures, or drain timeouts; capture queue drops
and encoder backpressure were zero. All capture-surface leases were released at
shutdown (peak 3 of 18). The recording is nevertheless classified `incomplete`
because seven scheduled CFR deadlines were missed: 7 of 58,566 slots (0.012%).
The saved file remains useful and playable; playability does not erase that
reliability result.

There were 389 periodic resource samples. Recalculation from those rows gives
3.943% average normalized recorder CPU, 191.3 MB average and 200 MB peak private
memory, 199.6 MB average and 208 MB peak working set, and about 80.2 MB average
process DXGI local-memory usage. The lowest sampled available system RAM was
2,509 MB and sampled system memory load ranged from 80% to 84%. Average capture
arrival rate was about 17.9 FPS; the controller scheduled 58,566 CFR frames,
including 23,816 repeated-image submissions. These are process/resource
measurements, not GPU utilization or energy measurements.

The seven misses form one concentrated incident at 18:29:23.491 and
18:29:23.524, approximately 52 seconds before Energy Saver was observed On at
18:30:15.291. The two incident records account for six and one missed slots.
At both records encoder capacity was available, no backpressure had occurred,
the encoder pending-input count was zero, and the video queue was empty or had
one item. Timer availability was true at both session boundaries; aggregate
deadline diagnostics report no timer creation, wait, fallback, signal, or
cancellation errors. Cumulative conversion and MFT timing percentiles do not
show a long encoder operation at the incident. Resource samples immediately
around it show 2.6%–3.4% process CPU, no capture/queue drops, and roughly 2.97 GB
available system RAM. These observations make encoder saturation and Energy
Saver activation unsupported explanations. They do not identify whether the
controller was delayed by OS scheduling, an uninstrumented blocking operation,
or another short-lived condition.

The final audio summary reports three microphone discontinuities and 2.356
million missing 100 ns units (about 235.6 ms), with 11,040 silence frames
(230 ms) generated. The missing-audio estimate is close to seven 30 FPS slots
(233.3 ms), but the logger does not retain per-discontinuity QPC timestamps, so
temporal correlation is not established. Do not infer a shared scheduling stall
or change audio/video timing from the duration similarity alone. The startup
CPU-set snapshot reports eight E-core logical processors parked, but it is a
single startup observation and does not establish core placement or parking at
the incident.

### M5.2.1 bounded incident history implementation

Existing production diagnostics cannot attribute the incident. Before M5.2.1,
the controller had an eight-entry, allocation-free wait-history ring only
under `SR_LOCAL_RECORDING_PROBE` (`src/controller/session_controller.cpp`,
`WaitHistoryEntry` and `kWaitHistoryCapacity` near lines 1696–1712). That probe
captured requested deadline, wait plan/entry/return QPC, controller thread ID,
wait result, deadline state, wake-source deltas, and queue depths; the ordinary
desktop Release build used for the 32-minute recording did not include it.

The implementation is enabled by the explicit process environment opt-in
`SR_RECORDING_INCIDENT_TRACE=1`. It reuses a fixed-capacity history rather than
adding a second tracing subsystem. The shared controller ring retains 256
iteration, wait, stage-boundary, power-application, and missed-deadline records
for both CFR and adaptive controller loops. It captures the first CFR missed
deadline or adaptive missed refresh with its preceding chronological history,
then freezes controller collection so later events cannot overwrite that
incident evidence. The microphone and
loopback each retain up to 64 WASAPI discontinuity records. Ring entries are
plain fixed-size records; the normal disabled path performs no ring writes,
heap allocations, string formatting, or additional locking. The fixed backing
storage is reserved in the owning objects (`src/diagnostics/bounded_incident_history.h`,
`src/diagnostics/incident_trace.h`, and `src/controller/session_controller.h`).
On the first scheduled-deadline incident, the controller freezes its preceding
chronological history and the miss event; subsequent misses do not replace
that first incident. Raw QPC
timestamps/frequency, requested deadline, wait entry/return and result/error
flags, controller thread ID, queue depths, capture/audio progress, encoder
capacity/pending inputs, power generation and stage are retained. Audio records
separately retain packet-arrival QPC, WASAPI device QPC/position/flags, mapped
session PTS, estimated gap, source, packet size/rate, and audio thread ID. The
records do not change audio timestamps or mixing behavior.

After the audio producers and controller thread stop, the application drains
the encoder and finalizes the MP4 before exporting the bounded records to a
separate `.incident-trace.jsonl` artifact. Trace export is best-effort: an
exception or file error is reported but cannot block already completed media
finalization. Its summary reports exported and expected record counts,
overwritten and post-incident-discarded records, and whether the first
incident was captured. Audio history retains the latest 64 discontinuities
per source (rather than the events nearest the first controller incident),
so the artifact explicitly reports that retention policy and per-source
overwrite counts. The unchanged-tracing path avoids diagnostic QPC reads and
stage exchanges; ordinary scheduling QPC reads that are required to compute
deadlines remain active. Collection is in
`src/controller/session_controller.cpp` and
`src/audio/audio_engine.cpp`; post-finalization JSONL output is in
`src/utils/session_diagnostics.cpp`. No JSON formatting or file I/O runs on a
deadline-critical thread. The earlier 32-minute recording was not rerun, and
the original cause remains unknown. This trace can correlate an audio gap with
a controller incident, but does not itself identify kernel scheduling cause.

WPR, WPA, and xperf are installed locally. Read-only `wpr -profiles` confirms
the `CPU`, `GeneralProfile`, `Audio`, `Power`, `GPU`, and `Thermal` profiles;
WPR was not recording during this implementation. No ETW trace has been
collected. A future bounded ETW capture can use WPA context-switch/ready-thread
and CPU scheduling views, correlated against the artifact's native thread IDs
and QPC values. Actual P-core/E-core execution, ready-thread delay, effective
frequency, and time-varying core parking have not yet been measured or validated
for this device. Do not force affinity, unpark cores, or change Windows power
settings.

The incident-trace changes built in Debug and Release, including the
`SR_LOCAL_RECORDING_PROBE` core. The full local CTest suite passed 449/449 in
both Debug and Release. These software checks do not exercise trace collection
in a desktop recording; the opt-in JSONL artifact still needs one controlled
incident-monitoring session before it can be relied on for diagnosis.

The missing 199 updates in the earlier 30-second adaptive Battery-to-AC
transition run are a separate workload-validity problem. Its workload JSONL
reports 1,800 requested, 1,601 generated/painted, and 199 missed updates; the
runner correctly rejected workload accounting. The power log separately shows
Battery to AC, AC to Battery, then Battery to AC, so the run was not a single
controlled transition. The MP4 itself fully decodes: 910 encoded/written video
samples, 3,056 written audio samples, zero writer losses, and 980 capture
callbacks with 71 coalesced captures. The contact sheet confirms the moving
synthetic content appears. This does not convert the invalid workload into a
passing transition trial or prove every intended visual update was represented.
The 30-second CFR AC-to-Battery retry had complete 1,800/1,800 workload
accounting and clean decode, so it is not repeated here.

M5.1 remains open pending one valid adaptive Battery-to-AC transition run when
workload and battery conditions permit. M5.2.1 instrumentation is implemented,
but no desktop recording has yet exercised it and the isolated deadline cause
remains unknown. If the bounded trace does not identify the process-side delay,
consider one separate, bounded ETW capture. Do not repeat the 32-minute
recording, force processor placement, change power settings, or attribute the
incident to Energy Saver, E-cores, audio, or the encoder without correlated
evidence. Raw MP4s and diagnostic logs remain local and are not committed.

## M5.6.1 audio mixer output-storage experiment

The mixer emits 480-frame, 48 kHz stereo float PCM blocks: 960 floats or 3,840
payload bytes per 10 ms block. The original `take()` and `take_until()` forms
created a new vector for each block. The controller consumers synchronously
copy each block into an owned Media Foundation buffer before returning, so a
single caller-owned output vector can safely be reused on the next iteration.

`tools/benchmark/audio_mixer_allocation_benchmark.cpp` compares the existing
fresh-vector return path, a caller-owned reusable vector, and caller-owned
inline `std::array` storage. It uses six deterministic inputs (silence,
microphone, loopback, simultaneous sources, overlapping/out-of-order packets,
and limiter/clipping), seven Release repetitions, 32 banks of 129 measured
blocks per repetition, a separate non-inlined consumer sink, and an optional
3,840-byte downstream-copy pass. Global allocation counters are enabled only
in a separate allocation-counting pass so their per-allocation work does not
pollute the timing samples. The local CSV is stored under `%LOCALAPPDATA%\Temp`
and excluded from Git. The local build reports base source commit
`677bad1a9a31dea2d232b072e39116e572201677` plus a dirty experiment tree, MSVC
19.52.37029.0, Windows SDK 10.0.26100.0 and Visual Studio 18 2026. AC/battery
state was not recorded, so this is a local microbenchmark rather than a
power-condition comparison.

In the 32-bank run, the baseline allocated exactly 4,128 output vectors and
15,851,520 bytes per sample set (3,840 bytes per block); both caller-owned
representations allocated zero output vectors after one warm-up allocation for
the reusable vector. Each correctness fixture produced bit-identical samples,
PTS, frame counts, source flags and relevant mixer statistics across all three
storage strategies. The following are Release medians with a simulated
consumer copy of each block; the min/max ranges across the seven timing repeats
show the variability. Times are per mixed block, and the checksum consumer is
in a separate translation unit to prevent the compiler from dropping output
work.

| Input | Fresh vector | Reused vector | Inline array |
| --- | ---: | ---: | ---: |
| Silence | 0.724 us (0.716–0.732) | 0.665 us (0.661–0.775) | 0.712 us (0.668–0.760) |
| Microphone | 4.985 us (4.399–6.486) | 4.792 us (4.385–5.883) | 4.764 us (4.264–5.284) |
| Loopback | 7.588 us (5.142–9.954) | 7.680 us (5.286–9.696) | 7.148 us (5.818–9.253) |
| Both sources | 14.195 us (13.575–14.557) | 14.092 us (13.577–15.592) | 13.543 us (13.026–15.808) |
| Overlap/out-of-order | 27.247 us (21.739–29.415) | 26.603 us (19.777–29.376) | 25.769 us (23.680–31.380) |
| Limiter/clipping | 23.327 us (15.263–26.604) | 24.621 us (16.217–30.075) | 25.161 us (15.330–28.403) |

The timings overlap and do not show a consistent storage-specific speedup.
The process thread CPU-time readings were quantized too coarsely for reliable
per-block comparison; the benchmark also reports thread cycles per block as a
higher-resolution work indicator, not as CPU seconds. The extra copy is a
fixed 3,840 bytes per output block. Copy-enabled versus copy-disabled medians
varied from -1.274 us to +2.651 us across workload/storage combinations,
including negative deltas, so the copy cost could not be isolated reliably
from this short mixer timing. The copy is represented in the table but that
delta is not a process-level recording measurement.

The selected implementation is the caller-owned reusable vector: it removes
one 3,840-byte allocation per emitted block (about 384 kB/s or 1.38 GB/hour of
cumulative allocation traffic at 100 blocks/s) without the fixed inline
storage's extra API/type. This is allocation-churn reduction, not a claim of
lower peak RAM, CPU or energy use. CFR and adaptive loops now reuse one block;
the MF sample copy, 48 kHz/480-frame format, sample values, PTS, durations,
limiter, silence generation and queue behavior are unchanged. The offline
equivalence tests cover six representative packet patterns. The complete local
Debug and Release CTest suites each passed 462/462, and the desktop Release
target built successfully. Builds emitted the existing `C4324` warnings for
aligned `BoundedQueue` layouts. No hardware recording or power-state benchmark
was run for this change.

## M5.5.1 NV12 pool sizing audit and isolated allocation experiment

The current pool capacity is 18 surfaces by construction:
`FrameQueue::capacity()` (8 queued captures), one active frame, one retained
duplicate, four prepared encoder inputs, and four async MFT in-flight inputs.
The leases are RAII-managed and tracked across encoder retention, so reducing
capacity below all simultaneous ownership paths risks conversion failure or
backpressure. Historical long-session evidence observed a peak of 3 of 18
leases, but that workload does not bound stalls or higher-resolution motion.

Unpadded NV12 payload estimates use 1.5 bytes per pixel; these are not DXGI
allocation sizes because row pitch, alignment, driver metadata and tiling are
not included:

| Output size | One payload | Eighteen payloads |
| --- | ---: | ---: |
| 1280x720 | 1.318 MiB | 23.730 MiB |
| 1920x1080 | 2.966 MiB | 53.394 MiB |
| 2560x1440 | 5.273 MiB | 94.922 MiB |
| 3840x2160 | 11.865 MiB | 213.574 MiB |

The source ownership maximum remains 18. `CaptureEngineImpl::convert_bgra_to_nv12`
only acquires an already-created free slot; it never creates textures in the WGC
callback. On exhaustion it reports conversion failure to the capture path rather
than recycling a leased resource. The lease is shared by `RenderFrame`, controller
retention, prepared encoder samples, and `SurfaceLeaseState` in the tracked Media
Foundation sample. Multiple `shared_ptr` references to one `TextureSurfaceLease`
still represent one unique pool slot. The pool's 18 slots are therefore a real
worst-case ownership bound, not an estimate from ordinary-session high-water data.

An isolated Release probe, `nv12_surface_pool_probe`, uses the recorder's
Intel-preferred D3D11 adapter, creates the same NV12 textures and video processor
output views, runs each output through one D3D11 video-processor blit, and waits
for GPU completion before reading process memory. Each capacity/resolution was
run in a separate process to avoid cross-configuration allocator accumulation.
The probe is excluded from normal builds and does not start WGC, the encoder, or
the writer. It is invoked as, for example:

```powershell
.\build-m42-vfr-vs18\Release\nv12_surface_pool_probe.exe --width 1280 --height 720 --capacity 8
.\build-m42-vfr-vs18\Release\nv12_surface_pool_probe.exe --width 1920 --height 1080 --capacity 18
.\build-m42-vfr-vs18\Release\nv12_surface_pool_probe.exe --width 1280 --height 720 --capacity 18 --staged-growth
```

Single local Release observations on Intel Iris Xe; one run per configuration,
not repeatable benchmark medians. DXGI local-segment usage is the adapter's
process usage counter on this UMA device; it is not dedicated VRAM. Values below
are the counter increase from the per-process baseline after the surfaces were
GPU-touched. The test also allocates one BGRA source texture and incurs video
processor runtime overhead in each process, so the 8-to-18 difference is the
cleaner pool-size comparison.

| Resolution | Pool | NV12 payload estimate | DXGI local usage increase after GPU touch | Private-bytes increase after GPU touch | Texture create total / max call | Output-view create total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 720p | 8 | 10.55 MiB | 34.92 MiB | 33.48 MiB | 1.94 ms / 1.67 ms | 24 us |
| 720p | 12 | 15.82 MiB | 42.17 MiB | 40.50 MiB | 2.06 ms / 1.60 ms | 30 us |
| 720p | 18 | 23.73 MiB | 52.67 MiB | 51.02 MiB | 2.20 ms / 1.52 ms | 37 us |
| 1080p | 8 | 23.73 MiB | 63.58 MiB | 62.29 MiB | 2.03 ms / 1.52 ms | 42 us |
| 1080p | 12 | 35.60 MiB | 78.08 MiB | 76.56 MiB | 3.22 ms / 2.27 ms | 67 us |
| 1080p | 18 | 53.39 MiB | 99.63 MiB | 97.87 MiB | 2.31 ms / 1.63 ms | 41 us |

The 8-to-18 difference in DXGI local usage after GPU use was about 17.75 MiB at
720p and 36.05 MiB at 1080p. The corresponding process-private-byte differences
were 17.54 MiB and 35.58 MiB. These figures include driver alignment/tiling and
fixed probe resources; they are not theoretical NV12 payload savings alone.
The working set also increased after the GPU blits. After COM references were
released, DXGI usage fell but did not return to baseline within two seconds.
This is consistent with delayed residency reclamation or driver caching, but
does not prove either cause; the telemetry is not a lease counter.

Texture creation averaged roughly 0.12–0.27 ms per call in these short runs,
with individual calls around 1.5–2.3 ms. Output-view creation averaged about
2–6 us. These measurements are single-run, Release, and do not prove those
latencies under a loaded capture session. They do show why texture creation
must stay out of the capture callback.

A staged 8-to-12-to-18 experiment reached approximately the same final local
GPU usage as fixed 18, while saving memory only until growth occurred. It added
similar per-texture creation work in batches and performed conversions between
batches; it did not test automatic background growth concurrent with real
capture. A growable production pool would need synchronized publication of new
texture/view/slot triples and a pre-exhaustion provisioning policy. If growth
lags lease demand, capture still exhausts; if all 18 ownership paths coincide,
the steady-state memory saving is zero.

`tests/unit/test_nv12_surface_pool_ownership.cpp` exercises synthetic 8/12/18
slot pools. It verifies queue-held leases, duplicate references, delayed encoder
completion, exhaustion without recycling, release after drain, and the
allocation-failure rollback used by the capture path. It does not simulate a
real GPU device removal or Media Foundation stall; existing tracked-sample
tests cover MF-held lease release. The complete local Debug and Release CTest
suites each passed 467/467. The existing incident-diagnostic corrections were
also source-checked: diagnostic QPC capture is opt-in guarded, the disabled
stage path uses an ordinary atomic store, incident export runs after writer
finalization, and audio-history overwrites are included in export metadata.

**Decision:** retain the production capacity of 18 and do not implement an
automatic growable pool yet. The measured resident-memory difference is real
for this isolated load, but the current ownership model permits all 18 surfaces
to be outstanding. The short ordinary-workload peak of 3/18 does not bound
worst-case stalls. The staged experiment also does not safely address that
ownership risk. Revisit only after an integrated method can measure whether the
maximum simultaneous lease count can be safely constrained or provisioned
off-callback without capture misses. The local Release output is stored in
`%TEMP%\nv12_surface_pool_release_touched.txt`; no raw GPU allocations or
recordings are committed.

## M5.6.2 Media Foundation audio sample reuse experiment

The CFR and adaptive loops each prepare one 480-frame, 48 kHz stereo float
sample every 10 ms. The current path calls `MFCreateSample` and
`MFCreateMemoryBuffer`, locks the buffer, copies 3,840 PCM bytes, sets the
current length and sample timing, then enqueues an owning `ComPtr<IMFSample>`.
The independent writer calls `IMFSinkWriter::WriteSample` on its worker and
releases its queued reference after that call; the sink writer may retain its
own references. Therefore, returning from `WriteSample` is not used as a reuse
signal.

Microsoft documents `IMFTrackedSample::SetAllocator` as invoking the owner
callback after other references to the sample have been released, and describes
that callback as a way to identify reusable samples. The interface documentation
describes tracked video samples, so this experiment tested its behavior rather
than assuming audio support. An isolated Release executable,
`mf_audio_sample_reuse_probe`, compared fresh sample+buffer creation against a
16-entry pool of `MFCreateTrackedSample` samples with 48 kHz stereo float AAC
sink-writer input. The sink writer used its default throttling, and all output
was finalized and decoded with FFmpeg. Each process wrote five seconds (500
blocks) to a temporary audio-only MP4; no WGC or desktop recording was involved.

Four fresh and four tracked-pool runs were interleaved. The fresh path created
500 samples and 500 buffers per run. The pool created 16 tracked samples and 16
buffers once, then received exactly 500 release callbacks, with a maximum of 16
samples outstanding. This directly exercised downstream retention and a safe
reuse point on this machine and Windows configuration. It does not establish
that every Media Foundation transform supports or behaves identically with
tracked audio samples.

All eight AAC files finalized successfully, had matching stream metadata and
packet counts (48 kHz stereo AAC, 235 packets, approximately 5.0133 seconds),
and fully decoded. The decoded float PCM SHA-256 was identical for every run:
`5E32C5941179998FD5C8B86901939F96A434296B27E01019B79681B5AD43B61C`.

| Measure, four-run median unless noted | Fresh sample and buffer | Tracked pool of 16 |
| --- | ---: | ---: |
| Sample creations per 500 blocks | 500 | 16 |
| Buffer creations per 500 blocks | 500 | 16 |
| Factory/pool construction time | 1.089 ms total | 0.057 ms total |
| Producer-thread cycles over submission loop | 5.80 million | 15.33 million |
| Process cycles over submission loop | 16.12 million | 302.38 million |
| Maximum outstanding tracked samples | n/a | 16 |
| Release callbacks after sink use | n/a | 500/500 |

The pool sharply reduces object creation calls and measured construction time,
but both producer-thread and process cycles were higher, especially with tracked
callbacks. `IMFMediaBuffer::Lock`/`Unlock`, the 3,840-byte `memcpy`, and sample
metadata operations were measured separately; short-run timing ranges were
noisy, so these figures are exploratory and do not predict whole-recorder CPU
or energy changes. Private bytes and working set did not show a reliable
reduction; the pool keeps buffers resident. The fresh path's 500 buffer payloads
represent 1.92 MB of cumulative allocation capacity per five-second run, not
1.92 MB of additional simultaneous memory. MF internal heap allocations were
not counted, so object-creation API counts are not reported as total allocator
calls or bytes.

The raw JSON and MP4/decoded artifacts remain outside Git under
`%TEMP%\sr-mf-audio-reuse-final2-ca0bf64cefaf4aaea8c4efa006244efa`. The probe
is excluded from default builds. The experiment supports **no production
reuse change**: the current factory cost is small, while the tracked pool adds
callback and ownership complexity and higher measured cycles. Keep fresh
per-block samples and buffers unless a later whole-recorder profile establishes
a meaningful benefit with a simpler lifetime-safe mechanism. No audio timing,
AAC, recording quality, MuxWriter, or production ownership behavior changed.

## M5.3.1 capture and conversion audit

The production capture path was reviewed before making changes. In
`src/capture/capture_engine.cpp`, the callback applies `CaptureCadence::accept`
before calling `frame.Surface`, acquiring an NV12 lease, obtaining or creating
a video-processor input view, and issuing `VideoProcessorBlt` (around lines
553-628). Thus cadence-rejected callbacks do not perform BGRA-to-NV12
conversion. The WGC `MinUpdateInterval` is applied from the selected capture
rate at startup (around lines 100 and 841-853), subject to runtime/API support.
It is a capture-request control, not evidence that the runtime will deliver
exactly that callback cadence.

The cached input-view table has two texture/view entries (around lines 73-74
and 334-358), matching the configured two-buffer WGC frame pool (around line
841). A cache miss creates a view and replaces one entry. NV12 output textures
are acquired from the existing pool; a lease remains attached to each queued
`RenderFrame`. Conversion precedes `queue->try_push_latest` (around lines
362-399 and 628-672), so a full queue can discard an already-converted frame.
That is a real architectural ordering opportunity, but the available matched
motion run did not exercise it: adaptive reported 3,376 conversions, 3,376
encoder inputs, zero coalesced captures, zero cadence rejections, zero queue
drops, and zero capture losses. CFR reported 3,354 converted captures and
3,610 encoder inputs; its additional CFR inputs reused the current image rather
than causing another WGC conversion. The 32-minute battery run also reported
no capture/queue drops, but did not provide the same detailed conversion
reconciliation. These results do not establish that conversion-before-queue
never wastes work; they show no measured waste in the available controlled
motion pair.

The existing input-view cache is already a two-entry reuse mechanism. The
isolated probe confirmed repeated lookup hits for its two fixed source textures,
but its synthetic tight-loop lookup timing is not treated as a production
performance result. No production hit/miss telemetry was available. The earlier
ReportOnly dirty-region experiment observed no empty dirty-region arrivals and
no skipped conversions on its tested changing workload. Dirty-region skipping
therefore remains deferred; unavailable or ambiguous metadata must continue to
use conservative full-frame conversion.

An isolated local Release probe, `d3d11_conversion_timing_probe`, used the
Intel-preferred D3D11 adapter, two 1920x1080 BGRA inputs and a pre-created NV12
output to compare same-resolution BGRA-to-NV12 processing with 1080p-to-720p
scaling. It warmed each case, then measured five batches of 200
`VideoProcessorBlt` calls. Across the five batches, the median of the per-call
CPU wall-time medians was 0.922 ms for same-resolution conversion and 0.885 ms
for scaling. Median per-call p95 was 1.072 ms and 1.006 ms respectively. The
first same-resolution batch was slower (1.189 ms average per call), consistent
with initialization or transient driver work; this short probe does not isolate
that cause. These are calling-thread wall times around the API call, including
any driver/runtime blocking. They are neither GPU execution durations nor a
whole-recorder CPU attribution, and the small difference between cases is not
evidence that scaling is free or faster in general.

The probe initially attempted D3D11 timestamp/event queries, but those
measurements were not credible for this workload. Microsoft documents that
`VideoProcessorBlt` may not be accounted for by D3D11 event or timestamp queries
on feature levels below 11, and that pipeline statistics do not include the
operation at any feature level ([`VideoProcessorBlt` remarks](https://learn.microsoft.com/windows/win32/api/d3d11/nf-d3d11-id3d11videocontext-videoprocessorblt#remarks)). The observed timestamp interval was implausibly small relative to the measured call wall time. The probe no longer reports a GPU time; actual GPU execution/engine utilization remains unmeasured. CPU call timing must not be represented as GPU time.

No WGC frame-lifetime behavior was changed; no CPU readback or new full-frame
copy was introduced, and no production capture behavior changed.
The production path already rejects over-cadence frames before conversion,
uses a cached input view for the two WGC buffers, and showed no post-conversion
coalescing in the saved matched run. Therefore this investigation found no
evidence sufficient to justify delaying conversion, changing WGC cadence,
adding dirty-region filtering, or changing the conversion backend. Keep the
current conversion and 18-surface ownership path. Revisit conversion ordering
only if integrated diagnostics show queue drops/coalescing after conversion;
measure GPU-engine work with a tool/provider that can attribute the video
processor engine rather than relying on unsupported D3D11 queries.

The Release probe was built and run locally on the Intel Iris Xe. Raw output is
preserved outside Git at `%TEMP%\\sr-d3d11-conv-final.txt`. The probe target is
excluded from default builds and has no recording or desktop-capture path. No
production code, encoder setting, power configuration, or installed app was
changed. The existing source evidence and single matched motion run are not
proof of zero conversion waste under all queue-pressure workloads.

## M5.4.1 Quick Sync encoder configuration audit

The active Release hardware inventory and synthetic VFR probe were run on the
Intel Iris Xe adapter (`LUID 0000C183`) using the Intel Quick Sync H.264 MFT
(`{4BE8D3C0-0515-4A37-AD55-E4BAE19AF471}`). Adapter-filtered `MFTEnum2`
enumeration returned two H.264 candidates and associated this MFT with the
active adapter. The existing global `MFTEnumEx` production path selected the
same CLSID. Adapter filtering is therefore confirmed for this device, but no
selection-path replacement is justified. The inventory also found an Intel
hardware HEVC MFT (`{BC10864D-2B34-408F-912A-102B1B867B6C}`); this is enumeration
only, not HEVC profile negotiation or an application recording path.

The probe-only `ICodecAPI` audit recorded `IsSupported`, `IsModifiable`, current
value, range/enumeration query result, SetValue HRESULT, and post-set readback.
On this Intel MFT, the current configuration was accepted and read back:

| Property | Probe request | Intel MFT result | Interpretation |
| --- | --- | --- | --- |
| H.264 profile | Main in output media type | Main (`77`) read back | Confirmed |
| Output level | Not explicitly set | No level attribute in current MF media type; encoded MP4 reports level 3.2 | Bitstream/container report is separate from MF type attribute |
| Rate control | CBR (`0`) | Supported/modifiable; SetValue `S_OK`; readback `0` | Accepted |
| Mean bitrate | 5,000,000 bit/s | Supported/modifiable; SetValue `S_OK`; readback `5,000,000` | Accepted |
| Low latency | `true` | Supported/modifiable; previous value `false`; SetValue `S_OK`; readback `true` | Accepted |
| B-picture count | `0` | Supported/modifiable; SetValue `S_OK`; readback `0` | Accepted |
| GOP size | 60 pictures at nominal 60 FPS | Supported/modifiable; previous value `128`; SetValue `S_OK`; readback `60` | Accepted as picture-count policy |
| Quality versus speed | Default left unchanged | Supported/modifiable; current value `50` | Driver reports `GetParameterRange` as `E_NOTIMPL` |
| Maximum bitrate | Query only | Supported; `IsModifiable` returned `S_FALSE`; no current value or range | Not available to set/read back |
| Rate-control buffer size | Query only | Supported/modifiable; current value `0`; range query returned `E_NOTIMPL` | No alternative value was selected |
| Maximum reference frames | Query only | Supported/modifiable; no current value; range `0..16`, step `1` | No alternative value was selected |
| Worker-thread count | Query only | `IsSupported` returned `E_NOTIMPL` | Not exposed by this MFT |

For several properties the driver returned `E_NOTIMPL` for range/value queries,
or reported no current value. That is missing capability metadata, not a
failed configuration. The probe did not infer an effective value where
readback was absent. Microsoft documents the separate range and enumerated-
value query paths in [`ICodecAPI::GetParameterRange`](https://learn.microsoft.com/en-us/windows/win32/api/strmif/nf-strmif-icodecapi-getparameterrange).

An excluded local probe variant added a deterministic 12-second, 708-input
sequence at a 17 ms cadence: stationary document-like scenes, scrolling, and a
moving object. It used 1280x720 NV12, nominal 60 FPS and 5 Mbps H.264, then
drained the asynchronous MFT and wrote continuous silent audio for MP4
verification. The four one-shot variants all accepted and wrote 708/708 video
samples and 1,200 PCM blocks with zero writer losses. Each MP4 was 12.000 s,
7,038,586 bytes, and fully decoded. These runs are a bounded settings and
integrity check, not a repeatable throughput benchmark: process CPU includes
synthetic texture preparation and mux writing, and the inputs were submitted
faster than real time.

| Variant | Process CPU / wall time | Decoded video comparison | Keyframes |
| --- | ---: | --- | --- |
| Existing baseline | 2.172 s / 3.647 s | Reference | 12 I, 696 P, 0 B |
| Quality/speed = 0 | 2.125 s / 3.333 s | PSNR 68.94 dB vs baseline | Same positions/count |
| Low latency = false | 1.734 s / 2.470 s | Decoded frame hashes identical to baseline | Same positions/count |
| B-picture count = 2 | 2.000 s / 3.089 s | Decoded frame hashes identical to baseline | Still 0 B frames |

The process timing differences are single-run noise-sensitive totals, not
encoder-only CPU time. No speed improvement is established. The QvS candidate
changed decoded pixels slightly but remained highly similar in this synthetic
comparison; its identical file size is consistent with the configured CBR
target and is not itself a quality measure. Low-latency-off and B-frame
readback changes did not change the decoded picture sequence, and the B-frame
request produced no B pictures. Property readback therefore does not prove
that a requested feature changed encoder behavior.

FFprobe found 708 packets per file with strictly increasing video PTS and DTS.
The actual keyframe intervals were about 1.008–1.020 s, with a final unkeyed
tail of 0.807 s. FFmpeg decode-to-null emitted two non-monotonic timestamp
warnings in its null output path, including with passthrough frame timing.
Packet timestamp inspection found no packet-order issue, and error-level full
decode succeeded. The precise decoded-frame/null-mux warning cause remains
unresolved; keep it distinct from the verified encoded packet PTS/DTS order.

`EncoderProfile::gop_seconds` is present in the profile type, but the current
attribute path sets `CODECAPI_AVEncMPVGOPSize` from nominal FPS instead. That
property counts pictures rather than elapsed media time. The integrated
adaptive controller separately forces a keyframe on resume; the bounded probe
does not establish long-static keyframe spacing in sparse adaptive media.
Keep the existing GOP configuration for now, and evaluate explicit
elapsed-media-time keyframe requests using encoded keyframe output before any
policy change. Microsoft's [H.264 encoder property reference](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder)
describes the quality/speed and GOP properties; the [`MFT_ENUM_ADAPTER_LUID`
attribute](https://learn.microsoft.com/en-us/windows/win32/medfound/mft-enum-adapter-luid)
is the documented adapter-filtering input to `MFTEnum2`.

Intel oneVPL, HEVC recording and D3D12 Video were not adopted. No `vpl-inspect`
or `onevpl-info` command was installed, while the existing driver MFT already
provided Quick Sync H.264 and enumerated an HEVC candidate. Intel describes
oneVPL as a separate API/runtime option with device discovery and video
processing/encoding capabilities ([oneVPL overview](https://www.intel.com/content/www/us/en/developer/articles/technical/overview-of-onevpl-examples-and-tools.html));
no measured benefit here warrants adding a second backend. D3D12 Video would
also require a new encoding and ownership path without an identified limitation
in the current MFT.

No production encoder settings, backend selection, recording behavior, user
power settings, installed app, shortcut, or `main` branch changed. Probe raw
media and logs remain local outside Git under
`%LOCALAPPDATA%\\Temp\\ScreenRecorder-M5-QuickSync-final-20261204`. The final
Release probe was built from clean commit `5e2bf9e`; its SHA-256 is
`58FC850D712E40E32D3E909A2F2F0248897274AD100BE8EF62AF417BE00D2FED`. The
machine reported AC connected during these runs.

After the first set, two further baseline/low-latency-off pairs were run in
alternating order with that same executable. Across all three runs per mode:

| Metric (median, synthetic tight-loop probe) | Baseline | Low latency off | Difference |
| --- | ---: | ---: | ---: |
| Process wall time | 3.647 s | 2.472 s | -32.2% |
| Process CPU time | 2.438 s | 2.531 s | +3.8% |
| Encoder-capacity wait total | 1.518 s | 0.587 s | -61.3% |
| Encoder accept-to-output P95 | 4.096 ms | 16.384 ms | 4x |
| Pending encoder input peak | 1 | 4 | +3 |

All six files were 12.000 s and 7,038,586 bytes, with 708/708 video inputs,
encoder outputs, writer samples, and decoded frames, plus 1,200 PCM blocks;
each had zero writer losses and strictly monotonic video packet PTS/DTS. The
three low-latency-off decoded frame hashes matched baseline. Its repeatable
wall-time and capacity-wait
reductions are evidence of more asynchronous throughput in this probe, while
the higher output latency and pending depth are real costs. Process CPU did
not improve consistently, and the accelerated tight-loop result does not
establish lower CPU, energy, or missed deadlines in the paced desktop
controller.

**Recommendation:** keep the production low-latency setting unchanged for now.
The low-latency-off result merits one focused integrated desktop comparison
with a paced 60 FPS workload, complete queue/lifecycle accounting, A/V
alignment and output-latency checks before considering a product change. It
does not justify changing the global MFT configuration based on this synthetic
probe alone. Debug and Release regression suites passed 467/467 each. AC was
connected during the run (battery level was 13%); no battery-only test or
Windows power-setting change was made.

### M5.4.2 initial integrated CFR attempt — incomplete comparison

The local-only desktop comparison target was built from source commit
`6135999` in Release. The same `ScreenRecorderEncoderPerfTest.exe` was used for
both attempts (SHA-256
`304E3200D156AC79ACF91AAA4546E842292AFB2D8133984952A26DAEB31A8A5C`). AC was
connected, Balanced was active, and Windows Energy Saver was off. The focused
profile was 1280x720, 60 FPS, 5 Mbps Quick Sync H.264 with loopback-only audio,
continuous synthetic motion and 15 scheduled audio/visual markers. Raw evidence
is retained outside Git under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5-QSV-Integrated-20261204-103530`.

The low-latency-off candidate completed a 30.083317 s MP4. The Intel Quick Sync
MFT accepted `AVLowLatencyMode=false` (`SetValue=S_OK`, readback `false`). The
file was fully decoded and passed independent media-integrity checks. All 15
decoded audio/video marker pairs were associated; the maximum absolute content
A/V offset was 33.333 ms against the unchanged 40 ms limit. The decoded video
transition for marker 3 was 43.441 ms later than its GDI paint reference, while
its decoded audio/video offset was -20 ms. This source-reference residual is
recorded separately and is not evidence of an A/V threshold failure.

| Low-latency-off candidate metric | Result |
| --- | ---: |
| Process CPU / measured wall interval | 11.719 s / 30.609 s |
| Normalized process CPU | 3.190% |
| Peak private / working-set memory | 198.3 / 195.8 MB |
| Output size | 18,897,469 bytes |
| Encoder accepted-to-output latency P95 | 32.768 ms |
| CFR missed deadline slots | 0 |
| Video samples scheduled / written | 1,805 / 1,805 |
| Writer samples accepted / written | 4,812 / 4,812 |
| Writer rejects, discards or write failures | 0 |
| Surface leases at final teardown | 0; high-water mark 3 of 18 |
| Decoded A/V marker pairs / maximum offset | 15 / 33.333 ms |

The synthetic workload itself reported 1 missed update out of 1,800 requested
(1,799 generated, 1 missed). The event accounting reconciled, all marker
references were present, and the recorder reported zero missed CFR deadlines;
however, the runner correctly rejected the workload as not fully matched. This
candidate is therefore useful single-run media and latency evidence, not an
accepted comparison result.

The low-latency-on baseline attempt was stopped by the privacy coverage guard.
At screen coordinate (960, 1077), the expected synthetic workload pixel was
covered by a foreground `Chrome_WidgetWin_1` window. The runner stopped
recording and preserved the attempt. Its partial media/workload data is not a
baseline result. The guard remains enabled and was not weakened.

**Status:** the bounded comparison is closed. Retain the production
low-latency setting. The earlier passing low-latency-off attempt and the later
14/15 marker result have different build provenance; the later candidate is a
preserved A/V acceptance failure and does not establish a causal encoder
defect. No additional baseline recording is planned. The integrated results
and reason for retaining low latency are summarized in
`docs/M5_INTEGRATED_MOTION_PROFILE.md` under “M5.4.2 integrated Quick Sync
low-latency comparison.” No production encoder setting, installed application,
shortcut, or Windows power configuration was changed.

## M5.7.1 writer and storage efficiency audit

The writer/storage source audit is complete. Existing evidence shows bounded
queues, default Sink Writer throttling, complete accounting, low observed
`WriteSample` call latency, and no writer loss in the documented sustained
recording. No application-level writer bottleneck is demonstrated, so the
production writer, queue limits, throttling, and disk-space policy remain
unchanged. The monitor's 500 ms Stop polling was replaced with an interruptible
deadline wait while preserving the configured disk-check interval. Stop updates
the predicate under the wait mutex; a worker-publication gate makes immediate
callback-triggered Stop safe, and concurrent Stop calls serialize thread-handle
ownership while joining outside locks. Debug and Release suites pass 473/473
each. This removes periodic wakeups by construction, without a measured CPU or
energy claim. See
[M5_STORAGE_EFFICIENCY_AUDIT.md](M5_STORAGE_EFFICIENCY_AUDIT.md) for source
references, metric interpretation, and limitations. In particular,
the 15-second queue-drain timeout does not bound a stuck synchronous sink call
or `Finalize` teardown; crash recovery and durable partial-file handling remain
M6 work. Physical disk I/O and energy attribution were not measured.
