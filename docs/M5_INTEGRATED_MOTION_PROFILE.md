# M5 Integrated Continuous-Motion Profile

Status: one clean matched desktop continuous-motion pair completed as
exploratory evidence. No production optimization or power configuration
change was made.

## Matched desktop setup

`tools/experimental/Invoke-DesktopMotionPerformancePair.ps1` drives the
test-only `ScreenRecorderPerfTest` executable through the existing Win32 UI
privacy-cover runner. It runs Normal/CFR and app Power Saver/adaptive from the
same clean Release checkpoint with the same generated workload:

- 1280x720, 60 FPS, 5 Mbps H.264 Quick Sync target.
- 60 seconds of full-screen synthetic motion at 60 updates per second.
- Continuous synthetic PCM rendered to the loopback device; microphone capture
  is disabled in the test executable.
- Camera overlay off; dirty-region filtering off.
- AC connected, Balanced power plan, Windows Energy Saver off.

The application derives bitrate from its selected resolution and frame rate in
Normal builds. The separate local profiling target accepts a bounded INI
bitrate override so both desktop recording modes can use the requested 5 Mbps
profile without changing production code behavior. Its settings file is inside
the run evidence directory; the user's `%APPDATA%` settings file is never
opened by this target.

The runner's opaque cover and pixel checks protect every display. It rejects
incomplete screen coverage, missing workload updates, invalid continuous-PCM
accounting, an unexpected mode, missing output, incomplete resource samples,
or a power-state transition. The pair script checks that the source tree is
clean, records executable hashes and the source commit, checks Balanced/AC/
Energy Saver state and disk space, and validates each output using the strict
CFR or VFR verifier. All raw output must remain outside the repository.

The performance workload now signals completion while its final synthetic
frame remains visible. The runner stops the recording at that boundary and
then releases the workload window; this avoids mistaking the privacy cover
appearing after workload teardown for an in-recording coverage failure.

## Collected evidence

Each run writes a runner report, the workload event log, cumulative process
CPU and one-second memory samples, the MP4, and the controller diagnostic and
timing sidecars. The runner reports process CPU seconds and wall interval from
workload start through completed Stop, normalized by the active logical
processor count, plus peak private bytes and working-set bytes. Media
verification runs afterward and is excluded from the process measurement.

Controller diagnostics preserve capture, conversion, encoder, coordinator,
queue, wakeup, surface-pool, writer, and drain counters for offline
reconciliation. This baseline deliberately does not enable detailed audio
tracing or heap tracing. GPU-engine energy attribution is not provided by this
harness and must not be inferred from conversion or submission counts.

## Matched pilot result — 2026-12-03

Clean Release build at commit `75c271e`, AC/Balanced, Windows Energy Saver
off, loopback-only audio, 1280x720, 60 FPS maximum, 5 Mbps H.264 Quick Sync,
60-second full-screen motion at 60 updates/s. Battery moved from 53% to 55%
while charging. Both workload logs report 3,600/3,600 updates, zero missed
updates, and valid full-screen coverage. Both recordings decoded completely
and reported zero capture, encoder, writer, or audio losses.

| Measure | Normal / CFR | App Power Saver / adaptive | Difference |
| --- | ---: | ---: | ---: |
| Recorder CPU time | 9.594 s | 11.141 s | +1.547 s (+16.1%) |
| Process measurement wall interval | 60.594 s | 60.625 s | +0.031 s |
| Normalized recorder CPU | 1.319% | 1.531% | +0.212 percentage points |
| WGC capture/conversion submissions | 3,354 | 3,376 | +22 |
| Video encoder inputs and outputs | 3,610 | 3,376 | 234 fewer (6.48%) |
| Output file size | 38,418,911 B | 35,985,559 B | −6.33% |
| Peak private bytes | 191,881,216 B | 191,545,344 B | −0.18% |
| Peak working set | 192,655,360 B | 192,258,048 B | −0.21% |
| Writer accepted / written | 9,625 / 9,625 | 9,383 / 9,383 | No losses |

The adaptive file passed strict VFR packet, per-stream PTS/DTS, heartbeat,
stop-cutoff, gap/overlap, and full-decode checks. The CFR file passed the
strict CFR verifier. The media durations were 60.166650 s (CFR) and 60.072300
s (adaptive); the runner process intervals were closely matched, but the
different video sample counts and end durations remain a comparison caveat.

This single pair shows a possible continuous-motion CPU regression: adaptive
used 16.1% more process CPU while submitting 6.48% fewer encoded video samples.
It does not establish repeatability or identify the cause. Capture and
conversion counts were nearly equal, so this pair provides no evidence of
capture-conversion savings. Memory was effectively unchanged. GPU-engine
activity, system energy, and thermal behavior were not measured.

Raw reports, MP4s, timing sidecars, workload events, and process samples are
preserved locally under `%LOCALAPPDATA%\Temp\ScreenRecorder-M5-20261203-003520`.
The adaptive VFR verification command uses the sidecar's `media_stop_cutoff_pts`
converted from 100-ns units to seconds; this motion workload has no AV marker
events, so the independent marker matcher is not enabled.

## Repeating a matched pair

From PowerShell, choose a new output directory outside this repository and run:

```powershell
.\tools\experimental\Invoke-DesktopMotionPerformancePair.ps1 `
  -OutputRoot 'D:\ScreenRecorder-M5\motion-pair-01'
```

The script refuses a dirty source tree, non-Balanced scheme, battery power,
Windows Energy Saver, insufficient free space, missing binaries, wrong build
provenance, an invalid workload, an integrity failure, or a power transition.
It does not change the active power plan or any user setting. A failed run's
evidence is retained for diagnosis.

## Interpretation limits

This is a single paired pilot. It cannot establish repeatability, energy
savings, battery behavior, or thermal sustainability. The possible adaptive
CPU overhead merits one bounded CPU/allocation attribution pass before any
optimization is selected. Do not infer energy savings from CPU usage, file
size, or frame-count changes.
