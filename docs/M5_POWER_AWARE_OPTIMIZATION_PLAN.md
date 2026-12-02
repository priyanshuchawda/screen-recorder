# M5 Power-Aware Recording Plan

Status: design and source audit only. No automatic power policy, Energy Saver
response, or battery-energy benefit has been implemented or measured.

## Existing behavior found in source

- `PowerModeDetector::is_on_ac_power()` reads `GetSystemPowerStatus`. API
  failure and unknown AC status are treated as AC to avoid unexpected quality
  reduction.
- At session start, non-high-quality profiles are clamped on battery to at
  most 15 FPS, 1.5 Mbps, and 848x480. The explicit high-quality profile bypasses
  that clamp. The chosen stream profile is fixed for the file.
- The controller checks AC state approximately every ten seconds. A transition
  changes WGC capture cadence; it does not change the active encoder stream
  format. The adaptive controller path currently follows the same rule.
- Audio capture threads register with MMCSS using the `Audio` task. The encode
  controller uses `THREAD_PRIORITY_ABOVE_NORMAL`. No process-wide or thread
  EcoQoS policy, processor affinity, or real-time priority is applied.
- WGC `MinUpdateInterval` is capability-checked and set from the selected
  capture FPS. Dirty-region conversion skipping remains an experimental,
  disabled path because the pilot observed no empty regions or conversion
  savings.
- There is no `RegisterPowerSettingNotification` handling for AC/DC or
  Battery Saver changes. Battery Saver/Energy Saver state is not currently
  represented in the session policy.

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
