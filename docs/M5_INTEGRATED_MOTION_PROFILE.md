# M5 Integrated Continuous-Motion Profile

Status: one clean matched desktop continuous-motion pair completed on AC and
one on battery as exploratory evidence. The same executable hashes and
profiling method were used for the AC/battery pair. No production optimization
or power configuration change was made.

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

## Battery CPU-attribution pair — 2026-12-03

One additional matched Normal/CFR and app Power Saver/adaptive pair was run on
battery after adding an explicit battery option to the local runner. The run
used commit `6ff1372e9e450e240743a5f87a7ee0723ddbd258`, a clean Release source
tree, the same 1280x720 / 60 FPS / 5 Mbps Quick Sync profile, 60-second
full-screen synthetic motion at 60 updates/s, loopback-only continuous
synthetic PCM, Balanced power plan, Windows Energy Saver off, camera off and
dirty-region filtering disabled. Adaptive ran first. Battery was 45% at the
adaptive start and end, then 44% at the CFR start and end; AC remained
disconnected for the pair. Workload completion, event-log accounting, screen
coverage, expected recording mode, process measurement and output checks all
passed for both runs.

| Measure | Normal / CFR | App Power Saver / adaptive | Difference |
| --- | ---: | ---: | ---: |
| Recorder process CPU time | 18.578 s | 19.516 s | +0.938 s (+5.05%) |
| Process measurement wall interval | 60.672 s | 61.094 s | +0.422 s |
| Normalized process CPU | 2.552% | 2.662% | +0.110 percentage points |
| Peak private bytes | 191,852,544 B | 191,447,040 B | −0.21% |
| Peak working set | 197,050,368 B | 197,971,968 B | +0.47% |
| Output file size | 38,375,779 B | 34,002,197 B | −11.40% |

The CFR file passed full decoding and its CFR, stream timing, audio continuity
and A/V boundary assertions. The adaptive file passed full decoding, strict
per-stream PTS/DTS ordering, 500 ms heartbeat, gap/overlap and exact stop
cutoff checks. It contained 3,184 video and 2,840 audio packets; its video and
audio ended at 60.577367 s and 60.586666 s respectively, a 9.299 ms end delta.
Both runs reported complete synthetic workload accounting and screen coverage,
and their final diagnostics reported zero capture, encoder, audio or writer
losses. This is one exploratory battery pair, not evidence of repeatability or
energy savings.

### ETW attribution evidence and limits

