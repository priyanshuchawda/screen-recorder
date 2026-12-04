# Audio source reliability follow-up — 2026-12-04

## Incident interpretation

The three recordings from 2026-12-04 do not establish charger state as the
cause of the stops. The 19-minute recording logged one fully late 480-frame
microphone packet, then requested Stop about 18 ms later; the AC notification
was logged roughly 700 ms after the Stop request. A separate near-start failure
occurred while already on AC, and a third short AC recording completed. The
near-start diagnostic recorded a mixer drop with no late frames, but the exact
reason that packet was dropped remains unknown. Startup timestamp rebasing and
queue-span enforcement are hypotheses to measure, not established causes.

The isolated-loss policy correction in commit `3b75f9f` prevents a single
packet loss from automatically terminating CFR or adaptive recording. It
retains a controlled-stop guardrail of at least 48,000 lost frames (one second
at 48 kHz) per source in a rolling five-second window. This is a safety policy,
not an audio quality target.

## Follow-up instrumentation and guardrails

- Audio capture records bounded runtime counters for WASAPI event-wait
  timeouts/errors, `GetBuffer` failures, packet progress, and the latest device
  position/QPC timestamp. QPC arrival sampling is enabled only when the existing
  audio-path or incident trace is opted in; ordinary capture does not add a QPC
  call for every packet.
- Mixer degradation diagnostics include the loss event QPC and, when available,
  capture arrival QPC, WASAPI device QPC/position, buffer flags, queue state,
  eviction details, and lost frames.
- Partial late-frame loss is carried with its packet. If that packet is later
  evicted, already-accounted late frames and frames already emitted in mixer
  blocks are excluded so the same samples are not counted twice.
- The five-second loss policy now uses fixed 1 ms buckets (5,001 counters),
  aggregating multiple events in a millisecond. Event rate can no longer evict
  earlier loss records from a fixed event-count ring. Its boundary is exact to
  the `GetTickCount64` millisecond resolution.
- CFR and adaptive controllers apply the two-second packet-progress watchdog to
  the microphone only. Loopback packet inactivity is allowed before and after
  playback because an idle render endpoint can legitimately have no packets.
  This does not disable loopback worker health checks.
- `AudioEngine` publishes explicit Starting, Running, RecoverableError,
  Stopping, Stopped and Failed states. Documented terminal WASAPI errors,
  endpoint invalidation and failed event waits publish Failed independently of
  packet counts, including when loopback has never captured a packet.
  Recoverable `GetBuffer` errors remain visible in counters and state; a later
  successful call restores Running. Worker failure wakes the relevant
  controller, which enters the existing controlled Stop path.
  A change to the Windows default endpoint alone does not invalidate the
  already-bound capture endpoint and therefore does not trigger this failure
  policy.
- Stop ordering was reviewed: capture producers stop and join first; then the
  encode loop drains queued samples, flushes the encoder and lets the writer
  finalize. This preserves already accepted downstream work subject to the
  existing encoder/writer failure limits.

## What this does not establish

These changes improve loss tolerance and make a future occurrence more
diagnosable; they do not prove why the startup packet was dropped or why the
fully late packet occurred. The 30 ms mixer reorder window remains unchanged:
there is not yet a synchronized capture-arrival-to-mixer analysis showing that
it should be widened. No arbitrary buffer increase, timestamp correction,
resampling change, or audio compensation was made.

The audio packet trace remains opt-in. When enabled it now retains the first
128 packets as startup evidence and a rolling window of the latest 2,048
packets per source. If the session is long enough to create a gap between
those windows, the export preserves packet sequence numbers and reports the
overwritten-record count. No PCM payload is stored. The enabled trace adds
per-packet bounded-memory writes and existing tone analysis; its runtime cost
has not been measured, so it should remain off for ordinary performance runs.

## Focused validation

Deterministic tests cover more than 512 small loss events, the five-second
expiration boundary, microphone starvation, loopback inactivity after packet
activity, explicit worker failure before any packet, partial-late and already
mixed-frame accounting through eviction, and startup-plus-rolling trace
retention. `GetTickCount64` provides integer millisecond values but Windows
clock resolution/coalescing can be coarser; that is adequate for the
five-second loss policy and is not a 1 ms precision claim.

The focused source corrections at that checkpoint were covered by local Debug and Release CTest
runs (**496/496 each**), and the Release desktop executable builds. The live
playback-to-idle-to-playback loopback behavior remains a targeted hardware
validation item; no ordinary or long recording is required.

An isolated Release microbenchmark measured the bounded trace-ring `append`
operation at a **19.47 ns median** over seven 1,000,000-event batches, versus
0.47 ns for an empty disabled-branch control. This measures the record copy and
ring indexing only; it excludes QPC sampling, tone analysis, scheduling and
full-session instrumentation cost. Compiler: MSVC 19.52.37029, `/O2`; probe
SHA-256: `7778393377E416FD5EE5070BA8F2F35D296AA7C0F97C527AE0392BCDF59A2026`.
This is a component microbenchmark, not a whole-recorder overhead estimate.

### Short Normal/CFR desktop recording

The clean Release build from commit `757b1caf012d94bdc8b968f62d78895566e28789`
was exercised in a Normal/CFR desktop recording on 2026-12-04. The session
started on AC and recorded a transition to battery at 19:58:29 with Windows
Energy Saver off. The media timeline was 521.536 seconds (about 8m42s).

- 1920x1080 H.264 at 30 FPS, configured 8 Mbps; 15,646 video frames, with zero
  missed scheduled slots and zero unsubmitted video samples.
