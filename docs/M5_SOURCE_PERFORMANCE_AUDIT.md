# M5.0 Source Performance Audit

Status: historical M5.0 source review and measurement plan at reference
checkpoint `706819d` on `feat/m4.2-adaptive-capture`. Subsequent implementation
and investigation decisions supersede its “current path” descriptions; see
`M5_POWER_AWARE_OPTIMIZATION_PLAN.md` and `M5_OPTIMIZATION_CLOSURE.md` for the
consolidated current status. This initial audit itself made no production
implementation, hardware run, or energy claim.

## Scope and confidence labels

- **Source-confirmed:** the operation exists on the cited path. This does not
  establish that it materially limits performance.
- **Measurement-supported:** an existing benchmark reported the behavior, but
  the number may still be exploratory or workload-specific.
- **Hypothesis:** a plausible cost or cause requiring matched measurement.

The audit covers the integrated Windows desktop path. The Linux application,
experimental dirty-region filtering, and experimental probes are not treated as
the production recording path.

## Integration readiness

At the accepted checkpoint the worktree was clean, branch
`feat/m4.2-adaptive-capture` pointed to `706819d`, and local `main` was its
ancestor: 50 commits ahead, zero behind. The branch contained 66 changed files
relative to `main`. This is a source-history check, not a merge recommendation;
the existing M0 follow-up limitations remain open and main must remain unchanged
until separately authorized.

The application still defaults to fixed CFR; adaptive recording is a persisted
opt-in setting (`src/app/app_settings.h:23-31,55-58`). The branch has substantial
Debug and Release test history, but this audit did not rerun tests or validate
the installed application. Previously reported 432/432 local tests belong to
the reviewed checkpoint and are not a fresh run in this audit.

## Current path, by subsystem

### Power policy and capture cadence

- `PowerModeDetector::is_on_ac_power()` calls `GetSystemPowerStatus` and treats
  API failure or unknown AC state as AC (`src/encoder/power_mode.h:21-29`).
- At session start the requested profile is clamped for non-HQ battery use;
  the HQ flag bypasses that clamp (`src/controller/session_controller.cpp:291-305`,
  `src/encoder/power_mode.h:31-70`). The chosen encoder profile is fixed for
  that file.
- During recording, CFR and adaptive loops poll AC state on a 10-second
  schedule and update WGC target cadence on change
  (`src/controller/session_controller.cpp:1669-1671,2336-2357`,
  `src/controller/adaptive_session_loop.cpp:428-429,738-753`). They do not
  observe Windows Energy Saver as a policy input. The session diagnostic path
  records power status for reporting (`session_controller.cpp:1128-1135`),
  which is distinct from a live policy.
- The UI timer refreshes at 500 ms while active and 2 seconds while idle; the
  camera preview power profile refreshes every 5 seconds while that UI path is
  running (`src/app/main.cpp:49-51,735-747`). This is UI/preview activity, not
  evidence of a recording hot-path bottleneck.
- The app's “Power Saver” is adaptive video scheduling, not Windows Energy
  Saver (`app_settings.h:29-31,55-58`). The current policy dimensions are
  therefore only partially represented: app mode, AC/battery, user-selected
  profile, Windows saver state, and active power scheme must not be conflated.

### CPU scheduling and wakeups

- Audio capture registers its capture thread with MMCSS `Audio`
  (`src/audio/audio_engine.cpp:402-408`).
- The CFR encode thread and adaptive controller set
  `THREAD_PRIORITY_ABOVE_NORMAL` (`src/controller/session_controller.cpp:1557-1564`,
  `src/controller/adaptive_session_loop.cpp:67`). No source path in this audit
  applies process-wide EcoQoS or CPU affinity. This means priority is already
  part of the scheduler design; further priority elevation is not a safe
  default optimization.
- Both media loops use the pipeline wake signal and deadline waits rather
  than a per-frame sleep poll (`session_controller.cpp:2399-2415,2493-2516`,
  `adaptive_session_loop.cpp:652-656,771-790`). They also schedule a periodic
  power-state reconciliation. Actual wake frequency and idle wake cost have
  not been measured per thread.
- **Source-confirmed recurring wake:** the 10-second AC poll is an extra
  scheduled reconciliation point. Its likely energy impact is small and
  unmeasured; event notifications can reduce dependence on polling but still
  require reconciliation for missed events.

### WGC and GPU conversion