A bounded custom WPR trace captured sampled CPU stacks, process/thread and
loader events, context switches and ready-thread events for the pair. The ETL
was 210,108,416 bytes over 147.935 s; WPR/xperf reported zero lost events and
buffers. The raw trace and xperf reports remain local under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5-CPU-Attribution-Battery-20261203-013021`.
They are intentionally not committed.

The trace spans application startup, recording, stop and teardown. Its
whole-process sample totals therefore do not isolate the runner's
steady-state CPU measurement and should not be used to confirm or refute the
5.05% process-CPU difference. Context-switch CPU totals also cover each
process's full trace lifetime; thread IDs were collected, but this report does
not map them reliably to recorder roles. Function-level application symbols
resolved from a separate optimized Release-with-symbols build. Most Windows
and Intel driver/MFT frames remain unresolved because only local project
symbols were available. A separate ETW decoder service failed to read even a
small preflight trace, so analysis used local xperf; built-in broad WPR profiles
were rejected after producing traces with substantial lost events.

Across the full process trace, sampled stacks show substantial activity in
Windows kernel/runtime, Intel graphics components, Quick Sync/MFT, AAC and
Media Foundation modules. Application frames appear in the adaptive controller
loop, pipeline wait, frame pacer, capture callback, encoder worker, audio
capture and mixer. The sampled `AudioTimelineMixer::mix_source` weight was
similar in both modes (48,060 adaptive; 47,987 CFR), while the adaptive loop
and pacer had additional sampled work as expected. These sample weights are
not allocator CPU measurements and the trace window is not steady-state
aligned; they do not establish a dominant application bottleneck. No evidence
currently justifies allocation pooling or another production optimization.

The earlier AC pair in this document used commit `75c271e` and a different
executable checkpoint; it is historical context and is not used for the
matched power-state comparison below. CPU time is not energy consumption, and
no reliable system-energy or thermal measurement was collected.

The battery pair's local provenance records source commit, clean-tree state,
configuration, power state, workload and runner/app/workload SHA-256 hashes in
`pair-provenance.json`. The local reports and media are preserved beside it;
the ETL and detailed traces remain outside Git.

## Same-build AC CPU-attribution pair — 2026-12-03

After the battery pair, the same runner, application and workload binaries
were run on AC in adaptive-first order. Their SHA-256 hashes exactly match the
battery pair. The binaries embed source commit
`6ff1372e9e450e240743a5f87a7ee0723ddbd258`; the current branch had only a
documentation change after that build. Settings matched the battery pair:
Release, Balanced, Energy Saver off, 1280x720, maximum 60 FPS, 5 Mbps Quick
Sync H.264, 60-second full-screen synthetic motion at 60 updates/s, continuous
loopback PCM, camera off and dirty-region filtering disabled. AC was connected
at both boundaries; the battery percentage increased from 64% to 66% across
the pair. Both workload logs completed all 3,600 updates, screen coverage
passed, the runner returned the recorder to idle, and both independent media
verifiers passed full decoding and their mode-specific timing checks.

| Measure | Normal / CFR | App Power Saver / adaptive | Difference |
| --- | ---: | ---: | ---: |
| Recorder process CPU time | 11.984 s | 12.266 s | +0.281 s (+2.35%) |
| Process measurement wall interval | 61.188 s | 61.187 s | −0.001 s |
| Normalized process CPU | 1.632% | 1.671% | +0.039 percentage points |
| Peak private bytes | 191,619,072 B | 191,664,128 B | +0.02% |
| Peak working set | 197,066,752 B | 196,493,312 B | −0.29% |
| Video encoder outputs | 3,638 | 3,384 | 254 fewer (6.98%) |
| Output file size | 38,721,851 B | 36,081,816 B | −6.82% |

The adaptive file had 3,384 video and 2,841 audio packets, no packet gaps,
overlaps or PTS/DTS ordering errors, a maximum 500.433 ms video sample, and a
4.817 ms audio/video end delta. The CFR file passed strict 60 FPS cadence and
audio continuity checks. Both final controller summaries reported complete
encoder input/output and writer accounting with zero reported capture,
encoder, audio or writer loss. Surface leases were zero after controller and
encoder shutdown and again after writer finalization; high-water occupancy was
2/18 for adaptive and 3/18 for CFR.

### Cross-power comparison and attribution limits

| Mode | AC CPU time | Battery CPU time | Battery versus AC |
| --- | ---: | ---: | ---: |
| Normal / CFR | 11.984 s | 18.578 s | +55.0% |
| App Power Saver / adaptive | 12.266 s | 19.516 s | +59.1% |

Within each single pair, adaptive CPU was 2.35% higher than CFR on AC and
5.05% higher on battery. Adaptive output size was 6.82% lower on AC and 11.40%
lower on battery. These are one-pair comparisons, not repeatability or energy
results. The previous AC reference pair used different binaries and is not
combined with these numbers.

The same custom WPR profile was used for both power-state traces. The AC ETL
was 154,009,600 bytes. Its xperf summary counted 3,070,006 events, including
1,566,984 context switches and 135,186 sampled-profile events; the summary
contained no lost-event record. The adaptive/CFR process IDs and thread IDs
were captured, but context-switch output does not reliably map each thread ID
to a recorder role. The trace includes process startup, recording, Stop and
teardown, so sampled whole-process totals cannot isolate steady-state process
CPU. Application symbols resolved; Windows and Intel driver/MFT function names
remain mostly unresolved. The trace did not record usable per-core frequency
or P/E-core placement, so those cannot explain the cross-power CPU difference.

Sampled application frames included the adaptive controller, frame pacer,
audio mixer, capture callback, encoder worker and pipeline wait. These are
sampled stack weights, not exclusive CPU times. They do not establish that
adaptive bookkeeping or allocation is the cause. WGC callback/conversion
counts also varied between matched runs (AC: 3,482 CFR / 3,383 adaptive;
battery: 3,103 CFR / 3,256 adaptive), despite identical workload update
counts. Thus the observed higher battery process CPU is associated with the
power condition in these runs, but its cause is unproven; lower CPU frequency,
driver activity, scheduling and capture arrival differences were not
separated. CPU-time differences are not energy measurements.

Raw AC recordings and reports are preserved locally under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5-CPU-Attribution-AC-20261203-020000`;
the ETL is beside that directory with the `.etl` suffix. Neither the AC nor
battery MP4s and ETLs are committed.

## Interpretation limits

This is a single paired pilot. It cannot establish repeatability, energy
savings, battery behavior, or thermal sustainability. The possible adaptive
CPU overhead merits one bounded CPU/allocation attribution pass before any
optimization is selected. Do not infer energy savings from CPU usage, file
size, or frame-count changes.

## M5.0 attribution conclusion and M5.1 handoff

The bounded CPU/allocation attribution pass is complete. Application symbols
resolved, but sampled stacks did not identify a dominant application
bottleneck. The trace included startup, recording, Stop, and teardown;
Windows/Intel driver symbols and per-core frequency/P/E-core placement were not
sufficiently resolved for attribution. Allocation pooling was not implemented,
and the same profiling pair should not be repeated without a new hypothesis.

