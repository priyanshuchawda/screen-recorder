# Deterministic benchmark runner (M0.3 initial)

`Invoke-Benchmark.ps1` runs the `recording_probe.exe` and a separate
`benchmark_workload.exe` process. The workload process draws only generated
full-display scenes and signals readiness before recording starts; the recorder
signals the workload start after its recording session is active. Workload FPS
is read from the scenario file and is independent of recording FPS. Motion and
scrolling updates use absolute QPC deadlines with a waitable timer; the event
summary reports requested, generated, GDI paint-completed and missed updates.
The runner records recorder and workload CPU/private bytes/working-set samples
separately and in a shared resource-sample CSV,
captures an inventory and active power plan, then validates the new MP4 using
explicit codec, resolution, duration, frame-rate and audio expectations. It
writes a per-run JSON result, raw probe stdout/stderr, resource CSV and media
verification report. Repetitions are retained individually and summarized by
median and range; no Windows power or display settings are changed.

The scripts require PowerShell 7.2 or newer. Each run has a bounded process
timeout; Ctrl+C attempts to terminate the recorder and workload process trees,
then leaves any partial run evidence in its campaign directory.

Example (use a disposable output folder):

```powershell
.\tools\benchmark\Invoke-Benchmark.ps1 `
  -RecordingProbe .\build\Debug\recording_probe.exe `
  -WorkloadExecutable .\build\Debug\benchmark_workload.exe `
  -OutputDirectory .\_diagnostics\benchmarks `
  -Scenario scrolling -DurationSeconds 60 -Repetitions 3 `
  -RunClass official -CampaignId scroll-20261129-A `
  -AudioExpectation required -ExpectedCfr
```

The workload displays synthetic generated content full-screen, but the recorder
captures the selected display; this is not a privacy boundary. Notifications,
other overlays, or content outside the generated window may still appear in the
recording. Use a disposable desktop/session and keep raw recordings local.
Close or cancel the probe to stop the run. A nonzero runner exit means at least
one run or media assertion failed; inspect the JSON report for the exact
assertion and preserved media path.

The runner requires a clean source tree unless `-AllowDirtySource` is supplied.
That override is for engineering smoke tests only; dirty builds must not be
used as official comparison baselines. It hashes the executable and matching
PDB when present. It records the active power scheme and paired hardware
inventory. WPR/ETW, GPU engine utilization, battery energy, thermal sensors and
physical disk latency are not collected by this initial runner.

The M0 branch is based on the pre-M4.1 main branch. Its recordings test the
measurement harness only and must not be treated as the product performance
baseline. Run official baselines only after integrating M0 with M4.1 and using
the same clean Release build, profile, display mode, power scheme, audio setup
and scenario for every repetition.

The initial short M0-only smoke was independently decoded successfully, but
the runner marked it ineligible because this branch does not emit the M4.1
`missed_deadline_slots` counter. The runner intentionally treats that absent
counter as unknown rather than assuming zero; this is an integration blocker,
not evidence of a missed deadline or an official benchmark result.

Initial workload scenarios are static document, dense fine text, blinking caret,
scrolling document, coding-editor appearance and deterministic moving shape.
The workload's GDI paint completions are a presentation proxy, not proof of
physical display scanout. Synthetic flash/tone references and a live
loopback-only marker workload are available; calibration against actual
compositor and WASAPI device-clock timing, randomized build-order comparison
and system-wide ETW collection remain follow-up M0.3/M0.4 work.

### Video-processor frame-rate descriptor A/B probe

The production path remains unchanged and leaves the D3D11 video-processor
input/output rates zero-initialized. The local `recording_probe` build supports
an opt-in experiment: run an otherwise identical short probe with
`SR_PROBE_SET_VIDEO_PROCESSOR_RATE_DESCRIPTOR` unset, then set it to `1`. The
enabled probe supplies its requested FPS to both rational descriptor fields
and logs `frame_rate_descriptor_source` and the selected numerators/denominators.
Compare HRESULTs, conversion counts, decoding, actual timestamps and conversion
latency before deciding whether production behavior should change.

### Video-processor frame-rate descriptor A/B probe

The production path remains unchanged and leaves the D3D11 video-processor
input/output rates zero-initialized. The local `recording_probe` build supports
an opt-in experiment: run an otherwise identical short probe with
`SR_PROBE_SET_VIDEO_PROCESSOR_RATE_DESCRIPTOR` unset, then set it to `1`. The
enabled probe supplies its requested FPS to both rational descriptor fields
and logs `frame_rate_descriptor_source` and the selected numerators/denominators.
Compare HRESULTs, conversion counts, decoding, actual timestamps and conversion
latency before deciding whether production behavior should change.

`Compare-Benchmarks.ps1` compares two official summary files only when scenario,
profile, scenario revision, workload binary, source tree cleanliness, recorder
and inventory provenance, power plan at start/end, AC/battery source, saver
state, Windows build, GPU driver, display mode, audio configuration, capture
mode, encoder configuration and codecs match. It requires at least three
successful runs on each side and rejects mixed executable hashes or missing
numeric measurements. It does not randomize execution order; schedule alternating
runs manually when comparing builds so temperature and background activity do
not bias one side.