- The capture engine creates its fixed NV12 surface pool at initialization
  (`src/capture/capture_engine.cpp:292-319`); normal operation acquires a free
  slot and issues `VideoProcessorBlt` for BGRA-to-NV12 conversion
  (`capture_engine.cpp:362-408`). The hot path also creates a shared lease
  wrapper after a successful conversion (`capture_engine.cpp:402`).
- Each admitted WGC frame is checked against software cadence, obtains the
  capture surface, and converts unless the experimental empty-dirty-region skip
  path is explicitly enabled (`capture_engine.cpp:557-632`). Production keeps
  that skip disabled. The prior dirty-region pilot observed no empty regions
  and no conversion saving; dirty filtering is not a current optimization
  result.
- WGC `MinUpdateInterval` is capability-checked and set from requested FPS
  (`capture_engine.cpp:100-129`). This API asks WGC to limit capture cadence;
  it is not evidence that CPU conversion, GPU conversion, or energy use falls
  by the same proportion. Track callbacks and conversions independently.
- The normal Quick Sync hardware path wraps the D3D11 texture in an MF DXGI
  surface buffer (`src/encoder/video_encoder.cpp:1053-1089`). The explicit
  `CopyResource`, staging texture, CPU map, and `MFCreateMemoryBuffer` path is
  the software-encoder fallback (`video_encoder.cpp:1090-1113`), not the normal
  hardware path. Do not diagnose the normal QSV path as incurring that
  readback without evidence that fallback was selected.
- Existing telemetry reports DXGI memory use/budget and surface leases, but
  does not establish per-engine GPU utilization or Intel video-encode
  attribution. Memory pressure and GPU engine activity are separate metrics.

### Adaptive per-sample bookkeeping

- The adaptive controller owns a `std::map` keyed by submission ID
  (`src/controller/adaptive_session_loop.cpp:75-100`). Submission inserts one
  entry, then accepted output lookup and ready/cancel paths find/erase entries
  (`adaptive_session_loop.cpp:169-200,271-292,800-830`). The pending set is
  bounded by the coordinator; tree operations are present, but their cost has
  not been profiled.
- Each accepted capture constructs an `AdaptiveControllerSource` with
  `std::make_shared` (`adaptive_session_loop.cpp:541-567,549-552`). Each encoded
  output constructs an `AdaptiveControllerPayload` with `std::make_shared`
  (`adaptive_session_loop.cpp:271-292,280-284; drain path 809-830,818-821`).
  These are source-confirmed per-capture/per-output heap-backed ownership
  operations. Whether allocator time is material is unmeasured.
- The encoder keeps identity/timestamp metadata and uses async input/output
  queues (`src/encoder/video_encoder.cpp:459-500,545-635`). The MFT event-driven
  worker and bounded queue waits should be profiled for residence, wakeups,
  and capacity waits before changing queue sizes or switching APIs.

### Audio buffers and resampling

- The mixer emits 480-frame, 48 kHz blocks (10 ms). Both `take()` and
  `take_until()` create a fresh `MixedAudioBlock` and assign 960 zeroed float
  samples (`src/audio/audio_mixer.h:142-145,238-261,267-290`). Since the new
  block's vector starts empty, this is a recurring heap allocation plus
  zero-fill on each emitted block. This is a **source-confirmed allocation
  opportunity**, not yet a demonstrated CPU bottleneck.
- The WASAPI loop creates an `AudioPacket`, resizes its PCM vector, then copies
  captured/resampled PCM before queue admission (`src/audio/audio_engine.cpp:420-433,623-637`).
  Capacity reuse across packets is not shown on this path because each packet
  owns a new vector; count allocations and packet sizes before adding pooling.
- For non-passthrough formats, the resampler creates MF input samples/buffers
  and drains output through MF (`src/audio/audio_resampler.h:151-220,276-310,331-377`).
  The passthrough branch appends/copies PCM to the output vector
  (`audio_resampler.h:161-172`). The enabled path and per-packet allocation
  count depend on negotiated device format and must be recorded in the run
  manifest.
- Trace buffers are fixed-size and explicitly opt-in; trace JSON construction
  occurs after pipeline work during teardown (`src/controller/adaptive_session_loop.cpp:88-105,850-927`).
  Keep this diagnostic path out of performance timing runs.

### Encoder, writer, and configuration

