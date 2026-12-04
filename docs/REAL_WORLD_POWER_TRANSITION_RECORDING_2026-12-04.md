# Real-World Power-Transition Recording — 2026-12-04

## Summary

The 48m14s Normal/CFR recording `ScreenRec_2026-12-04_14-47-25.mp4` completed
across battery, Windows Energy Saver, and AC transitions. Packet accounting,
full decode, and the recorder's capture/encoder/writer diagnostics passed for
this session. This is useful long-duration reliability evidence, not a decoded
content A/V marker test, an adaptive-mode test, or proof of energy savings.

The MP4 and raw diagnostics remain local under
`C:\Users\Admin\Videos\Recordings`; the multi-gigabyte recording is not
committed.

## Recording and power conditions

| Item | Observation |
| --- | --- |
| Build | Release from `a60dce5`, working tree was dirty |
| Mode and stream | Normal/CFR, H.264 Main, 1920x1080, 30 FPS, configured 8 Mbps |
| Duration and file | 2,894.300 s; 2,962,864,925 bytes |
| Start | Battery, 38%, Windows Energy Saver off |
| Transition 1 | Windows Energy Saver on, battery 21%, about 15:08:45 |
| Transition 2 | AC connected while Energy Saver was on, about 15:26:44 |
| Transition 3 | Energy Saver off after AC connection, about 15:26:44 |
| End | AC, Energy Saver off, battery 14% |
| Pause intervals | None |

No power settings were changed by the recorder or this analysis. The session
therefore covered Battery/Saver-off, Battery/Saver-on, and AC/Saver-on then
off, but did not start on AC or exercise adaptive mode.

## Media and session integrity

| Check | Result |
| --- | --- |
| FFmpeg full software decode | Passed, exit code 0 |
| Video packets | 86,829; monotonic PTS/DTS, no packet timestamp gaps |
| AAC packets | 135,670; monotonic PTS/DTS, no packet timestamp gaps |
| Stream end difference | About 6.667 ms; packet timeline check only |
| Video scheduled / encoded / written | 86,829 / 86,829 / 86,829 |
| CFR missed scheduled slots | 0 |
| Encoder backpressure / errors / drain | 0 / 0 / drain complete |
| Writer accepted / written / losses | 376,257 / 376,257 / 0 |
| Capture drops and queue losses | 0 |
| Surface high-water / remaining | 4 of 18 / 0 after teardown and writer finalization |
| Session classification | Complete |

The writer's 289,428 audio submissions are mixed PCM blocks, not encoded AAC
packets. The MP4 contains 135,670 AAC packets. The final CFR frame begins
before the common Stop cutoff; its frame-grid tail and the AAC packet tail are
not decoded-content synchronization measurements.

The timing sidecar records a common Stop cutoff at 2,894.2884538 s. The final
video PTS is 2,894.266667 s, and the final AAC packet begins at 2,894.272 s.
Their packet/sample durations extend slightly past the cutoff, consistent with
frame and packet granularity; this run has no marker workload to validate
content alignment.

## Power-observer evidence and instrumentation correction

The monitor registered for power notifications. The recording diagnostics
report six notifications, two duplicates, zero stale notifications, zero
notification-queue drops, and zero transition-history drops. The stream stayed
at 1080p30 and configured 8 Mbps; no runtime stream-format change was reported.

The observed event-to-controller-log intervals were approximately:

| Event | Notification-to-log interval |
| --- | ---: |
| Energy Saver on | 281.36 ms |
| AC connected | 4.38 ms |
| Energy Saver off | 2.63 ms |

These are QPC differences between notification arrival and controller-side
diagnostic logging. They are not physical-transition-to-policy-application
latency. Source inspection found that transition-history snapshots copied the
previous batch's `notification_to_observation_qpc` before the current API
reconciliation updated the live snapshot. Therefore, the transition latency
field in this recording is stale and must not be used as the observer's
per-transition latency result. A focused fix now stamps each retained
notification transition with the current reconciliation QPC and computes its
own delta from that transition's notification QPC. A deterministic regression
test covers the stale-value case.

## Resource and audio observations

Across 577 resource samples at roughly five-second intervals, normalized
process CPU averaged 4.36% (range 2.65–6.21%). Private memory averaged 241.3
MiB and peaked at 251 MiB; working set averaged 246.4 MiB and peaked at 255
MiB. Process DXGI local memory averaged 121.8 MB and peaked at 129.2 MB. These
DXGI values are memory usage, not GPU utilization. No validated energy or GPU
engine measurement was collected.

One microphone discontinuity was reported with an estimated missing duration
of zero. Loopback packet notifications remained zero even though loopback was
enabled in the configuration, so this recording does not validate loopback
capture. It also lacks discrete A/V markers; the 40 ms decoded-content marker
criterion is untested here.

## M5.9 interpretation

This recording adds real-world Normal/CFR evidence for long-duration operation
across user-driven power-state changes: full decode and balanced capture,
encoder, and writer accounting; no missed CFR deadlines; and complete surface
release. It does not close M5.9 because it was 1080p30 rather than the pending
720p60 battery-motion condition, had no decoded-content markers, did not test
adaptive recording, and did not cover every planned Energy Saver cell. It does
not resolve the earlier clustered deadline incident, intermittent A/V offset,
or adaptive battery-to-AC transition validation.