Before sharing benchmark results, create a separate allowlist-only export:

```powershell
.\tools\benchmark\Export-BenchmarkEvidence.ps1 `
  -SummaryPath .\_diagnostics\benchmarks\campaign-scrolling-scroll-20261129-A\summary-scrolling-scroll-20261129-A.json `
  -OutputPath .\_diagnostics\benchmarks\public-evidence.json
```

That export contains selected typed fields only. It omits local paths, raw logs,
window titles, endpoint identifiers and the original inventory text. Review the
result before publishing; keep recordings and ETL traces local unless they are
deliberately prepared for sharing.

## Synthetic flash/tone detector calibration

`av_sync.py` detects a bright marker in a configured video ROI and 1 kHz tone
bursts in decoded audio. It retains FFprobe presentation timestamps, reports
signed offsets, missing/extra markers and linear drift, and can generate
reference MP4 files. It requires Python's standard library and FFmpeg/FFprobe.

Run its deterministic checks with:

```powershell
.\tools\benchmark\Test-AVSyncDetector.ps1 `
  -Python (Get-Command python.exe).Source `
  -Ffmpeg (Get-Command ffmpeg.exe).Source `
  -Ffprobe (Get-Command ffprobe.exe).Source
```

Generate and inspect one reference manually:

```powershell
python .\tools\benchmark\av_sync.py generate-reference `
  --output "$env:TEMP\av-sync-reference.mp4" `
  --fps 30 --duration 16 --offset-ms 150 `
  --drift-ms-per-min 120 --output-timestamp-offset 3

python .\tools\benchmark\av_sync.py analyze `
  "$env:TEMP\av-sync-reference.mp4" `
  --roi 16 16 48 48 `
  --report "$env:TEMP\av-sync-analysis.json"
```

The synthetic checks cover zero and signed offsets, known drift, missing and
extra audio markers, 15/30/60 FPS, nonzero stream timestamps and AAC
presentation/priming behavior. The uncertainty estimate covers frame and
analysis-window quantization only. This detector does not measure WGC or WASAPI
source timing, physical display scanout, speaker latency or microphone acoustic
latency. Those require the separate live synchronized workload and hardware
recording campaign. Keep generated references and reports local.

### Live QPC marker workload

The `av-sync` independent workload pairs a white desktop flash with a low-level
1 kHz tone every two seconds. Audio is generated in a separate event-driven,
shared-mode WASAPI render stream. The workload records the endpoint mix format,
IAudioClock position/frequency and QPC timestamp, current buffer padding, and
the estimated QPC time of the tone samples queued for rendering. This is a
clock-correlated estimate of queued digital samples, not proof of physical
speaker presentation. Visual timing currently records QPC at GDI paint
completion, not compositor presentation. Hardware synchronization runs remain
exploratory until visual compositor/capture timing is calibrated against these
WASAPI events. Use the `--audio-mode loopback-only` recording probe option
(exposed as `-AudioMode loopback-only` by the benchmark runner) to avoid
microphone acoustic latency when measuring digital loopback content.
Analyze the resulting MP4 without rebasing its streams:

```powershell
python .\tools\benchmark\av_sync.py analyze `
  .\recording.mp4 --roi 16 16 48 48 `
  --report .\av-sync-analysis.json
```

An `av-sync` benchmark run is invalid if queued tone markers do not match the
expected marker count, the renderer fails, `IAudioClock::GetPosition` reports
any inaccurate timestamps, or the workload misses a marker. The encoded-media
detector result is still exploratory: the visual source is GDI paint completion
and WASAPI timestamps estimate queued output samples. This does not measure
physical display scanout or speaker latency.

### Probe-only scheduler timer experiment

Build the isolated wait comparison utility with
`cmake --build build-m0-m4 --config Release --target scheduler_wait_probe`.
Run it as `scheduler_wait_probe.exe <cv|timer|highres> <15|30|60> <seconds>
<repetition>`. It uses QPC deadlines and emits one JSON result. `highres`
requires `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`; the utility reports an
error instead of silently substituting another timer. Short trials can be too
small for useful `GetThreadTimes` CPU accounting on Windows, so do not infer
zero overhead from a reported zero CPU delta.

The manual `recording_probe` contains a separate opt-in wait path for matched
recording trials. Set `$env:SR_PROBE_HIGH_RES_WAIT='1'` in the parent
PowerShell process before running `Invoke-Benchmark.ps1`, then remove it after
the campaign. It waits on a one-shot high-resolution timer and the existing
pipeline notification event. This option is compiled only into the local
recording probe; it does not affect the desktop application or change its
production scheduler. Keep such runs exploratory until clean provenance and
matched reliability, quality, and resource comparisons are established.
