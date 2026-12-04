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
  evicted, already-accounted late frames are excluded so the same samples are
  not counted twice.
- The five-second loss policy now uses fixed 1 ms buckets (5,001 counters),
  aggregating multiple events in a millisecond. Event rate can no longer evict
  earlier loss records from a fixed event-count ring. Its boundary is exact to
  the `GetTickCount64` millisecond resolution.
- CFR and adaptive controllers check enabled audio sources for absent capture
  packet progress. A microphone source that produces no packet within two
  seconds of start or its last packet triggers a controlled Stop. Loopback
  starvation is monitored only after it has produced a packet, because a
  session with no system playback can legitimately have no loopback samples.
  The two-second interval is a diagnostic/safety threshold, not a measured
  WASAPI failure boundary.
- A failed WASAPI event wait is retained in diagnostics and ends that capture
  worker rather than retrying in a tight loop. The controller detects the
  resulting lack of source progress and stops in a controlled manner.

## What this does not establish

These changes improve loss tolerance and make a future occurrence more
diagnosable; they do not prove why the startup packet was dropped or why the
fully late packet occurred. The 30 ms mixer reorder window remains unchanged:
there is not yet a synchronized capture-arrival-to-mixer analysis showing that
it should be widened. No arbitrary buffer increase, timestamp correction,
resampling change, or audio compensation was made.

The per-discontinuity capture trace remains opt-in and bounded. Ordinary
recording diagnostics report counters and latest packet positions, not a full
per-packet history. The next short hardware validation should enable
`SR_AUDIO_PATH_TRACE=1` for one recording if investigating timing; the trace is
bounded to 2,048 packets per source and reports dropped trace records.

## Focused validation

Deterministic tests cover more than 512 small loss events, the exact five-second
expiration boundary, source startup/packet starvation timing, loopback with no
observed playback, and partial-late loss followed by queue eviction. Full local
CTest passed **490/490 in Debug and 490/490 in Release** for this checkpoint.
The Release desktop executable also built successfully.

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
loss or source stall recurs, preserve the diagnostics and collect one short
Normal/CFR run with `SR_AUDIO_PATH_TRACE=1` in the recorder process so bounded
packet-arrival QPC and WASAPI device-timestamp records are available for
correlation. Inspect that evidence before any extended campaign.
