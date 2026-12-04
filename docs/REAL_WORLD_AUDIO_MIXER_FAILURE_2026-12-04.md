# Audio mixer loss and automatic-stop investigation — 2026-12-04

## Finding

Three conventional-MP4 recording sessions on 2026-12-04 exposed a production
failure mode. A single packet-level loss in the audio mixer was treated as a
terminal recording failure, even when video encoding and writing were otherwise
healthy. The controller requested Stop immediately, which could discard video
already accepted by the encoder but not yet submitted to the writer.

The long session began at 18:22:28 and ran for about 19m18s. One 480-frame
microphone packet (10 ms at 48 kHz) arrived fully late near 18:41:46.721. The
recording Stop request followed about 18 ms later. The power log still reported
battery at 7%; an AC notification followed about 0.7 seconds after the Stop
event. Thus the user observed the recording end around the time AC was
connected, but the recorded trigger was audio mixer loss before the AC
notification.

A second session at 18:44:14 failed about 0.02 seconds after media startup
while the machine was already on AC. It logged one microphone packet drop,
zero late frames, then automatic Stop. The writer had received no media
samples; finalization returned `0xC00D4A44` (`MF_E_SINK_NO_SAMPLES_PROCESSED`).
The resulting partial file was zero bytes. This independently shows the
failure is not specific to plugging in the charger. A third AC session at
18:44:21 produced a valid 0.93-second MP4.

The existing short recording and the finalization error are downstream effects
of the original mixer-loss stop. The finalization HRESULT is consistent with a
writer that received no samples, rather than a separate container defect.

## Evidence from the three MP4 files

The long MP4 probes as 1920x1080 30 FPS H.264 plus AAC, with duration
1157.899967 seconds, 34,737 video packets, and 54,276 AAC packets. Full
software decode passed. Its diagnostic report records 34,738 scheduled video
frames, 34,737 written, one late 480-frame microphone packet, and otherwise
zero writer failures.

The 18:44:14 `.partial.mp4` is 0 bytes and has no recoverable media evidence.
The 18:44:21 MP4 is 1920x1080 H.264 plus AAC, 0.933 seconds, with 28 video and
44 audio packets; full software decode passed.

These checks confirm file/container decode and packet counts. They do not
establish decoded-content A/V alignment for the long session.

## Mixer behavior correction

Normal/CFR and adaptive controllers now treat an isolated mixer packet loss as
recoverable: the recording continues, reports audio degradation, records the
source, packet timestamp and frame count, loss amount, and queue statistics
before and after the push. The mixer records transient pre-trim queue high-water
values so a timestamp-span outlier is not hidden by immediate eviction.

Loss is tracked separately for microphone and loopback. The controller requests
a controlled Stop only when one source accumulates at least 48,000 lost frames
(one second at 48 kHz) in a rolling five-second window. This is an explicit
guardrail, not a claim that one second of missing audio is acceptable. Any
single isolated loss remains visible in the final recording outcome and
diagnostics. The exact cause of the startup drop remains unproven; the new
before/after queue evidence should make a future occurrence diagnosable.

The “partial file” error no longer calls a retained partial recoverable. It
states that the file may be empty or unplayable. This matches the observed
zero-byte startup failure.

## Validation status

The new behavior has deterministic unit coverage for mixer queue loss
accounting, transient high-water observations, isolated versus persistent loss
policy, rolling-window expiration, and final recording outcome classification.
Full local Debug and Release suites passed after the change. Live hardware
recording validation is still required; no new hardware recording was used to
claim that this production correction resolves all audio drop causes.
