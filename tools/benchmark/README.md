# Deterministic benchmark runner (M0.3 initial)

`Invoke-Benchmark.ps1` runs the isolated `recording_probe.exe` with a generated
full-display scene, records process CPU/private bytes/working-set samples,
captures an inventory and active power plan, then validates the new MP4 using
explicit codec, resolution, duration, frame-rate and audio expectations. It
writes a per-run JSON result, raw probe stdout/stderr, resource CSV and media
verification report. Repetitions are retained individually and summarized by
median and range; no Windows power or display settings are changed.

Example (use a disposable output folder):

```powershell
.\tools\benchmark\Invoke-Benchmark.ps1 `
  -RecordingProbe .\build\Debug\recording_probe.exe `
  -OutputDirectory .\_diagnostics\benchmarks `
  -Scenario scrolling -DurationSeconds 60 -Repetitions 3 `
  -AudioExpectation required -ExpectedCfr
```

The probe displays generated content full-screen while it records; it does not
record private desktop content. Close or cancel the probe to stop the run. A
nonzero runner exit means at least one run or media assertion failed; inspect
the JSON report for the exact assertion and preserved media path.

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

Initial workload scenarios are static document, blinking caret, scrolling
document, coding-editor appearance and deterministic moving shape. Repeated
flash/tone synchronization markers, fine-text patterns, 30/60 Hz update
calibration, randomized build-order comparison and system-wide ETW collection
remain follow-up M0.3/M0.4 work.

`Compare-Benchmarks.ps1` compares two completed summary files only when scenario,
profile, source tree cleanliness, power plan, AC/battery source and saver state
match. It requires at least three successful runs on each side. It does not
randomize execution order; schedule alternating runs manually when comparing
builds so temperature and background activity do not bias one side.

Before sharing benchmark results, create a separate allowlist-only export:

```powershell
.\tools\benchmark\Export-BenchmarkEvidence.ps1 `
  -SummaryPath .\_diagnostics\benchmarks\summary-scrolling.json `
  -OutputPath .\_diagnostics\benchmarks\public-evidence.json
```

That export contains selected typed fields only. It omits local paths, raw logs,
window titles, endpoint identifiers and the original inventory text. Review the
result before publishing; keep recordings and ETL traces local unless they are
deliberately prepared for sharing.
