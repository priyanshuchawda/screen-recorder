# M5 Power-Aware Recording Plan

Status: M5.1 shared power observation and policy foundation plus source-review
hardening are implemented locally on `feat/m4.2-adaptive-capture`. Debug and
Release each pass 442/442 tests. State observation is read-only; no Windows
power settings are changed and no Energy Saver quality policy or energy benefit
is claimed. Live hardware transition acceptance remains pending. See
[M5_SOURCE_PERFORMANCE_AUDIT.md](M5_SOURCE_PERFORMANCE_AUDIT.md) for source
audit confidence and the ranked optimization backlog.

Local validation: Debug and Release each pass 439/439 tests. A short desktop
power-transition recording remains pending; the pure model and monitor
start/reconcile/stop behavior are covered locally.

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

Hardware transition validation is pending. The initial preflight found AC
disconnected, low battery, and Windows Energy Saver active; a later read-only
check confirmed AC connected, Balanced plan, Energy Saver off, and 13% battery.
No power setting or saved recording profile was changed. Short AC-side desktop
checks can proceed with temporary test settings. Do not unplug for a transition
trial at this charge level; any physical charger transition remains user-
controlled.

After the asynchronous diagnostics writer is flushed before sidecar inspection,
the full local Debug and Release suites each pass 439/439. This validates the
software foundation, not live notification delivery during an active recording.

The bounded CPU/allocation attribution pass is complete. Sampled project stacks
covered controller, pacer, audio mixer, capture callback, encoder worker, and
pipeline wait, but did not identify a dominant application bottleneck. Driver
symbols and per-core frequency/P/E-core placement remained unresolved. Do not
repeat the same pair or implement allocation pooling without a new measurement
hypothesis.
