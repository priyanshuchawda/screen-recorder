# M5 Integrated Continuous-Motion Profile

Status: local profiling harness prepared; no matched desktop recording has
been run. The current power preflight is on battery, so the requested
AC/Balanced comparison is deferred. No production optimization or power
configuration change was made.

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

## Run after AC is connected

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

This is a single paired pilot. It can identify whether the integrated
continuous-motion overhead is present and where the diagnostics point, but it
cannot establish repeatability, energy savings, battery behavior, or thermal
sustainability. Repeat only if the pair is valid and the observed result merits
confirmation. Do not select an optimization until the integrated measurement
identifies a material cost.