- Microphone and loopback capture were enabled. The microphone produced 52,159
  captured/enqueued packets and 52,152 mixed PCM blocks were submitted to the
  writer. FFprobe found 24,447 encoded AAC packets. These are distinct stages
  and counts.
- Zero mixer drops/rejections/late frames, source-starvation events, audio
  capture-queue drops, writer losses, terminal pipeline failures, or generated
  silence. One startup WASAPI discontinuity was logged with a zero estimated
  gap. The 2,400 pre-origin discarded frames (50 ms) and 43 trimmed frames
  belong to the intentional alignment of startup audio before the first video
  origin; they are not reported as in-session mixer loss.
- Full FFmpeg software decode passed. Video duration was 521.533300 seconds and
  audio duration 521.535979 seconds, a 2.679 ms stream-end difference. There
  were no decoded-content markers in this recording, so this does not establish
  marker-based A/V synchronization.
- 104 resource samples measured average/peak normalized recorder CPU of
  3.063%/3.958%, private memory of 236.3/244 MiB, and working set of
  241.5/250 MiB. Minimum sampled available system RAM was 2,302 MiB.
- No loopback packets were observed. This is consistent with no system
  playback during the session; if system audio was expected, loopback capture
  needs a separate check.

This is a successful short functional recording across an observed AC-to-battery
transition. Audio-path QPC tracing was not enabled, so packet arrival-to-mixer
latency was not measured. The earlier startup mixer drop and late microphone
packet root causes remain unresolved; this successful run shows they did not
recur in this session, not that their causes have been fixed.

No further routine hardware recording is needed after this pass. If a mixer
loss or source stall recurs, preserve diagnostics and enable
`SR_AUDIO_PATH_TRACE=1` for one short Normal/CFR run so startup and recent
packet-arrival QPC and WASAPI device-timestamp records are available. Inspect
that evidence before any extended campaign.

## Final focused audio reliability checkpoint

Source review after commit `a201f766` found three additional defects. The
following corrections were implemented locally on the same feature branch:

- A terminal `GetBuffer` result now exits the outer capture-event loop after
  leaving the packet-drain loop. `ReleaseBuffer` HRESULTs are checked at all
  successful-packet sites; a release error terminates the worker rather than
  retrying an uncertain GetBuffer/ReleaseBuffer pair. Eight consecutive
  recoverable `GetBuffer` errors escalate to worker failure, while packet
  inactivity itself remains non-fatal for loopback.
- Recording stop state is separated from output-sink health. Upstream audio
  failures mark the recording incomplete and stop new admission, but CFR and
  adaptive paths may drain already accepted encoder output while the writer
  remains healthy. Actual mux or writer failures disable further drain writes.
  In adaptive mode, audio worker/starvation and persistent mixer-loss stops do
  not set the separate coordinator/timeline-integrity failure flag, allowing
  the existing coordinated encoder drain to run. Final outcome remains
  incomplete even if draining and MP4 finalization succeed.
- Trace snapshots clamp the rolling range to the recorded count, so empty and
  startup-only loopback histories export safely. Opt-in audio packet history
  freezes on the first WASAPI discontinuity or source queue rejection, retaining
  startup plus recent pre-incident context. Later packet records are counted
  separately from ring overwrites; no PCM data is retained.

Focused tests cover terminal worker loop-exit decisions, escalation after
repeated recoverable GetBuffer errors, empty/short/exact-startup/rolling trace
snapshots, first-incident freeze accounting, and shared CFR/adaptive failure
drain-policy simulations. The drain tests use accepted sample IDs and a fake
writer gate; they do not inject failures into the real Media Foundation writer
or hardware encoder.

The completed local Debug and Release CTest runs passed **504/504 each** after
the final changes, and both Debug and Release desktop executables built. The
only build warnings were the existing MSVC C4324 padding warnings from the
aligned bounded-queue types. No ordinary recording was launched. The targeted
45-second playback-idle-playback loopback hardware check remains for the user;
this code review and software tests do not establish endpoint behavior on the
machine. The cause of the earlier late microphone packet and startup mixer
drop remains unresolved.

### Stop boundary and trace follow-up

Review of the asynchronous failure Stop path found that controller admission
could end before the UI-dispatched Stop thread published a cutoff and stopped
capture producers. `RecordingStopBoundary` now publishes the first failure-time
cutoff before recording incompleteness becomes visible, preserves that cutoff
when Stop arrives later, and signals completion only after capture and audio
producers have been joined. CFR final audio draining and adaptive coordinated
finalization wait for that producer-stop signal when the writer is still
healthy. If no Stop dispatcher exists, final draining is skipped with an
explicit diagnostic instead of using an unset boundary.

Opt-in packet-trace snapshots and counters are synchronized with the capture
worker. A zero-gap startup discontinuity leaves the rolling history active;
positive timestamp gaps, source queue rejection and downstream mixer loss
freeze the recent histories. Mixer loss freezes both source traces to retain
correlated context. The trace still uses bounded metadata only and stores no
audio samples.

The focused tests include delayed Stop-dispatch boundary ordering, failure-time
cutoff preservation, concurrent trace append/snapshot, and zero-gap startup
trace behavior. Full Debug and Release CTest totals are **507/507 each** after
these changes; the Release application was rebuilt. The only build warnings
were existing MSVC C4324 padding warnings from aligned bounded queues. No
hardware recording was run. The targeted playback-idle-playback loopback check
remains pending, and the earlier late microphone packet and startup mixer-drop
root causes remain unresolved.
