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

Recommended next hardware check: one 2–5 minute Normal/CFR recording on AC with
the microphone enabled. Confirm full decode, scheduled video accounting,
microphone packet/discontinuity counters, source-health status, writer drain,
and finalization. If loss recurs, preserve its diagnostics and the bounded
audio-path trace; do not begin a long recording campaign until the new
instrumentation has been inspected.