- The active encoder uses `ProcessInput`/`ProcessOutput` and its async worker
  when the chosen transform is asynchronous (`src/encoder/video_encoder.cpp:459-635,1213-1237`).
  Source includes process/wait timing and backpressure metrics; use them before
  concluding the MFT itself is the bottleneck.
- Writer timing and accounting are recorded by session diagnostics. Existing
  logs provide queue peaks and encoder backpressure metrics, but not a
  comprehensive allocation profile, per-thread CPU profile, or encode-engine
  utilization.
- The app's persisted fixed-FPS mode remains the default. The encoder profile
  is selected before capture initialization and the live AC transition changes
  capture cadence only (`app_settings.h:29-31`,
  `session_controller.cpp:291-305,2345-2354`). Preserve this separation and
  immutable per-file stream configuration.

## Evidence already available

These results are context, not a new baseline:

| Evidence | What it supports | Limit |
| --- | --- | --- |
| M4.2.7 single-pair static test: adaptive CPU −45.2%, video submissions −89.5%, output size −85.3% | Static-screen adaptive recording can avoid work and produce smaller files in that tested setup | One pair, experimental harnesses differ, not energy data |
| M4.2.7 scrolling pair: CPU essentially flat, output smaller | Adaptive may reduce storage for intermittent changes | Single pair; exact percentages vary across report summaries; use the canonical committed report if quoting |
| M4.2.7 motion pair: adaptive CPU +33.6%, submissions only −2.6% | A possible adaptive overhead under continuous motion deserves a targeted integrated profile | Single exploratory pair; not proof of a production regression or its cause |
| Historical battery CFR: 33-minute 720p30 run, no recorded frame/writer losses | Practical evidence for that 720p30 workload/profile | Not a 720p60 motion test, not matched, and not proof of battery 60 FPS reliability |
| M4.2.9 short timing passes | Tested files met their bounded checks | Do not close the intermittent ~320 ms audio displacement or earlier CFR/battery issues by extrapolation |

No accepted result in this set establishes battery-energy savings, total-system
power, GPU engine utilization, thermal headroom, or repeatable 60 FPS battery
motion reliability.

## Prioritized M5.0 backlog

Priority describes investigation order, not a claim that a defect is proven.

| Rank | Candidate | Evidence and likely impact | Risk | Required next evidence |
| --- | --- | --- | --- | --- |
| 1 | Adaptive per-capture/output object allocation and timing-map overhead | Source-confirmed repeated allocations/map operations; one exploratory continuous-motion pair reported +33.6% CPU | Medium: ownership/identity/drain correctness | Integrated Release per-stage CPU and allocation counts under motion; compare CFR/adaptive matched build |
| 2 | Mixer 10 ms block and WASAPI packet allocation/reuse | Source-confirmed recurring allocations in both modes; affects audio thread and block cadence | Medium-high: audio buffer lifetime/timestamps | Allocation count, audio-thread CPU, packet/block duration and underrun data |
| 3 | BGRA-to-NV12 conversion and capture lease costs | Conversion occurs for usable WGC frames; static pilot had fewer callbacks/conversions but causality not isolated | High: image correctness, cursor/resize/overlay coverage | Matched callback/conversion count and D3D GPU timeline; no dirty-region assumption |
| 4 | Power notifications and capture cadence response | 10-second AC poll and no session Energy Saver policy; observed responsiveness gap up to poll interval | Medium: transition/lifecycle correctness | Snapshot of AC/DC, saver, active scheme; transition tests while preserving stream format |
| 5 | Encoder queue residence, MFT CPU/GPU attribution | Hardware MFT and async waits are observable; no stage attribution proving encoder bottleneck | High: backend and sample identity | Per-thread/ETW profile plus QSV engine attribution, queue and MFT timing |
| 6 | Audio resampler and copy path | Format-dependent MF sample/buffer creation and PCM copies are present | High: A/V and sample-accounting | Negotiated format, passthrough rate, allocation and resampler timing by packet |
| 7 | MMCSS / QoS tuning | Audio uses MMCSS; encode workers use elevated base priority; no EcoQoS/affinity now | High: missed deadlines and fairness | Thread scheduling trace by thread and processor class; controlled narrow QoS experiment |
| 8 | Storage/writer and disk activity | Writer timings exist; no evidence it limits current short trials | Medium | Write latency distributions, queue residence, bytes/flushes, matched media correctness |
| 9 | PGO/LTCG/SIMD and oneVPL/backend alternatives | No measured compiler/backend limit; larger deployment and compatibility costs | High | First identify CPU-bound functions; benchmark same-source Release configurations and feature parity |

