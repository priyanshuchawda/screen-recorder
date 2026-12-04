# Real-world battery recording — 2026-12-04 16:50:59

## Evidence and verification

The 1,023,547,887-byte MP4 and its diagnostics/timing sidecars are preserved
locally under `C:\Users\Admin\Videos\Recordings` and
`C:\Users\Admin\Videos\Recordings\_diagnostics`. The log identifies clean
Release commit `22a70e7922d8fb67b5fc871e596aa559c4560c75`, 1920x1080 at 30 FPS,
8 Mbps, Normal/CFR, and the Intel Quick Sync H.264 MFT. The laptop remained on
battery with Windows Energy Saver off. Requested and effective stream settings
matched.

I independently ran FFprobe packet counting and a full FFmpeg software decode
on the actual MP4. Video is H.264 Main, 1920x1080, 30/1 FPS, 30,015 packets and
1000.499967 seconds. Audio is AAC-LC, 48 kHz stereo, 46,898 packets and
1000.490646 seconds. Full decode exited 0. All packet PTS and DTS values are
strictly increasing for both streams. The audio/video stream-end difference is
9.321 ms, but this is not decoded-content marker synchronization; this session
had no controlled A/V markers.

## Recording reliability

| Measurement | Result |
| --- | ---: |
| Media duration | 16m 40.5s |
| Scheduled CFR frames | 30,015 |
| Missed scheduled slots | 0 |
| Captured frames | 22,445 |
| Encoded video samples | 30,015 |
| Encoder input/output | 30,015 / 30,015 |
| Writer accepted/completed | 130,062 / 130,062 |
| AAC packets in MP4 | 46,898 |
| Writer rejections, losses, or failures | 0 |
| Final surface leases | 0; high-water 3/18 |
| Finalization | 31 ms Sink Writer; 38 ms session summary |
| Full decode | Passed |

These are strong sustained 1080p30 battery reliability results for this one
session. They do not establish reliability at every workload, power condition,
or duration.

## Resource observations

Calculated from all 199 resource samples:

| Resource | Average | P95 | Peak |
| --- | ---: | ---: | ---: |
| Process CPU, normalized over 12 logical processors | 4.188% | 4.906% | 7.109% |
| Private memory | 237.8 MiB | 244 MiB | 244 MiB |
| Working set | 238.2 MiB | 243 MiB | 245 MiB |
| DXGI local memory | 115.24 MiB | 115.25 MiB | 115.25 MiB |
| System memory load | 89.34% | 92% | 96% |
| Available system memory | 1,631.9 MiB average | — | 526 MiB minimum |

DXGI local memory on this Iris Xe is GPU-managed shared system memory and
should not be added to process memory. The low 526 MiB available-RAM sample
shows system memory pressure; the recorder still met its scheduled-frame and
writer accounting in this session. That does not establish behavior under all
memory pressure conditions.

Battery resource samples moved from 79% at the first sampled point to 64% at
the final sampled point. The Stop-time power snapshot was reconciled later and
reported 65%. These are whole-system battery readings, not recorder-attributed
energy measurements.

The log reports one microphone startup discontinuity with zero estimated
missing audio. Loopback had zero packet notifications. Whether system audio was
playing during this session is unknown, so no conclusion about loopback capture
can be drawn.

## Limits

The sidecar reports video/audio durations within 9.321 ms and the packets and
full decode are valid, but no marker or content-based detector ran on this
recording. The 40 ms decoded-content A/V acceptance criterion is therefore
not established by this session. Battery percentage is not an energy meter;
this is not evidence of energy savings. The recording supports the reliability
claim above, not a performance or power-efficiency comparison.

Raw diagnostics, sidecar, packet timestamps, FFprobe output, full-decode log,
and machine-readable audit summary remain local in `_diagnostics`; no personal
recording media or raw logs are added to Git.
