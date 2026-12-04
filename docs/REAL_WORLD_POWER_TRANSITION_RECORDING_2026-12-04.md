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
| Build | Release from `a60dce5`; working tree was dirty, and the executable was not rebuilt from the later `a70070d` observer correction |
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
latency. The log's own transition snapshots instead contained these stale
latencies: 0.148 ms for Energy Saver on, 281.31 ms for AC connected, and
281.31 ms for Energy Saver off. The stale values were copied from the preceding
reconciliation. The pushed fix computes each transition's own delta from its
notification QPC and stamps it with the current reconciliation QPC.

Transition snapshots intentionally combine two timescales: `source`,
`energy_saver`, `last_notification`, and `notification_qpc` preserve the
notification event; API validity/error, battery percentage, scheme, and their
observation timestamps come from the subsequent API reconciliation. They are
not one simultaneous hardware snapshot. The fix copies battery fields from the
same API observation as `last_valid_observation_qpc`, while preserving the
notification-derived source and saver state. The recording's build was dirty
and predates this correction; the correction is software-tested but was not
validated by another power-transition recording.

| Event | Stale value in recording | Notification-to-controller-log interval |
| --- | ---: | ---: |
| Energy Saver enabled | 0.148 ms | 281.36 ms |
| AC connected | 281.31 ms | 4.38 ms |
| Energy Saver disabled | 281.31 ms | 2.63 ms |

## Resource and audio observations

Across 577 resource samples at roughly five-second intervals, normalized
process CPU averaged 4.36% (P95 4.99%, maximum 6.21%). Private memory averaged
241.3 MiB (P95 248 MiB, maximum 251 MiB); working set averaged 246.4 MiB (P95
252 MiB, maximum 255 MiB). Process DXGI local memory averaged 116.2 MiB (P95
and maximum 123.2 MiB). These DXGI values are memory usage, not GPU utilization,
and overlap shared system memory rather than adding to process-memory totals.
No validated energy or GPU-engine measurement was collected.

Resource samples grouped by recorded power-transition QPCs:

| Period | Approx. duration | Average CPU | Average private memory | Average working set | Average capture FPS | Output FPS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Battery, Energy Saver off | 21m19s | 4.35% | 237.5 MiB | 242.4 MiB | 21.71 | 30 |
| Battery, Energy Saver on | 17m59s | 4.47% | 243.5 MiB | 248.7 MiB | 20.82 | 30 |
| AC, Energy Saver on then off | 8m56s | 4.15% | 246.2 MiB | 251.5 MiB | 21.30 | 30 |

These periods were not independently controlled. CPU and memory differences
cannot be attributed to power state because content and system load varied.
Energy Saver did not show lower average CPU in this session; that is not an
energy comparison. Battery fell from 38% to about 6% over approximately 39
minutes unplugged and ended at 14% after AC was connected. This is whole-laptop
battery change, not recorder-attributed consumption.

Encoder output latency P95 was 8.192 ms, writer latency P95 upper bound was
512 microseconds, encoder drain was 1 ms, Sink Writer finalization 31 ms, and
overall Stop completion about 135 ms. Microphone packets observed: 289,438;
loopback packets observed: zero. One microphone discontinuity was reported with
an estimated missing duration of zero. Loopback packet notifications remained
zero even though loopback was enabled in the configuration, so this recording
does not validate loopback capture. If active system playback is confirmed
during a future focused trial, investigate that path. The recording also lacks
discrete A/V markers; the 40 ms decoded-content marker criterion is untested
here.

## M5.9 interpretation

This recording adds real-world Normal/CFR evidence for long-duration operation
across user-driven power-state changes: full decode and balanced capture,
encoder, and writer accounting; no missed CFR deadlines; and complete surface
release. It does not close M5.9 because it was 1080p30 rather than the pending
720p60 battery-motion condition, had no decoded-content markers, did not test
adaptive recording, and did not cover every planned Energy Saver cell. It does
not resolve the earlier clustered deadline incident, intermittent A/V offset,
or adaptive battery-to-AC transition validation.