M5.1 adds a shared read-only power-state observer for AC/DC/UPS/unknown, Windows
Energy Saver, battery availability and percentage, active power scheme, API
failure, and last-valid observation time. Notifications are reconciled at
startup, resume, on changes, and every 60 seconds as fallback. CFR and adaptive
use the same policy while preserving current quality behavior. This is an
architecture change, not a measured CPU or energy optimization. Initial AC-side
recording checks and short transition smokes are now documented; broader
cross-power benchmarking remains pending.

### M5.1 AC-side desktop recordings (2026-12-03)

The later bounded AC/Balanced check passed for both Normal/CFR and opt-in
Power Saver/adaptive using a 14-second, 60-update/s continuous-motion workload
with seven audio/visual markers. Independent VFR/CFR verification passed for
both files; decoded-content A/V maxima were 6.667 ms (CFR) and 33.667 ms
(adaptive, within 40 ms). Writer accounting was complete with zero losses, and
all 840 workload updates were accounted for. This is functional evidence, not
an energy measurement or power-transition test. See
`M5_POWER_AWARE_OPTIMIZATION_PLAN.md` for packet counts, build hashes,
instrumentation results, runner failures, and the remaining user-controlled
AC/battery transition requirement.

The M5.1 hardening adds explicit suspend/resume registration for the
message-only observer, a lock-free generation check on the unchanged controller
loop path, ordered notification/API reconciliation, stale-event accounting,
UPS-specific state retention, and a recording-loop polling fallback if the
observer thread is unavailable. Local Debug and Release suites pass 442/442.
The earlier 13%-battery preflight deferred unplugged testing. Subsequent short
transition smokes observed AC-to-battery in Normal/CFR and battery-to-AC in
adaptive mode. The Normal/CFR workload and media checks passed; the adaptive
workload missed 199 updates and remains partial evidence. See
`M5_POWER_AWARE_OPTIMIZATION_PLAN.md` for exact transition timing and limitations.

## M5.4.2 integrated Quick Sync low-latency comparison (2026-12-04)

**Decision: closed; retain low-latency mode enabled.** The earlier status in
`M5_POWER_AWARE_OPTIMIZATION_PLAN.md` that requested another baseline leg is
superseded. The two final captures below have different build provenance, so
their CPU/file-size differences are descriptive only; the low-latency-off
candidate failed one of 15 decoded A/V marker pairs, which is sufficient to
withhold adoption but does not establish causation. No further comparison is
planned.

The bounded 720p60 CFR comparison used the same H.264 Quick Sync profile
(5 Mbps, loopback-only scheduled markers), continuous-motion workload, AC /
Balanced, and Windows Energy Saver off. The user minimized other apps before
the final captures. The low-latency-on run completed all 1,800 workload updates,
passed packet, boundary and full-decode verification, and matched 15/15 decoded
marker pairs with a 13.333 ms maximum decoded-content A/V offset. It used
AVLowLatencyMode=true, successfully set and read back from the Intel Quick Sync
MFT. Its 30.672 s process interval used 11.984 s CPU; the encoder accepted-to-
output P95 was 8.192 ms. The file was 18,983,826 bytes.

The low-latency-off run also completed all 1,800 workload updates, had no
scheduled deadline misses, passed independent packet/boundary checks and full
decode, and set/read back AVLowLatencyMode=false. However, its decoded marker
pair 5 was 70 ms audio-after-video, exceeding the unchanged 40 ms limit; the
other 14 pairs were within the limit. Its accepted-to-output P95 was 32.768 ms.
The file was 18,876,129 bytes, and process CPU was 11.563 s over 30.641 s.
This is a valid preserved failure, not an accepted comparison result.

During verification, the low-latency-on file exposed one decoded visual marker
flash with a single below-threshold frame followed by a one-frame rebound,
which the previous transition detector counted twice. The verifier now bridges
only an isolated one-frame gap; a focused regression fixture passes, the
recording then verifies 15/15 visual and audio markers, and the 40 ms A/V
criterion is unchanged. Python verifier self-tests pass 28/28.

The two recordings have different embedded source-commit provenance and
executable hashes because the verifier/runner correction was committed between
them. Therefore the small apparent CPU and file-size differences are
descriptive only and do not establish a matched performance gain. The single
70 ms outlier also does not prove that disabling low latency caused the offset.
Given the candidate's A/V acceptance failure and its higher output latency, the
production Quick Sync low-latency setting remains enabled. No energy benefit is
established. Raw MP4s, sidecars and runner reports remain outside Git under
`%LOCALAPPDATA%\Temp\ScreenRecorder-M5-QSV-Integrated-20261204-103530`.