### First optimization to prototype

After a baseline profile confirms adaptive bookkeeping is a material fraction
of CPU time, prototype replacing the per-ID tree ledger and per-record heap
wrappers with a bounded reusable slot table/value ownership sized to the
coordinator's existing in-flight limit. Keep unique submission IDs, lifecycle
epochs, exact cancellation, drain behavior, and COM-sample lifetime assertions.
This is the first candidate because it targets the measured exploratory
continuous-motion concern and source-confirmed per-record costs without
changing codec, stream format, capture semantics, or queue capacity. Do not
implement it until allocation and CPU measurements support the change. If the
profile instead shows the audio mixer dominates, prioritize fixed-size/reused
10 ms mixer storage first.

## Minimal benchmark strategy

1. **Instrumentation sanity:** one clean Release run in Normal/CFR and one in
   app Power Saver/adaptive, same 720p60 maximum profile and workload, with
   FFmpeg verification outside the process CPU interval. Record the executable
   SHA-256, commit, settings hash, workload events, power snapshot at both ends,
   and exact process wall/CPU times.
2. **Workload selection:** use the existing static, scrolling, and motion
   scenarios and independent workload controls. First compare one matched pair
   per scenario in a single stable state; repeat only a result that is
   promising, regressing, or noisy. Avoid treating differing WGC arrival counts
   as proof of conversion savings.
3. **Power conditions:** after power snapshot instrumentation is trustworthy,
   add AC, normal battery, and Windows Energy Saver for a representative
   static and continuous-motion scenario. Keep app mode and user quality
   explicit in every record. Capture start/end state; reject runs that changed
   conditions unexpectedly. Do not run the full three-dimensional matrix in
   M5.0.
4. **Low-overhead metrics:** process CPU seconds over only the recording
   process lifetime; private bytes/working set; callback/acquired/conversion/
   submission counts; queues, surface leases, waits, deadlines, file size,
   decode, marker and seek verification.
5. **Separate attribution pass:** only after a metric differs, take a bounded
   ETW/WPR CPU scheduling or GPU engine trace. Heap/allocation tracing and
   detailed diagnostics are intrusive; run them separately and label them as
   attribution, not baseline performance.
6. **Energy and thermals:** use only a validated system-level energy sensor or
   external meter with matched idle/workload controls and steady starting
   conditions. Report sensor, units, interval, accuracy, and unavailable
   channels. Battery percentage is not an energy meter. Thermal evidence must
   identify the sensor and sampling method. Do not claim GPU or energy savings
   from CPU time, frame count, or file size.
7. **Acceptance:** require correct media, complete sample accounting, no
   unclassified losses, and repeated matched measurements before accepting an
   optimization. Preserve the earlier ~320 ms audio displacement, 720p60
   battery-motion failures, long-static keyframe tail, and untested device
   configurations as open issues until directly resolved.

## Official references reviewed

- Microsoft: [Registering for power events](https://learn.microsoft.com/windows/win32/power/registering-for-power-events) and [power-setting GUIDs](https://learn.microsoft.com/windows/win32/power/power-setting-guids), including AC/DC and Battery Saver notifications.
- Microsoft: [SetThreadInformation](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-setthreadinformation) and [Quality of Service](https://learn.microsoft.com/windows/win32/procthread/quality-of-service). EcoQoS is for work that can tolerate efficiency-oriented scheduling; do not apply it broadly to recording deadlines.
- Microsoft: [MMCSS](https://learn.microsoft.com/windows/win32/procthread/multimedia-class-scheduler-service), [WGC MinUpdateInterval](https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval?view=winrt-28000), and [asynchronous MFT processing](https://learn.microsoft.com/windows/win32/medfound/asynchronous-mfts).
- Microsoft: [`/LTCG`](https://learn.microsoft.com/cpp/build/reference/ltcg-link-time-code-generation?view=msvc-180) and [profile-guided optimization](https://learn.microsoft.com/cpp/build/profile-guided-optimizations?view=msvc-180). Evaluate only after locating CPU hot functions.
- Intel: [oneVPL overview and tools](https://www.intel.com/content/www/us/en/developer/articles/technical/overview-of-onevpl-examples-and-tools.html). oneVPL is a viable later comparison path, not a presumed faster replacement for the functioning Media Foundation hardware MFT.
