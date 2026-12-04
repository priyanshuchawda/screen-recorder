# M4.2 Adaptive Capture: Feasibility and Design

Status: **M4.2.5 lifecycle corrections and the opt-in experimental pause/resume path are implemented locally. One clean Release AC pause/resume recording passed strict media verification; the queued-capture race itself was not observed in that run. M4.2.6 short-file compatibility and marker-bearing pause/resume checks pass for the tested files. Long-static adaptive keyframe spacing remains unverified. M4.2.7 static, scrolling, and continuous-motion single-pair pilots are complete on clean Release commit `f29c16f`; results are exploratory. Static showed lower CPU and file size, scrolling showed fewer samples and a smaller file but nearly flat CPU, and continuous motion showed little sample/file reduction with higher CPU in one valid pair. No energy benefit is established. M4.2.8 is integrated locally into the desktop SessionController behind a persisted opt-in setting; CFR remains the default. Follow-up corrections distinguish controller-retained and pacer-owned opening frames, suppress audio deadlines while opening admission is blocked, and report adaptive drain outcomes accurately. Local Debug/Release CTest passes 419/419 each at commit `e633741`. A clean Release desktop smoke on AC/Balanced completed pause/resume and stop-while-paused adaptive sessions plus a short CFR control; all three media files passed their applicable independent packet/decode checks. Desktop marker-ID verification is limited by missing structured QPC-origin metadata, and adaptive WGC surface lease high-water reached 18/18. Longer reliability, other audio/camera combinations, and power-mode behavior remain unvalidated.**

The fixed-FPS recording path remains the default and production behavior. The local-only `vfr_feasibility_probe` target is excluded from normal builds and exercises explicit sample timing through the installed Intel Quick Sync encoder and the project's Media Foundation Sink Writer.

## Findings

The static benchmark opportunity is real: in an earlier 120-second static 360p15 recording, Windows Graphics Capture supplied only 1–3 new images while the fixed-rate path encoded about 1,800 frames. That is evidence of redundant submissions, not evidence that omitting them will produce a proportional CPU, GPU, or energy reduction.

The 12-second feasibility workload uses a 1280x720 NV12 texture, a nominal 60 FPS / 5 Mbps H.264 profile, long unchanged-color intervals, and two one-second sections with content changes every 100 ms. It feeds continuous 10 ms silent PCM blocks to check audio packet continuity while video samples are sparse. It is a synthetic GPU texture workload; it does not use WGC or represent a measured screen recording.

| Maximum refresh interval during static content | Video samples | Video packet durations observed | Video end | AAC packets | Full decode and 5 seek checks |
| ---: | ---: | --- | ---: | ---: | --- |
| 250 ms | 60 | 250 ms, 100 ms | 12.000 s | 563, continuous | Pass |
| 500 ms | 40 | 500 ms, 100 ms | 12.000 s | 563, continuous | Pass |
| 1,000 ms | 30 | 1,000 ms, 100 ms | 12.000 s | 563, continuous | Pass |
| 2,000 ms | 26 | 2,000 ms, 1,000 ms, 100 ms | 12.000 s | 563, continuous | Pass |

All four intervals passed in both Debug and Release on the local system. Each run used the Intel Quick Sync Video H.264 Encoder MFT, CLSID `{4BE8D3C0-0515-4A37-AD55-E4BAE19AF471}`, with NV12 input and asynchronous transform operation. The Release manifests identify `Intel(R) Iris(R) Xe Graphics` as the D3D11 adapter. The AC/Balanced state was observed for the Release reruns; the earlier Debug runs were exploratory and their power state was not retained in the probe JSON. All evidence is synthetic and local; no raw MP4, CSV, or ETL is committed.

Probe manifests record base commit `03027e20f88074ce94c59893dd6ea978651b1532` and `build_tree_state=dirty`: the measurements were taken from the uncommitted M4.2.0 working tree. The results are useful experimental evidence, but are not clean-commit provenance.

The first 250 ms attempt was rejected by the writer queue's existing bounded stream-span limit because the harness fed the complete timeline faster than the writer could drain. The probe was changed to apply backpressure to its feeder before queue span, packet count, or allocation limits were reached. The original failed output is retained locally. This harness correction does not change production queue limits.

### What the encoder and muxer actually did

Input presentation timestamps were preserved by the asynchronous Quick Sync transform in all recorded rows. However, its raw output sample duration was nominal 60 FPS (166,666 100 ns units) even when the input duration was 250 ms, 500 ms, 1 s, or 2 s. The experimental encoder therefore matches each output to its accepted input metadata and restores the explicit input duration before handing the sample to the Sink Writer. FFprobe then observed the intended variable packet durations and a continuous 12.000-second H.264 track. The AAC track was continuous and reported 12.010646 seconds, reflecting AAC packetization/padding; this is not a video duration error.

This demonstrates that **this application's timestamp/duration handling plus this Intel MFT and Sink Writer combination** can produce decodable MP4 with the tested sparse timestamps. The independent verifier also decoded all video frames and checked average luma at five known points: the initial static image, two rapid changes, and two later scene changes; all checks passed in each successful Debug and Release file. It does not demonstrate that Quick Sync itself preserves variable durations, that every MFT/OS/player does so, or that long-duration playback, arbitrary seeking, B-frame reordering, or physical audio/video latency is correct. The probe's five seeks are short FFmpeg decode checks, not a broad player compatibility survey.

Across the 312 successful input/output rows (four refresh configurations in Debug and Release), the recorded MFT output PTS and final mux-sample PTS matched input PTS exactly; raw MFT output duration remained 166,666 100 ns units. The MP4 packet durations matched the requested static refresh intervals and 100 ms rapid-update interval. FFmpeg reported 0.000 seconds video start/end error and successfully decoded all frames for every completed case.

## Source audit

| Area | Current fixed-FPS dependency and relevant code |
| --- | --- |
| Scheduling | `src/sync/frame_pacer.h`, `FixedFramePacer`; `src/controller/session_controller.cpp`, encode loop. Every due CFR slot emits a sample, reusing the retained texture when no new capture is available. |
| Capture cadence and conversion | `src/capture/capture_engine.cpp`, `CaptureEngineImpl::apply_min_update_interval` and frame-arrival conversion. WGC `MinUpdateInterval` is already queried/applied when the runtime exposes it; unsupported or failed application falls back to software cadence. BGRA-to-NV12 conversion is GPU-backed. |
| Encoder input/output timing | `src/encoder/video_encoder.cpp`, `VideoEncoder::encode_frame`, `async_worker_loop`, `stamp_output_sample`, and flush/drain; `src/encoder/video_encoder.h`, `DeferredInput` and asynchronous metadata. Input and output durations are currently derived from nominal FPS and asynchronous output metadata must remain paired with each accepted input. |
| Audio advancement | `src/audio/audio_mixer.h`, `AudioTimelineMixer`; `src/controller/session_controller.cpp`, audio mixing loop. Audio blocks are currently advanced from the last paced video timestamp with a reorder margin. Sparse video must not starve audio or make audio cadence depend on visual changes. |
| Muxing and interleaving | `src/storage/mux_writer.cpp`, `MuxWriter::enqueue_sample` and worker `WriteSample`; `src/storage/async_media_writer.h`. The writer reads sample timestamps/durations, uses nominal FPS only as a missing-duration fallback, and enforces bounded queue span/count/allocation. |
| Pause, stop, keyframes | `src/controller/session_controller.cpp` pause/resume, stop and final drain paths; `src/encoder/video_encoder.cpp` keyframe request and encoder drain. Adaptive mode must preserve a common pause-aware media timeline, a final sample duration, bounded draining, and keyframe intervals expressed in media time rather than merely counting submitted samples. |
| Verification | `tools/benchmark/` and current CFR verification are intentionally strict. VFR needs a separate verifier that understands variable durations and intentionally omitted unchanged frames. |

## Platform/API implications

- Media Foundation sample timestamps and durations describe presentation time and sample extent. A transform can buffer or alter samples, so downstream timestamps must be inspected rather than inferred from the input contract. See [Time Stamps and Durations](https://learn.microsoft.com/windows/win32/medfound/time-stamps-and-durations).
- `IMFSinkWriter::WriteSample` may block under its default throttling behavior. Sparse video must still be interleaved with independently progressing audio, within the existing bounded queues. See [IMFSinkWriter::WriteSample](https://learn.microsoft.com/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-writesample).
- WGC provides `MinUpdateInterval` on supported runtimes and has dirty-region APIs in newer contracts. The current runtime check for `MinUpdateInterval` is already present. Dirty-region mode and returned regions must be feature-detected and measured on the actual OS/GPU; reducing capture/conversion work is distinct from reducing encoder submissions. See [GraphicsCaptureSession.MinUpdateInterval](https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval), [GraphicsCaptureSession.DirtyRegionMode](https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.dirtyregionmode), and [Direct3D11CaptureFrame.DirtyRegions](https://learn.microsoft.com/uwp/api/windows.graphics.capture.direct3d11captureframe.dirtyregions).
- The Windows H.264 remux documentation describes a path that can derive duration from the declared frame rate. That is a reason to validate the exact transform chain and muxer combination, not to assume all Media Foundation paths preserve a caller-supplied duration. See [Use H.264/AVC remux](https://learn.microsoft.com/windows/win32/medfound/how-to-use-h-264-avc-remux-).
- Do not add CPU readback or full-frame CPU hashing as a default change-detection mechanism. First evaluate WGC dirty regions and capture cadence. Any GPU comparison should be benchmarked for cost and correctness on the target adapter.

## Proposed adaptive architecture

Keep the current fixed-FPS mode unchanged and introduce an explicit opt-in policy interface. A policy decides when a visual sample is required; a timing layer owns its normalized PTS and duration. Do not make `FixedFramePacer` silently skip deadlines or weaken its strict CFR accounting.

1. **Capture/change signal:** submit a changed image promptly after a WGC frame arrives. Coalesce obsolete queued captures as today, but never discard the opening frame or conceal a required visual update. Prefer WGC-reported dirty information where available; retain a bounded software fallback.
2. **Static heartbeat:** while content is unchanged, submit a refresh/keyframe-support sample no later than a configured maximum interval. Evaluate 250, 500, 1,000, and 2,000 ms as policy settings; these probe values are not selected product defaults.
3. **Explicit timing owner:** assign monotonically increasing media PTS and duration to every admitted video sample. A sample's end is bounded by the next visual sample, pause boundary, common stop cutoff, or maximum-refresh deadline. Carry that duration through async encoder metadata and restore it on the matching encoded output if the MFT emits only nominal duration. Reject timestamp regressions and account for every input/output pairing.
4. **Independent audio clock:** advance audio from the pause-aware session clock and source timestamps, not from video sample count. Keep a bounded reorder window, use bounded silence generation only for defined gaps, and preserve continuous AAC timestamps while video is static.
5. **Bounded queue/interleave:** preserve writer and encoder memory limits. Interleave audio and sparse video by normalized PTS; do not solve stalls by increasing queue sizes. Record changed samples, heartbeat samples, intentionally coalesced captures, true capture losses, MFT failures, and writer losses separately.
6. **Lifecycle/fallback:** select fixed or adaptive policy before recording starts. On pause, close the current video duration at the pause boundary and exclude paused time. On resume, request an immediate sample and keyframe. On stop, apply one shared cutoff and give the last video sample a finite, explicit duration; bound final catch-up and drain. If adaptive timing fails after recording begins, preserve and classify the partial recording; do not switch timing modes inside the same file.
7. **Keyframes and media semantics:** configure/test IDR cadence against elapsed media time and scene changes. Validate initial keyframe, long static intervals, rapid changes, seeking, and post-resume recovery.

## Separate VFR verifier and acceptance gates

Keep the current CFR verifier strict. Add an opt-in VFR verifier that checks:

- monotonic PTS; positive explicit durations; no unexplained gaps/overlaps; track end agrees with the selected common stop cutoff within one container timebase unit;
- audio continuity and duration independently of video sample cadence;
- changed frames are represented promptly, heartbeat intervals remain within policy, and deliberately coalesced captures are distinguishable from missed required updates;
- encoder accepted/output accounting, writer accepted/written/discarded/failed accounting, bounded queues, final drain, and full decode;
- FFprobe packet timestamps/durations, FFmpeg full decode, seek/decode around long static intervals and scene changes, and playback checks on representative Windows players before production enablement;
- pause/resume, stop while paused, early stop, long static, rapid motion, display mode change, and recovery/fallback scenarios.

Before enabling adaptive mode beyond experimental opt-in, require repeatable clean Release runs with zero unexplained sample loss, no duration regression at pause/stop, independently verified A/V continuity, and matched fixed/adaptive measurements of recorder CPU, working set, encoder submissions, GPU activity where measurable, queue peaks, output size, startup/shutdown, and power/energy where a trustworthy meter exists. Report quality and resource results separately; do not infer energy savings from fewer encoded frames alone.

## Reproduction

From the repository root on a Windows x64 machine with the Windows SDK, Media Foundation, FFmpeg/FFprobe, and an available supported hardware H.264 MFT:

```powershell
cmake -S . -B build-m42-vfr -G "Visual Studio 18 2026" -A x64
cmake --build build-m42-vfr --config Release --target vfr_feasibility_probe --parallel

$out = Join-Path $env:USERPROFILE 'Videos\Recordings\m0-local-evidence\m4.2-vfr-feasibility'
New-Item -ItemType Directory -Force $out | Out-Null
foreach ($ms in 250, 500, 1000, 2000) {
    $mp4 = Join-Path $out "vfr-$ms`ms.mp4"
    .\build-m42-vfr\Release\vfr_feasibility_probe.exe --refresh-ms $ms $mp4
    if ($LASTEXITCODE -ne 0) { throw "Probe failed at $ms ms" }
    .\tools\experimental\verify_vfr_feasibility.ps1 -MediaPath $mp4
    if ($LASTEXITCODE -ne 0) { throw "VFR verification failed at $ms ms" }
}
```

The probe writes a per-sample CSV and a JSON summary beside each MP4. Keep these artifacts outside the repository; the JSON includes local media paths. The probe target is excluded from default builds and is not installed with `ScreenRecorder`.

The M4.2.2 coordinator probe is also an excluded local target:

```powershell
cmake --build build-m42-vfr --config Release --target adaptive_live_coordinator_probe --parallel 1
$mp4 = Join-Path $out 'adaptive-live-500ms.mp4'
.\build-m42-vfr\Release\adaptive_live_coordinator_probe.exe --heartbeat-ms 500 $mp4
if ($LASTEXITCODE -ne 0) { throw 'Adaptive coordinator probe failed' }
ffmpeg -v error -i $mp4 -f null NUL
ffprobe -v error -count_packets -show_entries stream=codec_name,codec_type,nb_read_packets -of json $mp4
```

Repeat with `--heartbeat-ms 1000` and a different output filename. This probe
uses synthetic textures and silent PCM, requires a working hardware H.264 MFT,
and is not a benchmark or production recording path.

## M4.2 phase status

| Phase | Status |
| --- | --- |
| M4.2.0 source/API audit and Quick Sync/MP4 feasibility | Complete for one local Intel Quick Sync + Sink Writer + FFmpeg configuration, with limitations above |
| M4.2.1 adaptive scheduler policy | Implemented as an isolated, deterministic policy; not connected to production |
| M4.2.2 bounded sample coordinator and live timing probe | Implemented and exercised in short synthetic hardware trials; now used by the desktop's opt-in experimental adaptive path |
| M4.2.3 independent audio progression and WGC/loopback experiment | First six-second WGC/loopback run passed packet, marker-count, boundary, and decode checks; single-run evidence only |
| M4.2.4 WGC change/dirty-region research | Runtime capability confirmed; no conversion savings demonstrated; optimization deferred to M5 |
| M4.2.5 lifecycle and fallback correctness | Clean Release AC pause/resume passed strict cutoff and accounting; queued-capture discard counter was zero, so the specific race was not forced; same-controller desktop lifecycle remains separate |
| M4.2.6 player/seek compatibility | FFmpeg/FFprobe and VLC checks pass on saved short files; marker-bearing pause/resume passes; browser/WMP coverage and long-static adaptive keyframe spacing remain unverified |
| M4.2.7 matched resource/energy comparison | Static, scrolling, and continuous-motion single-pair pilots completed on AC/Balanced; exploratory and harness-limited; no energy measurement |
| M4.2.8 production integration | Integrated behind opt-in; controller lifecycle corrections in progress; desktop hardware validation pending |

## M4.2.5/6 validation, keyframe audit, and M4.2.7 benchmark preparation (2026-12-02)

### Keyframe policy audit

`src/encoder/video_encoder.cpp` configures `CODECAPI_AVEncMPVGOPSize` to the
nominal `fps` value (`fps` is 60 in the adaptive probe); the nearby comment
describes this as about one second at the nominal frame rate. This property is
a maximum distance measured in pictures, not elapsed media time. Therefore,
sparse adaptive submissions can make a frame-count GOP span longer in media
time: with one submitted sample every 500 ms, 60 pictures could span about 30
seconds; with one every 1 second, about 60 seconds. These are conditional
calculations, not observed Quick Sync GOP intervals. The MFT may insert earlier
keyframes (for example, on scene changes), and its actual response to the
configured maximum must be measured from encoded output.

The encoder also exposes `VideoEncoder::request_keyframe()`. In the asynchronous
worker it applies `CODECAPI_AVEncVideoForceKeyFrame` before `ProcessInput` for
the next accepted input; the synchronous path has the corresponding request.
The saved short pause/resume file contains a keyframe at 5.1507 s, consistent
with a keyframe at the resume boundary. That is evidence for the tested resume
request, not proof that the MFT always honors requests or that periodic
keyframes remain bounded during long static intervals. The API is a next-input
request and resets after that input. Microsoft describes `AVEncMPVGOPSize` as
the maximum number of pictures between GOP headers and `AVEncVideoForceKeyFrame`
as applying to the next MFT input frame. See [AVEncMPVGOPSize](https://learn.microsoft.com/windows/win32/codecapi/avencmpvgopsize-property), [AVEncVideoForceKeyFrame](https://learn.microsoft.com/en-us/windows/win32/medfound/codecapi-avencvideoforcekeyframe), and the [H.264 Video Encoder properties](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder).

No encoder policy was changed: the present evidence does not establish a
compatibility or seek failure, and the existing media consists only of short
clips. Before production integration, measure actual encoded keyframe PTS over
a long static interval at the selected adaptive heartbeat, after a scene
change, and after resume. If long gaps are confirmed, evaluate a media-time
keyframe request policy using elapsed media time, and verify the requested
frame's encoded clean-point/keyframe status. Keep the existing frame-count GOP
setting as a maximum/fallback; do not infer effective cadence from configuration
alone.

### Clean Release pause/resume recording on AC

The post-fix Release probe from clean commit `ccc124480326eb78e642ad73b82a1624ffdc84ce`
ran at 1280x720, 60 FPS maximum, 5 Mbps, and a 500 ms heartbeat with dirty-region
filtering disabled. Windows reported AC online at start and end; Balanced was
active at preflight. The probe completed normally and requires the hardware MFT
path.

| Check | Result |
| --- | ---: |
| Requested pause / pause wall duration | 2,500 ms / 400 ms |
| Observed pause duration excluded from media | 401.162 ms |
| Video / AAC packets | 58 / 270 |
| Encoder accepted inputs / outputs | 58 / 58 |
| Writer samples enqueued / written | 634 / 634 |
| Capture drops / writer losses / unresolved coordinator samples | 0 / 0 / 0 |
| WGC surfaces leased at peak | 2 of 18 |
| Video end / common stop cutoff | 5.766284 s / 5.7662808 s |
| FFmpeg full decode and timestamp warnings | Passed / none |

The first verifier pass marked the recording invalid because it compared
post-resume source QPC references against media time without removing the
observed paused interval. The verifier now maps source events through the
pause-aware media clock: it subtracts the exact observed 401.162 ms for events
after resume and excludes events generated during a pause. This is a
verification correction; recorder timestamps and media were not changed. The
verifier self-test passes 18/18, and all four previously saved adaptive MP4s
plus this new file pass its strict checks.

All three expected visual/audio marker IDs were decoded before and after
resume. Absolute audio-minus-video offsets were 6.067, 7.350, and 7.517 ms
(median 7.350 ms, p95 7.517 ms, maximum 7.517 ms), within the existing 40 ms
content-alignment threshold. Decoded loopback tones were about 37.9–39.0 ms
later than IAudioClock estimated-render references; this source-reference
offset is reported separately from decoded A/V alignment and does not establish
physical speaker/display latency. The visual reference remains GDI paint
completion, not compositor presentation. The
`queued_captures_discarded_during_pause` counter was zero, so this run validates
ordinary early pause/resume but did not recreate the exact queued-WGC-frame
race. The deterministic regression remains direct evidence for that
interleaving.

### Existing long battery CFR recording audit

The local `ScreenRec_2026-12-01_22-16-18.mp4` and its diagnostic log were
analyzed without modifying or copying the recording into Git. This was a
production CFR recording, not an adaptive run or matched benchmark. It used
clean Release commit `ccc124480326eb78e642ad73b82a1624ffdc84ce`, Intel Iris Xe /
Quick Sync H.264, high-quality 1280x720 at 30 FPS and 5 Mbps, capturing a
1920x1080 source with microphone and loopback audio enabled. The log records
battery power with Battery Saver off (47% at start, 25% at the last resource
sample); it does not establish the power plan during that run.

| Measurement | Observed result |
| --- | ---: |
| Wall/session duration | About 1,996 s (33 min 16 s) |
| MP4 duration / size / average bitrate | 1,995.968 s / 1,294,752,243 bytes / 5.189 Mbps |
| H.264 video / AAC audio packets | 59,879 / 93,561 |
| Captured frames / encoded outputs | 39,040 / 59,879 |
| Capture cadence near end | About 19.6 FPS |
| Scheduled frame drops / capture drops / writer losses | 0 / 0 / 0 |
| Encoder offered / accepted / output | 59,879 / 59,879 / 59,879 |
| Encoder backpressure attempts | 0 |
| Normalized recorder CPU, 398 samples | Mean 3.144%; p50 3.125%; p95 3.646%; max 4.245% |
| Private memory | Mean 190.1 MiB; p95 196 MiB; max 198 MiB |
| Working set | Mean 198.5 MiB; p95 203 MiB; max 206 MiB |
| System memory load / minimum available memory | Max 74%; 4,135 MiB |
| GPU conversion submission latency | Mean about 0.774 ms; sampled p95 upper bucket 2.048 ms; max 17.417 ms |
| Writer queue high-water mark | 4 packets; about 1.26 MB allocated |
| Full FFmpeg decode | Passed; no warnings |

FFprobe found 1,996 keyframes from 0 through 1,995 seconds, with median, p95,
and maximum spacing of one second. This confirms the observed CFR keyframe
cadence for this profile. It does not answer how the same frame-count GOP
setting behaves with sparse adaptive submissions. The roughly 21,000 repeated
CFR slots are consistent with 30 FPS output exceeding the measured WGC capture
cadence; they are not frame losses. Battery percentage change is not an energy
measurement. This single battery 30 FPS recording does not resolve the separate
60 FPS battery-motion failures, and it is not directly comparable with earlier
controlled workloads.

### M4.2.7 matched resource benchmark plan

No matched resource benchmark was run in this preparation pass. The existing
fixed/adaptive results are not a matched resource comparison and do not establish
CPU, GPU, or energy savings. The next campaign should use clean Release binaries
built from the same committed source and workload executable, verified by
SHA-256 and embedded provenance. Keep adaptive mode in the experimental probe.

The CFR benchmark runner supports static, scrolling, coding, motion, and A/V-sync
scenarios. The adaptive WGC probe still launches its own six-second A/V-sync
workload with a fixed 60 FPS maximum. Before the resource campaign, add only the
probe parameters needed to select the same frozen scenario, update cadence,
duration, and audio stimulus as its CFR pair; hash the workload executable and
scenario configuration. Do not compare the 30 FPS production battery file above
with a differently configured adaptive run.

Use a common 1280x720, 60 FPS maximum, 5 Mbps H.264 profile, the same audio
configuration and the same deterministic workload timing for each fixed/adaptive
pair. Use the current 500 ms adaptive heartbeat as the initial declared
configuration; do not tune it during the comparison. Run three categories:

| Category | Workload definition | Content verification |
| --- | --- | --- |
| Static | Unchanging synthetic desktop after opening frame | Opening image, heartbeat cadence, and no unexpected visual changes |
| Intermittent | Deterministic document/code scrolling with recorded update schedule | Each scheduled change appears within the declared capture/encode latency bound |
| Continuous motion | Deterministic independent motion workload with fixed update cadence | Decoded motion markers and expected source-update coverage |

For each category, collect three paired fixed/adaptive repetitions under one
power state and power plan, alternating pair order to reduce order bias. Before
and after each run record AC/battery state, charge, plan, display refresh rate,
thermal state if available, executable hashes, workload hash/configuration,
and actual negotiated encoder profile. Use identical durations and audio
stimulus per pair. Include idle and workload-only controls for each workload;
keep their activity intervals synchronized to the recording interval. Preserve
every failed run and classify provenance or harness failures separately from
recording failures.

Report per-run and aggregate CPU time and normalized process CPU, private bytes
and working-set peaks/time series, WGC callbacks, GPU conversions, encoder
submissions, intentional adaptive coalescing, capture losses, queue high-water
marks, controller wake counts, output size, startup/shutdown time, and full media
verification. Keep instrumented diagnostic runs separate from uninstrumented
resource runs. Verify audio continuity and the same visual-change acceptance
criteria for both modes; compare quality and resource results separately.

Only report GPU activity or energy/power when the local sensor/tool has been
checked for availability, units, sampling cadence, and repeatability. A missing
or unreliable counter is marked unavailable; battery-percentage change, fewer
encoded frames, and process CPU alone are not energy measurements. Do not
change system power settings automatically. The 2026-12-02 pause/resume run was
performed with AC online and Balanced active. The matched resource campaign
remains pending; it should start only after the scenario-matched harness path
and telemetry availability are checked.

## M4.2.1 policy implementation and live-ordering constraint

`src/sync/adaptive_frame_pacer.h` contains a pure policy class. It leaves
`FixedFramePacer` and the production recording path unchanged. The policy owns
the active sample timing record (frame identity, source PTS, scheduled PTS,
optional finalized duration, sample kind, and lifecycle epoch); callers own
textures, encoder samples, clocks, and writer queues.

The policy preserves the opening image, schedules changes no faster than its
configured maximum FPS, emits a bounded static heartbeat, coalesces deferred
changes to the newest capture, and emits at most one sample per call after a
late wake. It rejects duplicate/regressing source timestamps and reports missed
refresh intervals. `pause()` and `stop()` cancel unresolved opening/change
captures at the supplied boundary and return explicit cancellation counts;
they never extend the timeline to wait for a legal frame slot. A zero-duration
active submission at the exact cutoff is separately counted for discard.
`resume()` requires the exact finalized pause boundary, starts a new lifecycle
epoch and excludes paused wall time. Source capture identity is distinct from a
monotonically allocated submission ID, so heartbeat/resume submissions that
reuse a texture remain independently traceable. Fractional frame periods carry
their division remainder across admitted intervals. When encoder capacity is
unavailable, `next_deadline_pts(false)` returns no timer deadline, leaving the
caller to wait for a capacity event instead of polling an expired deadline.
A capture delivered late can retain its monotonic source PTS and be deferred to
the next legal output time. This remains a policy prototype, not a complete
live frame/encoder owner.

### Duration ownership decision

Before the live probe below, the preferred experiment—encode each visual
change promptly, retain its compressed output until the next visual boundary,
then set its final duration—had not been demonstrated safe with the live
writer. The bounded writer orders samples by PTS among packets currently
queued, but has no watermark for video whose duration is unresolved. A
deterministic queue test reproduces the resulting arrival ordering. The batch
feasibility probe could not expose this because it prebuilt and globally
sorted the complete audio/video event list before enqueueing it.

The live test below shows the writer can pass audio whose PTS is later than an
unresolved first video PTS in the tested bounded interval; global cross-stream
PTS ordering is therefore not required for this configuration. A production
design still needs explicit limits for audio lead, retained samples and sample
ownership, plus encoder-output identity handling. The short experiment does
not establish how the writer behaves under larger skew or sustained pressure.
Compressed-output retention is the provisional M4.2 strategy selected for
further integration, not a production decision. Holding one raw GPU frame
remains a fallback candidate if integration exposes a compressed-output
ownership or timing limitation; its texture-lease lifetime and capture-pool
pressure still need measurement.

### Short live interleave probe

`tools/experimental/vfr_live_interleave_probe.cpp` is an excluded local target
for short 2-second tests at 1280x720@60. It uses two synthetic NV12 scenes and
continuous 10 ms timestamped silent PCM. It compares holding one raw GPU
surface until a 500 or 1,000 ms boundary against encoding immediately and
holding the compressed output until that boundary. At the boundary it records
how many audio samples the actual Sink Writer completed before the first
video submission, the last audio PTS, sample/surface bytes, encode-to-output
latency, queue peaks, writer latency, loss and finalization. The test passes
only if it observes at least two completed audio samples followed by a video
sample with a strictly earlier PTS. This is a bounded-skew empirical check; it
does not assume that all cross-stream reversals are invalid or that a pass
proves behavior for arbitrarily large skew. Run it in an externally timed
process so a blocked synchronous Sink Writer can be terminated safely.

The probe produces synthetic silence rather than loopback audio, does not use
WGC, and is not a production scheduler or energy benchmark. The current clean
Release hardware results and independent media verification are recorded
below.

### Local validation

- 31 `AdaptiveFramePacer` deterministic tests pass in Debug. They cover opening
  frames, static and change cadence, 15/30/60 Hz arrivals, irregular timing,
  coalescing, encoder unavailability, late delivery, pause/resume, stop,
  overflow, and a simulated 24-hour static interval without catch-up bursts.
- `BoundedMediaQueueTest.CannotOrderAgainstVideoThatHasNotBeenSubmittedYet`
  captures the unresolved live interleaving constraint; it does not claim a
  production defect or hardware writer failure.
- The initial duplicate generated test definitions were removed after the
  first expanded build caught them. The final focused Debug scheduler suite
  passed.
- On 2026-12-01, the complete Visual Studio Debug and Release builds succeeded,
  including `ScreenRecorder.exe`, and CTest passed **355/355 in Debug** and
  **355/355 in Release**. These include the 31 adaptive policy tests.
- Release build emitted existing MSVC C4324 padding warnings in
  `src/utils/bounded_queue.h`; no build errors occurred.
- No M4.2 production code, fixed-FPS behavior, installed application, or
  shortcut was changed. The live feasibility probe is not an energy
  measurement.

### M4.2.2 bounded interleave feasibility baseline — 2026-12-01

Four short Release runs used the clean binary built from commit
`1edb2add40c07806509a36ca62711962a39f71a7` (SHA-256
`F3165D7FDE5DB76B174446942288A55B7D5D925A2E7D53F8ED93277BA059B3BE`). The
worktree was clean. Windows reported AC connected, 37% battery, and the
Balanced power plan. Each run used the Intel Quick Sync H.264 Encoder MFT
(`{4BE8D3C0-0515-4A37-AD55-E4BAE19AF471}`) associated with Intel Iris Xe.

| Retention strategy | Heartbeat | PCM samples written before first video | Last prior PCM PTS | Peak writer queue | Max WriteSample | Writer losses | MP4 decode |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Raw NV12 surface | 500 ms | 56 | 550 ms | 3 packets / 5,760 B | 3.611 ms | 0 | Pass |
| Compressed output | 500 ms | 52 | 510 ms | 3 packets / 5,760 B | 0.680 ms | 0 | Pass |
| Raw NV12 surface | 1,000 ms | 103 | 1,020 ms | 3 packets / 5,760 B | 1.392 ms | 0 | Pass |
| Compressed output | 1,000 ms | 101 | 1,000 ms | 2 packets / 3,840 B | 0.720 ms | 0 | Pass |

All four runs observed strict cross-stream PTS reversal: audio samples with
PTS later than the first video sample at PTS 0 were successfully written
before that video sample. Each run submitted 200 PCM samples to the Sink
Writer and wrote 2 H.264 samples; the probe did not count encoded AAC packets.
The encoder drained, the writer finalized, and each file decoded without FFmpeg errors.
FFprobe reported 2.000 seconds of video and 2.005313 seconds of audio/container
duration. The first compressed sample was 290 bytes; the single retained raw
NV12 surface was 1,382,400 bytes. The output MP4s were approximately 51 KB.

This is direct evidence that this Sink Writer configuration accepts the
observed bounded cross-stream PTS reversal and continuous audio while video
duration is unresolved. It rejects the earlier assumption that the writer
must be globally PTS-ordered. It does **not** prove arbitrary skew is safe or
remove the need for a bounded policy: the probe covers two video samples, up
to roughly one second of audio lead, one encoder/MFT/MP4 configuration, and
synthetic silent PCM. It does not model real WGC texture leases, actual loopback
audio, adverse writer throttling, long-running memory bounds, or encoder output
reordering.

The user has selected compressed-output retention as the provisional
architecture. The baseline probe supports feasibility and smaller retained
sample bytes in this synthetic case, but does not provide a matched
memory/energy comparison or production ownership proof. A bounded coordinator
and deterministic ownership tests are now implemented; the integrated live
probe results and remaining gaps are recorded below.

The four MP4s, `.live.json` manifests, stdout/stderr, and hashes are stored
outside the repository at
`C:\Users\Admin\Videos\Recordings\m4.2-live-local-evidence\2026-12-01`;
raw evidence is not committed.

- `ffmpeg -v error -i <file> -f null NUL` returned exit code 0 for all four
  files. FFprobe confirmed H.264/AAC streams and the durations above.
- No application source changed after commit `1edb2ad` for these four baseline
  runs. No hosted CI/CD, installed-app modification, or shortcut modification
  was performed.

### M4.2.2 bounded coordinator and integrated live probe — 2026-12-01

Commit `20667e6143ce002c68bece2fbff3d11738d68034` adds
`AdaptiveSampleCoordinator`, consolidates synchronous encoder PTS/duration
metadata into one record, and adds an excluded local hardware probe. Production
adaptive recording remains disabled and fixed-FPS behavior is unchanged.

The coordinator joins each unique submission ID and lifecycle epoch with its
source capture ID, PTS, optional finalized duration, encoded sample owner and
payload-byte accounting. It accepts either output-before-duration or
duration-before-output, but releases only the earliest video sample once both
events are present. Unknown, duplicate, stale-epoch and PTS-mismatched output
are explicit errors. Pending sample count, retained payload bytes, unresolved
age and audio lead are bounded; a timeout is reported without silently
discarding the pending sample. Audio progression remains independent of the
video cadence, with pre-opening audio bounded from common media PTS zero.
Ownership transfers when a ready sample is handed to the writer, and the
coordinator's retained-byte count is released at that transfer. These are
component-level bounds; they are not a measurement of all allocations held
internally by the MFT, D3D driver or Sink Writer.

The integrated probe uses one clean Release executable from the commit above,
the Intel Quick Sync H.264 Encoder MFT on the Intel Iris Xe adapter, 1280x720
NV12 input at a requested 60 FPS / 5 Mbps, dynamic synthetic luma changes at
about 1.2 and 2.6 seconds, and a continuous four-second, timestamped silent
PCM stream submitted in 10 ms blocks. The machine was on the Balanced plan at
48% battery and discharging immediately before the trials; a later status
check showed 44%. These are short exploratory battery trials, not AC reference
or energy measurements, and the percentage change is not an energy estimate.

| Configured heartbeat | Video samples | Change samples | Heartbeats | Max observed video duration | PCM submitted/written | AAC packets in MP4 | Peak retained compressed payload | Max writer call | Losses | Decode |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 500 ms | 9 | 2 | 6 | 516 ms | 400 / 400 | 188 | 1,122 B | 2.254 ms | 0 | Pass |
| 1,000 ms | 6 | 2 | 3 | 1,010 ms | 400 / 400 | 188 | 1,122 B | 0.387 ms | 0 | Pass |

Both trials reported the clean commit and Release configuration in their local
manifests. All 15 encoded video outputs arrived before their duration was
finalized in this event sequence; the reverse ordering is covered by the
deterministic coordinator tests, not by these two hardware trials. No output
identity errors occurred. The coordinator pending high-water mark was one,
retained compressed payload high-water was 1,122 bytes, unresolved age peaked
at 516 / 1,010 ms, audio lead peaked at 514 / 1,008 ms, and Sink Writer queue
high-water was three packets. Encoder drain, writer finalization, contiguous
video timing and all 400 PCM sample submissions passed in both trials.

The realized heartbeat/sample intervals slightly exceeded the configured
periods by up to 16 ms and 10 ms respectively. These values are observed
scheduling behavior, not a hard maximum-latency guarantee. The probe reports a
nominal 60 FPS encoder profile while the MP4 correctly contains sparse
timestamps: FFprobe counted 9 H.264 packets over 4.000 seconds at 500 ms and 6
over 4.000 seconds at 1,000 ms. FFmpeg decoded both complete files with exit
code 0. FFmpeg `signalstats` showed the intended decoded luma transitions
(YAVG 64 to 192 and back to 64) at the two dynamic changes. FFprobe counted
188 AAC packets in each resulting MP4. This AAC packet count comes from
parsing the encoded file; it is separate from the 400 PCM sample calls
submitted to and written by the Sink Writer. The probe manifest intentionally
leaves its AAC packet field null because the application does not observe
encoded AAC packets directly.

These results demonstrate short live compressed-output retention and bounded
audio/video interleaving for this synthetic workload and encoder/writer setup.
They do not establish real WGC surface-pool release, real loopback audio,
repeated-run reliability, long-duration behavior, seeking/playback compatibility
across players, resource savings or energy savings. Single trials per interval
are insufficient to compare writer latency. Keep adaptive mode experimental.

The two MP4 files, manifests, console output, FFmpeg decode output, and decoded
frame signal statistics remain local at
`C:\Users\Admin\Videos\Recordings\m4.2-live-local-evidence\2026-12-01`;
none are committed. The local full Debug and Release CTest suites passed
369/369 each for that earlier source revision. The two excluded experimental probes
also built successfully in Release. Hosted CI/CD was not run; main, the
installed recorder and its shortcut were not changed.

## M4.2.3 independent audio and WGC probe (local implementation)

`src/audio/adaptive_audio_progression.h` maps the shared pause-aware session
clock to audio independently of the video heartbeat. It subtracts the existing
30 ms WASAPI reorder margin and caps the watermark at the coordinator's bounded
audio-lead horizon. `AudioTimelineMixer::take_until(watermark, admission_limit)`
checks the full 10 ms PCM block end before consuming source packets or advancing
the mixer. A short pre-origin audio reserve trims a packet crossing the common
video origin and rejects excessive startup backlog rather than silently
discarding an unbounded queue. Deterministic tests cover no-origin behavior,
independent progression through static video, both bounds, pause/resume, and
stop cutoffs.

`tools/experimental/adaptive_recording_probe.cpp` is a separate excluded
executable. It launches the independent full-screen AV-sync workload, starts
the existing WGC `CaptureEngine` and loopback `AudioEngine`, and feeds captured
NV12 surfaces through the actual asynchronous Quick Sync `VideoEncoder`,
`AudioTimelineMixer`, `AdaptiveFramePacer`, `AdaptiveSampleCoordinator`, and
`MuxWriter`. Each WGC frame is conservatively treated as a content update;
dirty-region change detection is not used. A 500 ms heartbeat is selected for
this first trial. The probe carries scheduler submission IDs explicitly through
the encoder and rejects unknown or timestamp-mismatched outputs. It measures
the encoder buffer allocation capacity (not just compressed payload length)
against the retained-memory bound, and separately retains the active image, a
deferred opening image, and the latest coalesced content change. It samples
actual NV12 pool capacity and availability to report peak leased surfaces. The
probe also reports exact cancelled capture/submission IDs, stream end PTS,
capture/audio drops, silence, sample counts, writer queue peaks, and reconciled
writer accounting. The normal desktop app and fixed-FPS controller path are
not linked to this opt-in probe mode.

Rebuild and run locally from an interactive Windows session:

```powershell
cmake --build build-m42-vfr-vs18 --config Release --target adaptive_recording_probe --parallel 1
$out = Join-Path $env:USERPROFILE 'Videos\Recordings\m4.2-live-local-evidence\adaptive-recording'
New-Item -ItemType Directory -Force $out | Out-Null
$mp4 = Join-Path $out 'wgc-loopback-500ms.mp4'
.\tools\experimental\Run-AdaptiveRecordingProbe.ps1 `
  -ProbePath .\build-m42-vfr-vs18\Release\adaptive_recording_probe.exe -OutputPath $mp4
python .\tools\experimental\verify_adaptive_recording.py $mp4 --max-fps 60 `
  --max-heartbeat-ms 500 --max-av-offset-ms 40 --diagnostics "$mp4.diagnostics.json" `
  --workload-events "$mp4.workload.log"
```

To inspect WGC metadata without changing capture output, pass
`-ReportDirtyRegions` to `Run-AdaptiveRecordingProbe.ps1`. The local-only
`-SkipEmptyDirtyRegions` option additionally enables the experimental filter:
it skips an NV12 surface acquisition and `VideoProcessorBlt` only when the
frame exposes valid empty metadata in `ReportOnly` mode. The opening image is
always converted. Invalid, unavailable, failed or differently-modeled metadata
falls back to full conversion. Nonempty metadata is treated as a full-frame
update; no partial-frame reconstruction is attempted. A pending change remains
set across cadence-rejected captures and is cleared only after a complete
conversion. Cursor position, visibility and shape changes force conversion, as
do resize/recreation and the 500 ms conversion heartbeat. This remains an
experimental assumption until the matched hardware comparison validates the
actual runtime behavior and decoded marker preservation.

The probe's `<mp4>.diagnostics.json` is written directly by the native process
using a temporary file and atomic rename; it does not depend on stdout capture.
It records build identity, power status at start/end, timestamps, negotiated
profile, WGC callback/frame/conversion counts, dirty-region support and region
statistics, capture and audio drops, surface-pool samples, encoder/MFT queue and
latency summaries, adaptive cancellations, mixer accounting, writer totals and
queue peaks, and finalization state. `dirty_area_sum_coverage_ratio_capped` is
the sum of reported rectangle areas divided by total frame area and capped at
1; overlapping rectangles can therefore overstate true union coverage. The
probe records callback arrival separately from successful WGC frame acquisition
and full BGRA-to-NV12 conversion.

The verifier pairs each decoded flash/tone with the unique expected marker ID,
using paint-completion QPC for video reference and estimated output QPC for
audio. Missing/duplicate source IDs, missing or ambiguous decoded markers,
extra transitions, workload-reported missed markers, and reference frequency
mismatches fail verification. Both QPC tick and absolute QPC-100ns forms are
converted to media seconds before filtering against the stop boundary. The
default decoded-content A/V acceptance gate is a maximum absolute marker offset
of 40 ms (`--max-av-offset-ms`); this is an engineering pilot threshold and
does not claim physical screen/speaker synchronization. The marker association
window (250 ms by default) is used only to recover marker identity from content;
it does not relax the A/V alignment gate.

The installed Windows SDK 10.0.26100.0 projects `GraphicsCaptureSession.DirtyRegionMode`,
`Direct3D11CaptureFrame.DirtyRegions`, and the frame's `DirtyRegionMode`; the
runtime API is separately detected with `ApiInformation`. Microsoft Learn lists
`ReportOnly` and `ReportAndRender` values but does not document enough semantics
on those property pages to justify partial rendering. This experiment uses only
`ReportOnly`, checks the mode reported by each frame, and keeps full-image
conversion for every reported change. `ReportAndRender` and dirty-rectangle
reconstruction remain out of scope.

Deterministic local tests cover unsupported/unavailable/failed/mismatched
metadata, empty/nonempty/invalid regions, opening-image preservation, resize
fallback, accumulated changes, cursor changes, heartbeat refresh, marker-ID
matching, ambiguity/missing detections, QPC unit normalization and the A/V
threshold. The recorded prior MP4 was rechecked with the corrected verifier: its
three marker IDs match, maximum decoded-content offset is 16.833 ms, and packet
integrity/full decoding still pass. No new hardware recording has been made for
this revision yet.

The adaptive verifier is separate from the strict CFR verifier. Pass the
configured maximum FPS explicitly; it does not infer tolerance from FFprobe's
nominal VFR rate. It rejects packet interval gaps and overlaps using at most two
stream time-base ticks for timestamp serialization, bounds video sample duration
against the configured heartbeat plus one configured-FPS frame quantum, reports
negative AAC priming separately (at most one AAC access unit), and compares both
media ends to the recorded common stop cutoff. The audio end may trail by at most
the mixer block (10 ms), or extend by one AAC access unit of encoder padding;
this does not excuse a missing full AAC packet. With diagnostics and the workload
event log it decodes the marker ROI and audio, correlates visual flashes to the
workload's GDI paint-completion QPC (not compositor presentation) and loopback
tones to IAudioClock-estimated output times, and reports missing/extra markers,
offsets and tolerance. It makes no physical display/speaker latency claim. Run
the deterministic fixtures:

```powershell
python .\tools\experimental\verify_adaptive_recording.py --self-test
```

The verifier's 8/8 unit fixtures cover packet gaps/overlaps, a missing AAC
packet, premature end, AAC priming and visual/audio tone detection. A separate
six-second FFmpeg-generated AV reference file also passed end-to-end: three
known visual flashes and three 1 kHz audio pulses decoded and matched at 1, 3,
and 5 seconds with zero injected offset. This validates the detector plumbing,
not WGC or WASAPI hardware timing.

The probe preserves the first terminal failure reason and writes a compact
`<mp4>.diagnostics.txt` sidecar containing the QPC anchor, common media origin,
recorded stop cutoff, mode, build provenance and outcome. The external PowerShell
runner applies a 60-second process-tree timeout and preserves stdout/stderr for
blocked or failed trials. Do not reuse an output name: retain each MP4, sidecar,
workload log and verifier JSON as one local trial bundle.

The common stop cutoff is captured before signaling or stopping capture/audio
producers, so teardown latency cannot extend either stream. Audio block-end
admission is compared to the coordinator horizon separately from the 30 ms
WASAPI reorder margin used to schedule the audio watermark. Encoder capacity is
check-or-registered before either the video-deadline or audio-deadline wait.
Drain routes every output, writes all samples whose output and duration are
ready, and only then checks for unresolved coordinator entries; remaining
entries are explicitly cancelled by identity and make the probe fail.

The probe records for the workload's six-second run, keeps the MP4 and
workload/diagnostic output local, and requires WGC permission, a loopback
endpoint, the hardware H.264 MFT, and FFmpeg/FFprobe for independent media
verification. A prior revision was not run when the machine reported 22%
battery. That historical deferral does not describe the current candidate;
record each trial's freshly observed AC/battery state and active power plan.

Local validation for the preceding implementation: the excluded adaptive recording
probe built in Debug and Release; full local CTest passed **377/377 in Debug**
and **377/377 in Release**. The focused adaptive/audio subset passed **53/53**
in Debug. Compilation emitted the existing MSVC `C4324` padding warnings for
cache-line-aligned bounded queues; no build errors occurred. These are software
validation results only; the actual WGC/loopback MP4 and source-timestamp checks
remain pending.

For the M4.2.3 pre-hardware correction revision, the adaptive probe and full
solution built locally in Debug and Release. CTest passed **382/382 in Debug**
and **382/382 in Release**; the separate adaptive verifier fixture checks passed
**3/3**. No WGC/loopback recording was run for this revision. These software
checks do not establish real surface-pool behavior, live audio continuity, or
MP4 correctness; hardware integration remains pending.

### First actual WGC + loopback recording (2026-12-01)

One six-second trial used the clean Release probe built from commit
`63da143b19dd23e2ae994c5676aeac7c72f57d58`, AC connected, Balanced plan,
Battery Saver off, and 49% battery. The system had 5.13 GiB available physical
memory and 7.32 GiB free on C: at preflight. Configuration was 1280x720,
maximum 60 FPS, 5 Mbps, 500 ms heartbeat, independent AV-sync workload, actual
WGC, WASAPI loopback, Intel Quick Sync H.264 and the bounded sample coordinator.
The probe reported `outcome=complete`, `failure=none`, and clean build provenance.

The independent verifier passed full decode and packet/boundary checks. FFprobe
found 60 video packets and 285 encoded AAC packets. Video PTS covered
0.000000–6.060433 s against a recorded stop cutoff of 6.0604293 s; audio packet
PTS covered 0.000000–6.080000 s. The +19.567 ms audio tail is within the
single-AAC-access-unit padding bound. No video/audio packet gaps or overlaps
were found. The longest video sample was 133.617 ms, below the configured
500 ms heartbeat plus one 60 FPS frame. Complete FFmpeg decode passed.

All three expected decoded visual markers and all three expected decoded audio
markers were detected, with no missing or extra markers. Decoded audio-minus-
video offsets were −0.083, +6.750 and +16.833 ms (median absolute 6.750 ms,
p95 and maximum 16.833 ms). Separately, captured visual transitions followed
the workload's GDI paint-completion reference by +27.469 to +29.791 ms, and
decoded tones followed the IAudioClock-estimated render-output reference by
+35.170 to +45.172 ms. Those source-reference offsets reflect workload,
endpoint and detector uncertainty; they are not evidence of equal physical
speaker/display latency. This result supports close encoded-content alignment
for the three marker pairs, not a general synchronization or reliability claim.

The raw MP4, probe sidecar, workload events, captured stdout/stderr and verifier
JSON remain local in `%USERPROFILE%\Videos\Recordings\m4.2-live-local-evidence\2026-12-01`.
The redirected native stdout file is empty, so the probe's exact WGC capture
count, internal PCM block count, queue high-water marks and per-stage counters
were not preserved for this trial. The `outcome=complete` status means the
probe's internal no-loss, encoder input/output reconciliation and writer
accounting assertions passed, but those exact values should not be inferred.
Do not repeat this short trial solely to obtain those counters; ensure the
probe writes them to its sidecar before the next planned hardware recording.

### M4.2.4 short dirty-region hardware probes (2026-12-01)

Two six-second exploratory trials used the Release probe from clean commit
`5063b8e4b1294c11cba108d8409fd3fc626ed74b` (SHA-256
`821CA00C1EF8770F9F422391981E68BF56E4311CE6CC3FF138057BB4866B63DF`). Both
used 1280x720/60 FPS, 5 Mbps, a 500 ms heartbeat, the independent AV-sync
workload, WASAPI loopback and Intel Quick Sync. The active plan was Balanced,
but AC was disconnected: the first trial started/ended at 44%, and the second
at 42%. These are exploratory battery results, not an official power-matched
comparison. Raw MP4s and structured sidecars remain local in
`m4.2-live-local-evidence/2026-12-01/`.

| Trial | Probe result | WGC callbacks / converted | Dirty metadata | Empty / nonempty | Skipped conversions | Written video/audio | Independent verification |
| --- | --- | ---: | --- | ---: | ---: | ---: | --- |
| ReportOnly, no skip | Failed final drain: `unresolved_coordinator_samples_after_drain` | 62 / 62 | Supported and applied; all 62 available | 0 / 62; reported area coverage 100% | 0 | 61 / 608 | Full decode passed. The prior verifier passed with its frame-sized stop tolerance; M4.2.5 recheck fails strict cutoff by +2.6027 ms. AV marker max 23.383 ms |
| ReportOnly + skip empty | Probe complete | 60 / 60 | Supported and applied; all 60 available | 0 / 60; reported area coverage 100% | 0 | 60 / 609 | Full decode passed; strict verifier fails at 80.067 ms maximum decoded AV offset (40 ms threshold) |

Neither trial exercised the empty-region skip branch: this changing marker
workload produced nonempty, full-frame dirty metadata on every acquired frame.
The trial pair therefore demonstrates no reduction in conversion work and
cannot establish a GPU or energy benefit. The first MP4's video ended at
6.082983 s against a recorded cutoff of 6.0803803 s; submission 62 was
cancelled during failed final drain. Its final sidecar reports zero pending
coordinator entries after that cancellation. The second MP4 ended at its
6.0902283 s cutoff with no cancellation. Both had zero capture drops and writer
losses, and a peak of two leased NV12 surfaces. Preserve both results and do
not widen verifier thresholds.

Runtime checks confirmed the WGC dirty-region properties were available and
`ReportOnly` was applied on this Windows build. The implementation continues
to convert complete frames for nonempty, invalid, unavailable or ambiguous
metadata; partial rendering remains unimplemented. Keep filtering opt-in and
the production CFR path unchanged.

### M4.2.5 lifecycle and timestamp review (2026-12-01)

Reprocessed both saved MP4s with FFprobe packet data and the stricter verifier.
All 61 video + 285 AAC packets in the ReportOnly file and all 60 video + 286 AAC
packets in the skip-empty file have strictly increasing PTS and DTS in demux
order. Thus no stream packet DTS regression was found. The two earlier FFmpeg
warnings came from the decode-only null output using its default frame-sync
mode; running the same full decode with `-fps_mode vfr` produces no warnings.
The verifier now uses VFR output mode, captures all FFmpeg warnings separately
from decode exit status, and independently checks per-stream PTS/DTS order.

The stricter cutoff check allows only two stream timebase ticks. It reclassifies
the ReportOnly file as invalid: video ends at 6.082983 s versus cutoff
6.0803803 s (+2.6027 ms). The old sidecar establishes 62 encoder inputs and
outputs, 61 written video samples, and cancellation of submission 62 after
drain; it does not contain `pacer.stop()` status or the final source PTS, so the
exact return status cannot be reconstructed. The data are consistent with a
capture timestamp admitted slightly ahead of the controller clock and a
resulting invalid stop boundary, but that cause is not proven for this saved
run. The skip-empty file ends at its cutoff. Its only failed verifier gate is
decoded-content AV alignment: marker 2 has video at 3.049933 s and audio at
3.130000 s (+80.067 ms); markers 1 and 3 differ by about 10 ms. Packet ordering
and VFR-mode decoding pass. Available evidence does not isolate whether the
single-marker offset came from workload/render timing, capture, audio timeline,
or detector behavior.

The experimental pacer now holds source captures whose mapped PTS is ahead of
the current shared clock and schedules them only once the clock reaches that
PTS. This keeps a future capture from prematurely closing the previous sample.
The probe now checks and records the `pacer.stop()` status, last capture/source
and controller-clock PTS, last scheduled PTS, and coordinator pending count
before cancellation as well as after it. Invalid stop status is preserved as
the first failure. Deterministic tests cover future capture scheduling and stop
before a future capture; the verifier fixtures cover demux-order PTS/DTS
regression and stop overrun beyond container precision. These code changes have
not yet been validated in a new hardware recording.

Local validation: adaptive probe and unit tests build in Debug and Release;
full CTest passes **393/393 in Debug** and **393/393 in Release**. Verifier
self-tests pass **17/17**. Existing MSVC C4324 alignment-padding warnings remain.
The next hardware check should be one short clean Release trial on AC/Balanced,
with dirty-region filtering disabled; do not repeat the dirty-region A/B yet.
The final preflight found AC disconnected at 28% battery on Balanced, so no
additional recording was run; hardware validation of the lifecycle correction
remains pending an AC session.

### M4.2.5 future-capture heartbeat and experimental pause/resume path

The pacer now considers the earlier of a pending content-change deadline and
the active image's heartbeat deadline. If a deferred compositor capture is
timestamped in the future, a due heartbeat uses the last admitted capture and
leaves the future change and its retained texture eligible for later admission.
The probe's opening-origin handling now represents a session clock that is
still before the WGC-derived origin as unavailable; it retains the opening
surface and waits until the shared clock reaches the origin rather than
clamping a negative relative time to zero. Deterministic tests cover the future
heartbeat, later content change, future opening, and ahead-of-origin clock.

The experimental probe accepts `--pause-after-ms=<media-ms>` and
`--pause-duration-ms=<wall-ms>` to exercise its existing pause-aware shared
clock. At pause, it closes the current video sample and audio watermark at one
media cutoff, drains available pre-pause encoder outputs, and rejects capture
and audio packets timestamped during the pause through the existing
`SyncManager` mapping. On resume it advances the coordinator epoch while
preserving old pending outputs, starts the next video sample at the same media
boundary using the retained active image, requests a keyframe, and resumes
audio at that boundary. Resume waits on the encoder capacity notification
before admitting its keyframe; a zero-duration submission cancelled exactly
at pause is reported as a failure. `--stop-while-paused` exercises the paused stop path;
this intentionally produces a cancelled/incomplete probe outcome, not a
successful full recording. Pause parameters are constrained to the six-second
workload window. The sidecar records requested and observed QPC pause timing,
media cutoff, and whether the shared clock remained paused at exit.

This path has now been exercised with actual WGC, WASAPI loopback, Quick Sync,
and the MP4 writer on AC/Balanced, with dirty-region filtering disabled. The
six-second normal adaptive recording from the prior clean build passed the
independent verifier. The first pause/resume attempt was rejected by the probe
argument parser because it capped pause start at 5 seconds even though the
documented workload window allowed later values. Its preserved empty stdout/
stderr and flag artifacts remain in the local evidence folder. The parser now
allows any positive pause start before the six-second workload boundary, while
still requiring pause start plus duration to fit in that window.

A six-second pause/resume hardware trial requested pause at 5,150 ms for 400
ms. The pause was observed for 401.4848 ms; the common media cutoff excluded
the paused wall time. It wrote and accounted for 64/64 encoder outputs and
video samples plus 565 audio samples, with no capture drops, missed refresh
deadlines, writer losses, pending coordinator entries, or timestamp gaps and
overlaps. The pool peaked at 2 of 18 leased surfaces and retained allocation
peak was 1,250,000 bytes. The independent verifier passed full decode, strict
per-stream PTS/DTS ordering, stop-boundary checks, no FFmpeg timestamp warnings,
and all three marker matches. Decoded-content A/V error had 3.4 ms median and
6.75 ms maximum (40 ms threshold). One of three audio markers fell outside the
separate IAudioClock source-reference tolerance; the decoded content pair
remained within acceptance. This run used the parser correction before its
commit, so its sidecar records a dirty tree and is exploratory rather than
clean-provenance evidence.

The first stop-while-paused hardware attempt finalized a partial file but was
misclassified as `workload_timeout`; diagnostics showed the workload process
still active when its exit code was sampled, before the later shutdown wait.
That artifact is preserved. A repeat on AC/Balanced produced the same valid
partial-media behavior, with 88/88 encoder outputs and video samples, 515 audio
samples, zero writer losses or unresolved coordinator entries, successful
writer finalization, and workload exit code 0. The VFR verifier passed full
decode, per-stream PTS/DTS order, cutoff checks, no gaps or overlaps, no FFmpeg
timestamp warnings, and 3 marker pairs with 17.067 ms maximum decoded-content
A/V offset. Its older sidecar reports `failed` with the intentional-stop reason.
The follow-up outcome model now distinguishes `stopped_successfully` from
`complete` and `failed`; focused tests ensure a subsequent real pipeline failure
still takes precedence. The saved hardware run predates that classification
change, so clean hardware confirmation of the new outcome label remains open.

A clean-build trial with pause at 2,500 ms exposed a separate race: a WGC frame
already queued when pause began was passed to the paused pacer, producing
`capture_schedule`. It was not an encoder, writer, queue-capacity, or media
finalization failure; the partial MP4 decoded and its stream timestamps and
markers passed the VFR verifier, but the probe correctly remained failed. The
probe now discards and counts any capture-queue item drained while pause is
active, and skips normal pacer/audio advancement until resume. This correction
is committed, but AC went offline before the post-fix early-pause hardware
confirmation. The failed clean-build MP4 and sidecar are preserved.

Local validation after the outcome and queued-capture corrections: the Debug
and Release `unit_tests` and `adaptive_recording_probe` targets built; full
CTest passed **399/399 in Debug** and **399/399 in Release**. MSVC emitted the
existing C4324 alignment-padding warnings in `bounded_queue.h`. The main desktop
adaptive path remains disabled. No hosted CI, deployment, installed-app
change, or shortcut change was performed. MP4, sidecar, and workload evidence
remain in the local external evidence folder.

## M4.2.6 saved-file playback and seeking checks

The existing short adaptive files were reused; no additional recording was
made for these checks. FFprobe reports H.264 video and AAC audio, both starting
at zero. The complete normal file is about 6.08 s, the pause/resume file about
5.65 s, and the stopped-while-paused file about 5.16 s. The deliberately failed
2.5 s early-pause trial also finalized to a decodable partial MP4. The strict
adaptive verifier passed all four files for full decode, packet boundaries,
stream ordering, stop cutoff, and marker checks; the early-pause file's media
validity does not change its failed probe outcome (`capture_schedule`).

Fifteen targeted FFmpeg seek-and-decode operations returned a frame: four on
the normal file, five around the pause/resume file including 5.2 s and 5.5 s,
four on the paused-stop file, and three on the early-pause partial. VLC 3.0.24
was available and its dummy-interface play-and-exit smoke returned exit code 0
on the normal, pause/resume, and paused-stop files. This confirms the VLC
decoder path exited cleanly; it was not a visual GUI review. Windows Media
Player was not found on the machine. Chrome is installed, but the local
headless-DOM smoke returned no DOM output, so browser playback is unverified.

The normal 6.07 s clip has one keyframe at 0 s. The pause/resume clip has
keyframes at 0 and 5.1507 s, the latter at the resume boundary; the paused-stop
clip has keyframes at 0 and 4.533 s. These short samples prove initial keyframe
availability and resume keyframe emission in the tested file, not bounded
keyframe spacing over long static intervals or editor compatibility. GOP policy
was not changed. Clean post-fix pause/resume with audio/visual markers after
resume is still pending an AC session; the previous 5.15 s pause trial did not
place markers after resume.

## M4.2.7 matched resource pilot harness (prepared; hardware runs pending)

The adaptive recording probe now accepts explicit `--scenario`,
`--duration-seconds`, `--workload-fps`, `--max-fps`, `--bitrate-bps`,
`--audio-mode`, `--continuous-pcm`, and `--heartbeat-ms` settings. Its initial
pilot audio mode is deliberately limited to loopback-only; microphone and
two-source adaptive runs are not claimed to be matched yet. The probe records
the selected settings in its diagnostic sidecar and starts the existing
independent benchmark workload with the same scenario, update cadence and
duration. `--validate-only` parses and prints a run configuration without
starting capture, audio, encoder or writer components.

`Invoke-Benchmark.ps1` accepts `-ContinuousPcm` for CFR runs. This sends the
same controlled low-level PCM workload to the independent synthetic workload
for CFR and adaptive recordings; the same `loopback-only` capture setting is
used on the recorder. The switch defaults off so existing benchmark behavior
is unchanged. The CFR manifest records whether controlled PCM was enabled.

`Invoke-AdaptiveRecordingSample.ps1` samples adaptive-probe CPU time, private
bytes, working set and its child workload process once per second. Its CPU
window begins at probe launch and ends immediately at process exit; final
`TotalProcessorTime` is read at that boundary, before FFmpeg/FFprobe or Python
verification starts. The manifest keeps process wall/CPU time separate from
workload active duration and labels startup/teardown partitioning unavailable.
Sampling errors and missing samples invalidate the measurement rather than
being silently ignored. The adaptive verifier receives the sidecar's common
stop cutoff through `--stop-cutoff-seconds`; this cutoff check does not require
AV marker analysis. Probe build commit/tree/configuration and actual run
configuration must match the requested clean Release executable. Start/end AC,
Battery Saver and power-plan snapshots are recorded, and a boundary change
makes the run ineligible. Workload update counts, misses and elapsed duration
are checked in both modes. Decoded scene-change count remains diagnostic only.
CPU normalization is calculated by the shared `BenchmarkMetrics.psm1` helper and covered with a 18 s / 60 s / 12-processor fixture (2.5%). The same helper rejects invalid intervals and boundary power changes; the existing campaign comparison tests continue to cover provenance eligibility. Keyframe gaps and the final unkeyed tail are reported separately. Wakeup
accounting is explicitly marked non-comparable until both runners use an
equivalent definition. The runner never changes Windows power settings.

`Invoke-AdaptiveBenchmarkControl.ps1` supplies equal-duration idle and
workload-only controls. The latter uses the same frozen workload executable,
scenario cadence and optional continuous PCM, without starting a recorder.
It records workload CPU/memory, system CPU and available-memory samples. Its
workload-only CPU total is sampled from the process at exit, normalized to the
same process wall interval, and reconciled with the workload's requested,
generated and missed update counters. Missing system resource samples or a
power-condition change invalidate the control. All samplers use absolute
one-second deadlines, subtract query time from the wait, and skip overdue slots
instead of accumulating query latency. Both recording and control
outputs are required to live outside the Git worktree.
The harnesses are experimental; configuration parsing or plan-only output is
not a performance result.

The pilot plan used three single-run paired cases, all 1280x720,
maximum 60 FPS, 5 Mbps H.264 Quick Sync, 60 seconds, 500 ms adaptive heartbeat,
loopback-only capture, controlled continuous PCM, AC/Balanced, and dirty-region
filtering off:

The initial static idle-control attempt on 2026-12-02 is preserved locally but
ineligible: it sampled only 41 times over 61.16 seconds (1.36–1.48 second sample
intervals), below the 80% completeness gate. AC and Balanced remained matched;
no workload-only or recording cases were started from that attempt. The sampler
was corrected to use absolute one-second deadlines before retrying this group.

| Workload | Scenario cadence | Expected workload class |
| --- | ---: | --- |
| Static desktop | 0 periodic updates/s | Unchanged image after opening paint |
| Document scrolling | 30 updates/s | Intermittent repeated scroll motion |
| Continuous motion | 60 updates/s | Regular full-motion changes |

For each case, collect an equal-duration idle control, a workload-only control,
one CFR run via `Invoke-Benchmark.ps1 -SmokeTest -Repetitions 1 -ExpectedCfr`,
and one adaptive run via `Invoke-AdaptiveRecordingSample.ps1`. Add the CFR
runner's `-RequireAcBalanced` switch to enforce its own no-mutation AC/Balanced
preflight. Use identical
scenario JSON revision, update cadence, dimensions, target FPS, bitrate, audio
capture, continuous PCM, workload binary hash, power plan, and build commit for
the paired recording runs. The existing CFR runner records workload-process
CPU alongside recorder CPU; the separate workload-only control supplies the
no-recorder workload baseline.

At initial harness preparation the machine was on battery (71% indicated), so
no pilot or control recording was started at that time. The plan called for
one paired repetition per scenario; execution results and the preserved
motion workload-miss attempt are documented below. Compare CPU seconds, normalized
CPU, private memory, working set, capture/conversion and encoder counts,
repeated-frame counters where available, queues, wakeups, output bytes, decoded
scene changes, audio continuity, keyframe intervals, and strict media
verification. The control and recording manifests preserve power state and
binary hashes. Battery percentage is not an energy measurement; energy claims
require matched reliable telemetry.

Example commands after a clean Release build and clean commit (repeat per row
above, using the scenario's listed update cadence):

```powershell
$repo = 'C:\Users\Admin\Videos\Recordings\screen-recorder-m4.2'
$evidence = 'C:\Users\Admin\Videos\Recordings\m4.2-pilot'
$probe = Join-Path $repo 'build-m42-vfr-vs18\Release\adaptive_recording_probe.exe'
$cfrProbe = Join-Path $repo 'build-m42-vfr-vs18\Release\recording_probe.exe'
$scenario = 'scrolling' # static, scrolling, or motion
$workloadFps = 30       # 0, 30, or 60 to match the scenario

pwsh -NoProfile -File "$repo\tools\experimental\Invoke-AdaptiveBenchmarkControl.ps1" `
  -Mode idle -OutputDirectory $evidence -Scenario $scenario `
  -DurationSeconds 60 -WorkloadFps $workloadFps
pwsh -NoProfile -File "$repo\tools\experimental\Invoke-AdaptiveBenchmarkControl.ps1" `
  -Mode workload-only -OutputDirectory $evidence -Scenario $scenario `
  -DurationSeconds 60 -WorkloadFps $workloadFps -ContinuousPcm
pwsh -NoProfile -File "$repo\tools\benchmark\Invoke-Benchmark.ps1" `
  -RecordingProbe $cfrProbe -OutputDirectory $evidence -Scenario $scenario `
  -Width 1280 -Height 720 -Fps 60 -BitrateBps 5000000 `
  -WorkloadFps $workloadFps -DurationSeconds 60 -Repetitions 1 `
  -AudioMode loopback-only -ContinuousPcm -ExpectedCfr -RequireAcBalanced -SmokeTest
pwsh -NoProfile -File "$repo\tools\experimental\Invoke-AdaptiveRecordingSample.ps1" `
  -ProbePath $probe -OutputDirectory $evidence -Scenario $scenario `
  -AudioMode loopback-only -DurationSeconds 60 -WorkloadFps $workloadFps `
  -MaxFps 60 -BitrateBps 5000000 -HeartbeatMs 500 -ContinuousPcm
```

The scripts refuse dirty sources for measured runs. CFR and adaptive artifacts
are exploratory single-run evidence, not official multi-repetition benchmarks.

### Initial static CFR pilot failure and startup-order correction (2026-12-02)

The first Release 720p60 static CFR pilot was stopped by the recorder after
approximately 1.045 s (about 0.067 s of media). FFmpeg decoded the partial
file, but duration validation failed; the run is a preserved failure, not a
benchmark result. The recorder binary was clean at `733b753`, but the manifest
shows a stale dirty hardware-inventory helper and only one resource sample, so
the run is not eligible for performance comparison. Its sidecar and raw
diagnostics remain local under `m4.2-pilot/campaign-static-fe1285ba865d483cbe9992f81b00ded3/static-01-ba2b194e`.

The QPC event sequence shows WGC capture started before the loopback source.
The first captured image selected the media origin about 40 ms before
`recording_started`; loopback startup completed at that boundary. Before the
first loopback packets were admitted, the controller had already written two
10 ms leading-silence blocks. The first packet overlapping the media origin
was trimmed to 111 samples, and the mixer then reported late/dropped loopback
frames (957 late frames total, two dropped packets). The strict audio-loss
policy correctly marked the recording incomplete. There were no video
deadline misses, capture drops, encoder backpressure, or writer losses in this
short run.

The supported cause is startup ordering: WGC can establish and advance the
video timeline before WASAPI begins producing loopback packets. The correction
starts enabled audio producers before WGC while preserving the first usable
video frame as the shared media origin. Pre-origin audio continues to be
trimmed under the existing policy; startup rollback shuts down already-started
audio sources if capture startup fails. This is a source-level correction with
deterministic mixer coverage; it requires a clean Release hardware rerun before
the CFR pilot can be considered passing. Do not run the adaptive pair until
the corrected CFR case passes.

The corrected static CFR retry and its adaptive counterpart both completed on
clean Release commit `2ac420fc4d7fbce66c7473f4514748392c8e5e28`, with the same
1280x720, maximum 60 FPS, 5 Mbps Quick Sync profile, static workload revision,
loopback-only capture, continuous PCM, AC/Balanced conditions, and dirty-region
filtering disabled. Start/end AC, power plan and Battery Saver state matched in
both runs. The retained idle and workload-only controls were collected earlier
on clean commit `733b753`; they used AC/Balanced and the same static scenario,
but their workload executable hash/build commit differs, so treat them as
context rather than an exact binary-matched control.

| Static 60-second result | CFR | Adaptive, 500 ms heartbeat |
| --- | ---: | ---: |
| Recorder process CPU | 7.250 s / 0.990% | 3.969 s / 0.542% |
| Peak private memory | 182.2 MiB | 181.5 MiB |
| Peak working set | 178.3 MiB | 177.4 MiB |
| Captured WGC frames | 465 | 307 |
| GPU conversions | 463 | 307 |
| Encoded video samples | 3,600 | 378 (306 content, 72 heartbeat) |
| Video output size | 38.91 MB | 5.71 MB |
| Writer losses | 0 | 0 |
| Full decode and timestamp verification | Pass | Pass |

In this single exploratory pair, adaptive submitted 89.5% fewer video samples,
used 45.2% less measured recorder process CPU time, and produced an 85.3%
smaller file. Peak private memory and working set were effectively unchanged.
These measurements do not establish energy savings, and the static workload
does not establish behavior for scrolling or motion. Battery percentage rose
while charging; it is not an energy metric. CFR resource sampling was complete
(61 samples over 61.008 s); adaptive sampling was complete (62 samples over
61.004 s), and both CPU windows ended at recorder exit before verification.

Both recording diagnostics report zero audio late frames, mixer drops,
encoder/writer losses, CFR missed slots, capture drops, or queue drops. CFR
accounting reconciled 3,600/3,600 video frames and 6,000/6,000 audio writer
samples. Adaptive accounting reconciled 378/378 video samples and 6,012/6,012
PCM blocks submitted to the writer (not AAC packets). The static workload had
one requested/generated visual update and no misses, but the desktop pixel
content was not independently held constant; the adaptive path treated the
307 acquired WGC frames conservatively as changes. FFmpeg fully decoded the
adaptive file; per-stream PTS/DTS were strictly
increasing, and the verifier found no audio/video gaps, overlaps, or stop-cutoff
boundary errors. Its audio stream ends 18.5 ms after video, within AAC/container
padding allowance. This static workload has no decoded A/V marker sequence,
so these results verify continuous audio timing, not marker synchronization.

The adaptive sample's longest video duration was 501.650 ms, 1.650 ms beyond
the nominal 500 ms heartbeat. The probe counted 66 refresh deadlines exceeded;
the configured verifier allows one nominal 60 FPS frame beyond the heartbeat,
so the file passed, but exact 500 ms heartbeat punctuality is not established.
The clip had a 14.590 s maximum keyframe interval and an 8.775 s final unkeyed
tail; FFmpeg seeks at 10, 30 and 55 seconds each decoded a frame. This does not
establish long-recording keyframe behavior. The scrolling and motion pilots are
now recorded below.

### Scrolling and continuous-motion pilots (2026-12-02)

The remaining M4.2.7 pilot workloads were run with the same clean Release
build at commit `f29c16f58ac809498e112c38af09ac61eb05a54a`: 1280x720, maximum
60 FPS, 5 Mbps Quick Sync H.264, loopback-only audio with continuous low-level
PCM, 60-second workload, and 500 ms adaptive heartbeat. AC remained connected,
Balanced stayed active, and Battery Saver was off at each recording's start and
end. Dirty-region filtering remained disabled. The runs are single-pair
exploratory evidence; CFR and adaptive use separate harness paths, so small
differences should not be treated as causal or repeatable estimates.

| Workload / mode | Workload updates | Recorder CPU | Normalized CPU | Video submissions | File size | Peak private / working set | Outcome |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Scrolling CFR | 1,800/1,800 | 7.234 s | 0.972% | 3,601 | 38.48 MB | 183.5 / 178.6 MiB | Pass |
| Scrolling adaptive | 1,800/1,800 | 7.297 s | 0.997% | 2,388 | 25.70 MB | 181.9 / 177.9 MiB | Pass |
| Motion CFR | 3,600/3,600 | 9.156 s | 1.250% | 3,600 | 38.37 MB | 182.2 / 177.9 MiB | Pass |
| Motion adaptive, first attempt | 3,598/3,600; 2 missed | 10.422 s | 1.423% | 3,394 | 36.17 MB | 181.8 / 177.9 MiB | Invalid comparison; media itself decoded and passed VFR checks |
| Motion adaptive, repeat | 3,600/3,600 | 12.234 s | 1.671% | 3,506 | 37.34 MB | 184.0 / 177.4 MiB | Pass |

For scrolling, adaptive used 33.7% fewer video samples and produced a 33.2%
smaller file. Recorder CPU was nearly unchanged: +0.063 CPU seconds (+0.9%)
and +0.025 percentage points normalized CPU. Peak private memory and working
set were within 1% of CFR. WGC arrivals/conversions differed (2,092 CFR
captures versus 2,435 adaptive captures), so conversion counts are not a
matched measure of a conversion optimization. The workload control generated
and painted all 1,800 requested updates with no misses. A decoded-image audit
using phase correlation on every fourth video sample found the expected upward
scroll displacement: the 594 high-confidence pairs sampled four video frames
apart were dominated by 4, 6, and 8 pixel shifts, consistent with roughly 2 pixels per
30 Hz update at the 1280x720 output scale. This confirms visible scrolling in
the decoded sequence, but the workload log has aggregate rather than per-update
paint timestamps, so individual source updates cannot be matched one by one.
The adaptive file had no VFR gap/overlap or writer loss, and its maximum
keyframe interval was 1.93 s with a 1.56 s final unkeyed tail.

For continuous motion, the first adaptive attempt's media passed decode and
packet verification, but the probe correctly rejected the run because the
in-process workload missed two of 3,600 updates. That evidence remains
preserved and is excluded from the performance comparison. The repeat generated
and painted all 3,600 updates. A pixel-level audit of the decoded moving blue
marker matched the workload's deterministic trajectory with a median position
error of 0.8 pixels across 553 in-bounds sampled frames (every fifth decoded
frame; a constant -5-update phase alignment was fitted). This verifies the
motion pattern was represented in the tested adaptive stream, but is not a
frame-by-frame source paint audit.

In the valid motion pair, adaptive encoded 3,506 samples versus 3,600 CFR
(2.6% fewer) and produced a 2.7% smaller file. Its measured process CPU was
12.234 s versus 9.156 s (+33.6%); normalized CPU was 1.671% versus 1.250%.
The first, invalid adaptive attempt also used more recorder CPU (10.422 s),
but had two workload misses. These runs suggest little encoding reduction and
possible extra adaptive-path overhead under continuous motion; one valid pair
is not enough to establish a repeatable regression. Adaptive submitted only
content-change samples in both motion attempts; the 500 ms heartbeat did not
reduce frame cadence for this continuously changing scene. No capture drops,
encoder backpressure, writer loss, timestamp warnings, or VFR gaps/overlaps
were reported in the valid adaptive run.

The motion workload-only control painted all 3,600 updates; its process used
1.953 CPU seconds over 61.023 seconds (0.267% normalized). A fresh motion idle
control collected 59 resource samples over 60.078 seconds on the same clean
build and AC/Balanced conditions. These controls are context, not a substitute
for paired recorder CPU sampling or system energy measurements. Battery charge
rose while AC was connected and is not an energy metric. GPU engine utilization,
thermal attribution, DWM/driver CPU, and actual energy were not measured.

Raw runs remain local under `C:\Users\Admin\Videos\Recordings\m4.2-pilot`:

- Scrolling workload-only: `control-workload-only-scrolling-c2de69dae54e477590f7c6ae5c67b4a6`.
- Scrolling CFR campaign: `campaign-scrolling-92935679a5be4045b484ee5859e64acb`.
- Scrolling adaptive: `scrolling-adaptive-b3d7abe791a4469bb4d0d440f7b2af0c`.
- Motion idle: `control-idle-motion-2053975ee7264fbcb2262a5eec875e50`.
- Motion workload-only: `control-workload-only-motion-d3faaa38df984f84a8b8b8c9e6f83181`.
- Motion CFR campaign: `campaign-motion-35954b7094104e27b059248812ee9bad`.
- Motion adaptive failed attempt: `motion-adaptive-40438beba4204bfd8480d34caccffcdc`.
- Motion adaptive valid repeat: `motion-adaptive-fc3c734f350146aa938afcd0da50ef68`.

Static, scrolling, and motion findings remain exploratory pending repeated
matched pairs. Static showed a large reduction in recorder CPU and output size;
scrolling reduced samples and file size while CPU stayed flat; continuous
motion showed little sample reduction and a possible CPU cost. Keep adaptive
recording experimental, do not claim battery or energy savings, and prioritize
the scrolling and motion repeat only if production integration decisions
require stronger confidence. The separate battery-dependent 720p60 motion
reliability issue remains open.

## M4.2.0 feasibility validation record (historical)

- Windows x64, Visual Studio 18 2026, Windows SDK 10.0.26100.0.
- Experimental probe target compiled in Debug and Release; normal `ScreenRecorder` app and all local test targets compiled in Debug and Release.
- CTest: **323/323 passed in Debug** and **323/323 passed in Release**, including integration tests and the benchmark-integrity PowerShell test.
- All eight completed Debug/Release media files passed the expanded VFR verifier, including full decode, five frame-content checks, video PTS/duration continuity, continuous AAC timestamps, and five seek/decode checks.
- The Release hardware probe ran with AC online and Balanced plan active. The Debug probe's power state was not captured, so those runs are exploratory.
- These measurements came from the uncommitted working tree based on `03027e20f88074ce94c59893dd6ea978651b1532`; probe manifests mark it dirty. No hosted CI, deployment, release publishing, installed-app change, or shortcut change was performed.

## M4.2.8 desktop controller integration (local, unvalidated)

The desktop Settings dialog now persists an **Experimental adaptive cadence**
opt-in. Its default remains off, so existing recordings continue through the
fixed-FPS controller path. When enabled, the same `SessionController` capture,
WASAPI, Quick Sync encoder, mixer, bounded queues, and `MuxWriter` instances are
used; only the encode-loop scheduling policy changes. The adaptive path uses a
500 ms static heartbeat, the bounded sample coordinator, explicit encoder
submission identities, and explicit sample-duration finalization.

Adaptive startup fails before recording if the selected encoder is not an
asynchronous hardware MFT that supports the explicit-ID contract. It does not
switch cadence after media starts. The controller records a stop cutoff before
producer teardown; pause/resume use the shared `SyncManager` timeline, adaptive
pacer epoch, and resume keyframe request. Unknown output IDs, unresolved
samples, writer errors, and accounting mismatches are recording failures. The
experimental path treats every usable WGC callback as a possible visual
change; dirty-region filtering remains disabled.

Local Debug and Release desktop builds pass, with 403/403 tests in each
configuration. At this source-integration checkpoint, pause/resume, stop cutoff, audio continuity, Quick Sync output ordering, keyframe spacing, and independent VFR verification were still hardware gates. The subsequent desktop smoke results and remaining limits are recorded in the final section. The UI labels the mode experimental and CFR
continues to be the default. AC is reconciled on the existing ten-second
interval before adaptive waits; this changes capture cadence only and does not
implement Battery Saver/Energy Saver handling. The 500 ms heartbeat is an
initial fixed policy, not the future automatic AC/battery/Energy Saver policy.

### M4.2.8 controller lifecycle review corrections (2026-12-02)

The desktop source review identified races not covered by isolated pacer and coordinator tests. This revision makes Pause's shared-clock freeze part of the state-machine transition action, so readers cannot observe `Paused` before the clock boundary is published. Stop similarly captures the adaptive common cutoff at the state transition/admission linearization point, before producer teardown. These callback actions are short and do not perform encoder, GPU, or writer work.

Adaptive capture scheduling decisions now pass through the same short recording-state admission gate used to linearize ordinary CFR submissions. Work admitted before Stop may finish after Stop begins; work that has not passed the gate is not scheduled. Final asynchronous encoder output remains owned by the adaptive coordinator and cannot fall through the CFR flush/mux path. If adaptive drain was not completed through that coordinator, finalization records a failure rather than silently claiming success.

Adaptive Resume is queued: the shared clock and scheduler resume only after encoder capacity is available. The request is serialized against Pause and Stop under the state-machine lock, and consumed inside the Resume transition so a completed request cannot clear a newer request after a rapid Pause/Resume sequence. Combined microphone/loopback audio preroll is bounded to 64 packets, 1 MiB of owned vector capacity, and 500 ms of aggregate media. Coordinator maximum audio lead is 1.5 seconds, matching the live probe configuration rather than the earlier 15-second allowance. Opening-frame retention remains ahead of newer deferred captures, so a future retained opening image cannot be replaced by a later callback.

Added deterministic state-machine tests cover boundary action publication, rollback, Stop versus adaptive admission, and state-checked lifecycle actions. New preroll tests cover combined-source duration and allocation limits, malformed packets, packet-count bounds, and accounting after pop. The first Debug compile exposed an incorrect fixture member name in a new test; that test-only compile error was corrected. Focused Debug tests then passed 28/28.

Local Debug and Release builds and full CTest validation passed **411/411 in each configuration** after these corrections. Existing MSVC C4324 bounded-queue alignment-padding warnings remain. At this source-only checkpoint, adaptive desktop hardware testing was still pending. The subsequent AC/Balanced desktop smoke results and remaining limits are recorded below.

### M4.2.8 opening admission and drain reporting corrections (2026-12-02)

The opening-frame retry now records whether the scheduler already owns the pending opening. If the initial observation returned `EncoderUnavailable`, the controller retries that exact pending item through `AdaptiveFramePacer::advance()` after capacity recovery rather than observing the same source timestamp again. A frame retained only by the controller (for example, because it arrived before the shared origin or while the state gate was closed) is observed once when admission resumes. The same distinction is used when resuming before the first video submission.

While opening admission is pending, the controller no longer adds the audio mixer deadline to its wait deadline or advances audio to a pause cutoff before the first encoder input is accepted. Audio cannot be admitted before the opening image establishes the shared video origin, so an expired audio deadline could otherwise cause immediate loop iterations or premature audio output. The controller instead waits on capture, encoder-capacity, or lifecycle notifications; the existing 20-second startup watchdog remains responsible for bounded no-video failure.

Adaptive encoder drain now has explicit `NotAttempted`, `InProgress`, `Complete`, and `Failed` states. Completion requires a successful encoder flush and no adaptive coordinator/output-accounting failure. The stop path reports the state and never uses the CFR flush path to write adaptive output. The drain completion state is recorded separately from later audio-tail handling.

Deterministic tests cover capacity-delayed opening retry through `advance()`, controller-retained opening admission, paused-before-opening retry, suppression of expired audio deadlines while opening is blocked, earliest stream deadline selection after opening, and drain state transitions including failed flush and unresolved coordinator output.

Local Windows x64 Debug and Release desktop/test builds succeeded. Full CTest passed **419/419 in Debug** and **419/419 in Release**. Focused opening/drain tests passed **8/8**. MSVC C4324 bounded-queue alignment-padding warnings remain. These software corrections were validated before the desktop hardware smoke below. Adaptive remains experimental and off by default; CFR remains the production default.

## Desktop application Release hardware smoke — 2026-12-02

A clean Release desktop executable built from commit `e633741af82e05aebf9943e5d32f0196e08275ec` (`working_tree=clean`) was exercised through its native Win32 Start, Pause/Resume, and Stop buttons on AC/Balanced. The run used Intel Iris Xe Quick Sync H.264 at 1280x720, 60 FPS, 8 Mbps, the full-screen synthetic AV-sync workload, and disabled camera overlay. The app's microphone was muted immediately after the first session started; WASAPI microphone and loopback endpoints initialized. AC was confirmed, Balanced was active, and charge was 26-27% while charging. Temporary user settings were restored byte-for-byte after testing. The installed recorder and shortcut were not changed.

| Desktop session | Captured / encoded / written video | Audio packets written | Stop cutoff / video end | Independent verification |
| --- | ---: | ---: | --- | --- |
| Adaptive, pause then resume | 12 / 29 / 29 | 1,249 | 12.4980415 s / 12.498033 s | VFR packet verifier passed: no gaps or overlaps, strict per-stream PTS and DTS order, full decode, stop-boundary pass |
| Adaptive, second session stopped while paused | 4 / 7 / 7 | 298 | 2.988935 s / 2.988950 s | Same checks passed; video end was 15 microseconds past the diagnostic cutoff, within MP4 timestamp rounding tolerance |
| Fixed-FPS CFR control | 1 / 377 / 377 | 628 AAC packets | 6.293313 s container duration | `Verify-Recording.ps1` passed; 60 FPS cadence, 377 frames, audio continuity and writer accounting passed |

Both adaptive sessions reported `status=complete`, successful encoder drain, zero unresolved coordinator entries, zero capture drops, zero encoder errors, zero writer rejections/discards/losses and complete accepted/written accounting. Their largest video sample intervals were 500.733 ms and 500.467 ms. The decoded pause/resume file has an I-frame at 5.871567 s, matching the pause/resume media boundary at 5.871575 s to within 8 microseconds. The first run excluded approximately 3.011 seconds of paused wall time.

The NV12 leased-surface high-water mark reached the full reported pool capacity (18/18) in both adaptive sessions. There were no capture drops or acquisition failures, and the pool returned to its normal shutdown state, but this peak should be investigated before claiming that desktop surface pressure is comfortably bounded under longer or more demanding sessions.

A same-file decoded-content check found five visual marker transitions and five nearby tone detections in the pause/resume recording. Their nearest audio-minus-video offsets were +15.55, +37.78, -1.10, +7.10 and +21.75 ms. Two additional early tone-detector hits at 0.40 and 0.71 s had no corresponding visual marker. The stop-while-paused file had one decoded visual/tone pair at +10.25 ms. These ordinal/content observations are exploratory: the desktop diagnostics currently do not export the common QPC clock origin and pause-aware marker sidecar expected by the marker-ID verifier, so marker identities and the formal 40 ms acceptance criterion were not independently certified for these desktop runs. Core VFR and CFR verification did not depend on that marker analysis.

Evidence is retained locally under `artifacts/desktop-validation-20261202-154002/`, including the MP4 files, diagnostics, verifier JSON and synthetic workload event log. No hosted CI was run. This is a short desktop integration smoke, not a repeated reliability campaign or evidence for long-duration, battery, Energy Saver, microphone-only, webcam, or production-default adaptive behavior. Adaptive recording remains experimental and opt-in; CFR remains the default.

### M4.2.9 surface-pool telemetry and desktop timing metadata (2026-12-02)

The previous desktop `surface_pool_leased_peak` estimate was sampled as `capacity - available` by querying the capture implementation during teardown. This was not lifetime-safe: `CaptureEngine::stop()` destroys its implementation, after which the old availability accessor returned zero. The earlier 18/18 values are therefore not valid evidence of surface exhaustion and remain unresolved historical measurements.

Pool telemetry now belongs to a per-capture-session shared tracker. A surface-slot acquisition increments the session's active lease count and high-water mark; the lease's RAII release decrements it. Capture teardown marks the tracker inactive but does not destroy it while encoder-owned leases still reference it. Diagnostics read an atomic snapshot without dereferencing `CaptureEngineImpl`; the reported high-water value is based on actual leases rather than teardown-time availability sampling. The experimental recording probe uses this same accounting. No pool size was changed.

Adaptive desktop sessions now write `*.diagnostics.timing.json` alongside the text diagnostics. The sidecar contains the QPC anchor and frequency, media origin and common stop cutoff, all exact QPC pause intervals (including an open interval when stopped while paused), recording mode/profile/audio configuration, power state at start and end, and build commit/tree/configuration provenance. The independent VFR verifier consumes multiple pause intervals, excludes marker references inside any paused interval, subtracts all completed pause durations, and rejects unordered, overlapping, or non-final open pause intervals. Its 40 ms decoded-content A/V acceptance threshold is unchanged.

The saved 2026-12-02 desktop smoke diagnostics do not contain the SyncManager QPC anchor. Their recording-start event is not an equivalent anchor, so formal marker-ID timing cannot be reconstructed without inventing data. Those existing decoded-content observations remain exploratory; the next controlled desktop run is the first one eligible for formal marker verification.

Local Windows x64 Debug and Release builds succeeded and full CTest passed **423/423 in each configuration** after these changes. The verifier's local fixtures passed **21/21**. Existing MSVC C4324 bounded-queue alignment-padding warnings remain, as do older test warnings unrelated to this change. A clean-build desktop hardware acceptance run using the new sidecar is pending; adaptive mode remains experimental and CFR remains the default.

### M4.2.9 targeted desktop hardware validation (2026-12-02)

The clean Release `ScreenRecorder.exe` from commit `4ade56dfa5cf4e1b626bda80c01667d2e62c90c0` (`working_tree=clean`) was run on AC/Balanced with Battery Saver off. The temporary settings selected 720p, maximum 60 FPS, adaptive mode, and disabled the webcam overlay; the original `%APPDATA%\ScreenRecorder\settings.ini` was restored byte-for-byte. The microphone endpoint was enabled but muted through the desktop UI; WASAPI loopback captured the synthetic audio workload. The installed recorder, shortcut, and main branch were not changed.

The first preserved attempt used continuous PCM, which suppresses the workload's discrete AV marker tones, and only 2 Hz visual updates. It produced a decodable MP4 and timing sidecar but was invalid for formal marker acceptance (no source tone markers and only 3/7 decoded flashes). The test script also initially searched only the output root for the sidecar; the actual sidecar was correctly written under `_diagnostics/`. This attempt is retained locally as `artifacts/m429-desktop-20261202-163440/` and is not counted as an AV validation pass.

The corrected attempt used discrete tone markers and 30 Hz synthetic visual updates, with a pause/resume interval. Its evidence is retained locally under `artifacts/m429-desktop-20261202-163637/` (MP4, text diagnostics, timing sidecar, workload events, and verifier JSON). Results:

| Check | Result |
| --- | --- |
| Controller outcome / encoder drain | Complete / passed |
| Captured / encoded / written video | 464 / 453 / 453 |
| Writer accepted / written packets | 1,803 / 1,803; zero rejects, discards, or write failures |
| Capture drops / encoder errors | 0 / 0 |
| Decoded packet timestamps | Strict per-stream PTS and DTS order; no gaps or overlaps |
| Full FFmpeg decode / timestamp warnings | Passed / none |
| Common stop cutoff / video end | 13.5085851 s / 13.508583 s (2.1 microseconds early) |
| Audio end / absolute A/V stream-end difference | 13.504 s / 4.583 ms |
| Decoded visual marker identities | 7/7; two visual source-reference errors were about 35 ms, slightly above the separate 33.3 ms source tolerance |
| Decoded audio marker identities | 0/7 matched; 10 tone detections, including 3 unmatched early detections |
| Decoded-content A/V acceptance | **Failed**; no matched pairs, so the unchanged 40 ms criterion was not met |
| NV12 surface telemetry | Capacity 18; actual lease high-water 3; one lease remained at the controller's final snapshot after capture teardown |

For the seven audio markers, the nearest decoded tone detections after the three unmatched early detections were approximately **310–323 ms later** than their pause-adjusted IAudioClock QPC references. The verifier's 250 ms identity association window therefore matched none. This is a real failed synchronization result for this trial; the recording's clean decode and near-equal stream ends do not establish content synchronization. The cause is not yet identified. The media and verifier were preserved without changing the 40 ms threshold or marker detector.

The corrected surface tracker did not show pool exhaustion: its measured peak was 3/18 rather than the previous teardown-derived 18/18. The final controller snapshot still showed one live lease while the capture telemetry was inactive; this is recorded as a remaining lifetime/accounting observation, not declared a leak or a capacity problem. No pool capacity was increased.

The corrected session demonstrates that the desktop adaptive controller, pause/resume, encoder drain, writer accounting, strict packet timing, stop cutoff, and full decoding work on this short AC trial. **M4.2.9 desktop AV acceptance remains open** because the decoded audio markers missed the existing 40 ms synchronization criterion. Keep adaptive recording experimental and opt-in; CFR remains the default. Do not attribute the measured audio offset to a specific device, renderer, timestamp mapping, or mixer stage until correlated evidence establishes the cause. Raw media and diagnostic artifacts remain local and are intentionally not committed.

### M4.2.9 bounded audio-path diagnostics (2026-12-02)

The opt-in `SR_AUDIO_PATH_TRACE=1` mode now records bounded stage evidence for a focused synchronization trial. WASAPI `GetBuffer` captures device position and device QPC timestamp rather than discarding them; each captured record keeps packet-arrival QPC separate from sample-associated device time, timestamp validity/flags, mapped session PTS, input PCM tone metrics, resampler output PTS/sample metrics, and packet frame/rate counts. Tone detection scans complete 10 ms windows and records the first matching sample offset within each packet. After capture threads and the adaptive loop stop, the controller writes those records, bounded audio rebase records, and bounded mixed-PCM block records to the existing diagnostic event log. It performs no synchronous diagnostic logging on the capture thread. Trace storage is allocated only when explicitly enabled; all capture, rebase, and mixer buffers have fixed capacities and report dropped trace-record counts. Stage tone locations are quantized to 10 ms windows; this is not sample-exact onset measurement.

The AV workload marker event now includes the QPC when its audio buffer was filled, alongside its target, IAudioClock/device position, estimated output QPC, first-tone sample offset, and stream padding. These fields distinguish renderer target-to-buffer-fill and estimated device presentation from later WASAPI packet arrival and packet sample time. They remain estimates of digital pipeline timing, not physical speaker presentation.

The offline decoded-audio detector now requires a sustained 1 kHz-dominant component in at least two 10 ms windows, grouping fragments separated by at most 50 ms. Its synthetic fixtures cover 200 Hz interference, continuous 440 Hz, real and AAC-like quantized 1 kHz tones, silence, a short fragment, and fragmented valid tones. Existing experimental marker fixtures remain accepted. This change removes the three early tone detections in the preserved desktop file without changing its media or the 40 ms A/V criterion; the file still has 0/7 expected audio marker identities, so this is detector calibration evidence, not a synchronization pass.

Surface-pool snapshots are now recorded after the controller loop has joined and the encoder has shut down, and again after the writer finalizes. The shared per-session lease tracker survives capture implementation teardown, so these snapshots do not query a destroyed capture implementation. Existing unit coverage simulates a lease surviving capture teardown and verifies the counter returns from one to zero when the final lease is released. Pool capacity is unchanged. The final hardware trial must still demonstrate that the actual controller/writer teardown reaches zero leases.

Local Windows x64 Debug and Release builds and full CTest pass **427/427** in each configuration; the independent adaptive verifier fixtures pass **26/26**. Python bytecode compilation passes. The preserved desktop recording still shows the prior approximately 310–323 ms decoded-tone displacement; existing files lack the new packet, resampler, mixer, and renderer-buffer trace correlation needed to assign where it first appears. No production timing correction has been made. At final preflight, Balanced was active and Battery Saver was off, but AC was disconnected (35% battery); therefore the instructed 10–15 second AC diagnostic recording was not run. M4.2.9 audio root cause and formal A/V acceptance remain open pending that single controlled trace-enabled run and stage-by-stage analysis.

### M4.2.9 targeted trace run: stage audit (2026-12-02)

The preserved 14-second AC/Balanced desktop recording has a QPC anchor of `282088703169`, a 10 MHz QPC frequency, a media origin of `4282511` 100 ns ticks, and no pause intervals. The prior approximately 320 ms decoded-tone displacement did not recur. Seven audio and visual marker identities decoded; maximum decoded audio/video offset was **13.783 ms**, inside the unchanged 40 ms criterion. Independent verification passed: 436 video and 658 audio packets, strict per-stream PTS/DTS order, no gaps or overlaps, stop cutoff at 14.0245781 s, and full decoding without timestamp warnings.

| Marker | Estimated renderer output (media s) | First persisted dominant WASAPI tone window (media s) | Window minus estimate | Decoded audio onset (media s) | Decoded audio minus video |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.982831 | 1.034925 | +52.1 ms | 1.020000 | +3.333 ms |
| 2 | 2.982820 | 3.015144 | +32.3 ms | 3.020000 | +3.433 ms |
| 3 | 4.982820 | 5.015305 | +32.5 ms | 5.020000 | +3.617 ms |
| 4 | 6.982831 | 7.035301 | +52.5 ms | 7.030000 | +13.783 ms |
| 5 | 8.982828 | 9.015111 | +32.3 ms | 9.020000 | +3.983 ms |
| 6 | 10.982818 | 11.014871 | +32.1 ms | 11.020000 | +4.183 ms |
| 7 | 12.982830 | 13.015315 | +32.5 ms | 13.030000 | −2.317 ms |

The first complete 10 ms dominant-tone window in the WASAPI packet trace is 32–53 ms later than the renderer's *estimated* output QPC. Packet arrival follows the sample-associated device timestamp by approximately 10–11 ms. Captured sample PTS and resampler output PTS match; both rates are 48 kHz in this run. The decoded audio is 37.169–47.170 ms after the renderer estimate, while decoded audio/video remains within tolerance. The renderer estimate is not a physical presentation timestamp, so this reference difference alone does not justify compensation.

The saved diagnostic text shows why the stage audit remains incomplete: it contains 1,426 loopback packet rows, matching the packet trace summary (`records=1426 dropped=0`), but only 697 mixed-block rows and 10 rebasing rows. Both mixer and rebase summary events are absent, and the session reports **2,127 diagnostic log drops**. The surviving rebasing indices are 0, 209, 351, 462, 571, 769, 907, 1082, 1253, and 1361. They do not provide per-marker downstream attribution. The earlier 320 ms event remains an open intermittent reliability issue; its cause is not established.

The workload reported seven queued tone markers, seven visual markers, and no missed marker or screen updates. Its `rendered_frames=0` field counted only continuous-PCM frames in marker mode, so it was misleadingly named; the event now calls it `continuous_pcm_frames`. The prior runner also broke on its first coverage failure without waiting to observe workload exit. The checked-in runner keeps the opaque cover and full-screen synthetic-content checks, skips only sample points obscured by the visible cursor, records mismatch coordinates/colors, waits for and reconciles workload completion after an early stop, validates all seven marker IDs and requested workload updates, and supports one pause/resume trial.

Opt-in audio traces now export after producer shutdown to a separate atomic JSONL artifact, outside the normal bounded asynchronous diagnostics queue. Its summary row records expected, recorded, exported, and producer-dropped counts per category plus an overall completeness flag. Export failure is reported separately and does not alter media timing or recording outcome. The next two short AC recordings must still prove runner coverage and event validation, complete trace export, and clean teardown. No synchronization compensation was applied; adaptive remains experimental and CFR remains the default.

The checked-in `desktop_audio_trace_runner` accepts `loopback` or `both-muted`; the latter keeps both WASAPI sources enabled and toggles the recorder's microphone mute control before releasing the workload start gate. App settings for these trials are temporary and must be restored byte-for-byte afterward. The second trial includes one pause/resume interval. Runner reports and the audio trace JSONL are retained beside each local MP4.

### 2026-12-02 targeted loopback confirmation

One clean-configuration Release desktop trial ran on AC/Balanced with Battery Saver off, adaptive 720p60, loopback-only audio, and the 14-second synthetic marker workload. The runner verified the opaque synthetic cover and full-screen workload before and during recording (25 screen samples, no cursor samples skipped), reconciled all 420 requested workload updates and seven marker IDs, and exited successfully. The recording mode was independently confirmed as `adaptive_experimental`.

| Acceptance evidence | Result |
| --- | --- |
| Runner / workload / trace export | Pass / pass / complete; 4,250 expected and exported rows, zero drops |
| Encoder and writer accounting | 427 accepted inputs, 427 outputs, 427 video packets; zero losses or unresolved inputs |
| Decoded media | 427 video packets, 677 AAC packets; full decode, no FFmpeg or timestamp warnings |
| Stream timing | No per-stream gaps, overlaps, or PTS/DTS ordering errors |
| Common stop cutoff | Video ended 22.7 μs before cutoff; audio ended 1.293 ms after cutoff within AAC packetization tolerance |
| Decoded-content synchronization | 7/7 marker pairs; maximum absolute A/V offset 23.917 ms, below the unchanged 40 ms limit |

The trace contains packet, resampler/rebase, and mixer measurements for every retained record. Per marker, approximate media times in milliseconds were:

| Marker | Renderer output estimate | First tone-bearing WASAPI sample PTS | Packet arrival | Resampler / rebased PTS | Mixer / decoded audio | Decoded video | Audio − video |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 976.504 | 1,007.58 | 1,017.70 | 1,007.58 | 1,010 | 1,016.783 | −6.783 |
| 2 | 2,976.515 | 3,007.57 | 3,017.68 | 3,007.57 | 3,010 | 3,016.617 | −6.617 |
| 3 | 4,976.511 | 5,017.37 | 5,028.45 | 5,017.37 | 5,020 | 5,016.450 | +3.550 |
| 4 | 6,976.521 | 7,027.59 | 7,037.68 | 7,027.59 | 7,030 | 7,016.267 | +13.733 |
| 5 | 8,976.516 | 9,037.44 | 9,048.56 | 9,037.44 | 9,040 | 9,016.083 | +23.917 |
| 6 | 10,976.501 | 11,007.57 | 11,017.67 | 11,007.57 | 11,010 | 11,015.900 | −5.900 |
| 7 | 12,976.521 | 13,007.84 | 13,017.96 | 13,007.84 | 13,030 | 13,015.750 | +14.250 |

The renderer estimate to first tone-bearing loopback sample difference was about 31–61 ms; packet arrival followed its sample-associated timestamp by about 10–11 ms. Resampler and media-origin rebasing preserved the sample timestamp, while mixer and decoded audio remained aligned within the measured content A/V bound. This localizes the observed renderer-reference delta to the renderer/loopback timestamp boundary for this trial; it does not establish physical speaker latency or prove a general root cause. The earlier approximately 320 ms offset did not recur, but remains an intermittent open reliability issue. No compensation was added.

An earlier runner attempt in this session recorded fixed-FPS CFR because the temporary INI edit failed to insert the adaptive setting; it is preserved but excluded from adaptive acceptance. The INI was restored and verified byte-for-byte against its original SHA-256. The requested both-source, microphone-muted pause/resume confirmation was initially deferred when AC became disconnected; its later battery attempt is documented below. The loopback trial's sidecar records the source commit and a dirty-tree flag caused by a generated Python bytecode cache; the later cache-ignore change leaves the repository clean but does not retroactively change that provenance flag.

### Battery trial update

At the user's direction, the pending both-source, app-muted microphone trial was attempted on battery with Balanced active and Battery Saver off (74% charge at preflight). The actual adaptive session and structured trace export completed cleanly (92/92 encoder inputs and outputs, 1,190/1,190 trace rows, zero encoder or audio losses), but the desktop runner detected synthetic-screen coverage failure after 61 of 420 workload updates at about 2.04 seconds. It stopped the workload and correctly rejected the runner result; pause/resume was not reached. A captured tail frame shows Windows UI over the synthetic desktop, so this is not an eligible AV synchronization result. The screen mismatch was at (768, 861), expected `#101010`, observed `#2A2A2A`; the exact source of the overlay is unconfirmed. The temporary settings file was again restored to the exact baseline hash.

Review exposed a runner safety ordering defect: after a live coverage failure it stopped the workload before stopping the recorder, allowing teardown to expose the desktop while recording was still active. The runner now requests recorder Stop immediately on any live coverage/pause/resume safety failure, before releasing the workload window, and records whether this guard stop succeeded. Debug and Release runner targets compile. Preserve the failed battery recording as local diagnostic evidence; do not use it for AV acceptance. A single battery retest may follow after reviewing the immediate-stop correction and ensuring the synthetic desktop remains unobscured. No AC-only confirmation was run after AC disconnected.

The immediate-stop correction was exercised in a clean Release retest on battery/Balanced, Battery Saver off, with both WASAPI sources enabled and the recorder mute control verified before workload start. Pause/resume succeeded; all 420 workload updates and seven source markers completed. The session had 371 accepted encoder inputs/outputs, zero pipeline losses, and a complete 6,377/6,377-row trace (1,315 microphone, 1,236 loopback, 1,275 mixer, 2,551 rebase rows). Full decoding and per-stream timestamp checks passed; video/audio ends differed by 0.866 ms. The verifier matched six non-paused A/V marker pairs with a maximum absolute offset of 16.550 ms, below 40 ms. It still returns invalid because of an extra visual/audio detection associated with marker 4 and because the runner's full-screen coverage guard failed once at (1152, 2), where it saw its own cover window's `COLORREF 0x500830` instead of the workload background. `stopped_immediately_on_coverage_failure=1`; settings were restored to the original hash.

Marker 4's 7.000 s source event occurred during the measured pause: pause began 1.644 s before its target and resumed 68.9 ms after it. The tone lasts 100 ms and the visual flash 150 ms, so their final approximately 31 ms and 81 ms, respectively, extend past resume. The verifier reports residual decoded detections at 5.380 s audio and 5.419 s video after subtracting paused wall time. This timing is consistent with tails from a marker that straddled resume; it is not evidence of accumulating drift or a 320 ms displacement. Preserve the strict verifier result and do not relabel this trial as a pass. Across the two battery attempts, the first also failed coverage and had its recording stopped by the earlier runner ordering; the second confirms immediate stop behavior but remains exploratory due to the single cover-color coverage mismatch and pause-boundary marker tail. Battery-mode synchronization and screen-coverage acceptance remain open. The run did not test Energy Saver, and no power setting was changed.

### 2026-12-02 Power Saver setting on, AC-connected desktop confirmation

The user-selected Power Saver setting was on and AC connection was confirmed before and after the short 720p60 adaptive desktop trial. The test used the real Release desktop application, loopback audio, 500 ms heartbeat, and the existing synthetic 14-second AV marker workload. Application settings were temporary and restored byte-for-byte afterward. No power plan or installed application was changed.

The first AC run was rejected by the runner's coverage guard at `(2,648)`: it expected the synthetic dark background and sampled the runner's own opaque cover color (`RGB(48,8,80)`). The source confirms both windows shared the topmost z-order band. The runner now retries only this exact case, and only when `WindowFromPoint` confirms the runner-owned cover is at the mismatching location. It raises the synthetic workload without activating it, flushes desktop composition, and repeats the full strict screen check. Any other mismatch still fails; no color tolerance or coverage threshold was added.

The corrected Release runner passed the retry trial. Debug and Release runner targets both built locally. The final run completed all 420 requested workload updates, passed all 25 screen-coverage samples with no cursor skips or mismatch, matched all seven workload marker identities, and exported all 4,252 expected audio trace rows with zero drops. Encoder accounting was 429 accepted inputs and 429 outputs; the writer committed 1,875/1,875 samples (429 video and 1,446 audio) with no rejection, discard, or write failure. Surface leases returned to zero after controller/encoder shutdown (high-water mark 3 of 18).

Independent adaptive verification passed: 429 video packets and 678 AAC packets, full decode without warnings, strict per-stream PTS/DTS order, no gaps or overlaps, and video end 5.6 microseconds before the common stop cutoff. All 7 audio and 7 visual markers matched; maximum decoded-content A/V offset was **33.350 ms**, below the unchanged 40 ms limit. Audio ended 3.872 ms before the common cutoff, within the verifier's AAC packetization allowance. The battery remained at 75% and AC stayed connected during the run.

The earlier rejected AC recording is preserved beside the corrected run. This is one short functional confirmation under the user-selected Power Saver setting while charging; it is not a power or energy comparison and does not establish repeated reliability. Raw MP4s, sidecars, traces, verifier output, and runner reports remain local under the dated M4.2.9 evidence folder.
The ordinary retest did not naturally trigger the intermittent z-order race, so the runner gained a local-only `--force-cover-zorder-race` option to test the recovery deterministically before recording begins. The first forced exercise showed that promoting the workload with `HWND_TOPMOST` alone did not repair this shared topmost ordering; that rejected trial is preserved. Recovery now inserts the privacy cover behind the synthetic workload while leaving it in the topmost band, flushes composition, and reruns all strict samples. The next forced run confirmed `cover_zorder_race_injected=1`, recovery attempted and succeeded, zero coverage mismatches, all 25 samples passed, and runner exit code 0. Independent verification also passed: 433 video packets, 679 AAC packets, full decode, no gaps/overlaps, 7/7 visual and audio markers, maximum decoded A/V offset **19.383 ms**, and 4,256/4,256 trace rows exported with zero drops. The Power Saver-on/AC functional smoke and the deterministic harness regression both pass; this remains a single short hardware session, not a power-efficiency comparison.
### 2026-12-02 Normal (fixed-FPS) charging comparison

At the user's direction, a short Normal-mode desktop run was completed on AC without changing Windows power settings or the power plan. The runner temporarily selected the app's fixed-FPS mode at 720p60 with loopback audio, no camera overlay, and the same 14-second synthetic marker workload used by the app's opt-in Power Saver/adaptive run. The settings INI was restored byte-for-byte (SHA-256 before/after: `947F490641110541693E1D56E6F7E218F98195C2C6745B0B5F22D658CC0D8E1F`). AC was online at 80% battery; 9.25 GB was free before the run. No `powercfg` command or Windows power-setting change was made.

The desktop runner confirmed `cadence=fixed_fps`, full synthetic screen coverage before/during/after recording, all 420 workload updates, seven visual and seven audio source marker events, successful Stop, clean app exit, and exactly one MP4. The Release app diagnostic identifies source commit `83503c56e884e2062322694cfb75b6fbc841219b` and a clean application build tree.

| Fixed-FPS media check | Result |
| --- | --- |
| Independent packet verifier | Pass (`--max-fps 60`) |
| Video / AAC packets | 868 / 678 |
| Video / audio end | 14.466667 s / 14.464000 s (audio ends 2.667 ms earlier) |
| Maximum video sample | 16.667 ms |
| Stream gaps, overlaps, PTS/DTS errors | None |
| FFmpeg full decode / timestamp warnings | Pass / none |
| Session accounting | 868/868 encoder inputs accepted and outputs produced; zero capture, encoder, audio, writer or drain errors |

The comparable app Power Saver/adaptive AC run (`../power-saver-charging/run03-fixed`) had 429 video packets over 14.467866 s, versus 868 fixed-FPS packets over 14.466667 s: about 50.6% fewer video submissions in that adaptive trial. This is a sample-count comparison, not a CPU, energy, quality or repeatability claim. Adaptive output size was 6.50 MB and fixed-FPS output size was 13.81 MB for these two files; the single pair is exploratory.

The fixed-FPS sidecar verifier passed packet integrity and decoding. The desktop CFR diagnostic does not currently export the common QPC origin and stop-cutoff fields required for the decoded marker-ID A/V scorer, so this run establishes source marker/workload execution and continuous packet timelines, but **does not establish decoded-content A/V marker alignment**. The earlier adaptive run's 7/7 decoded marker matching (maximum 33.350 ms) remains the available content-synchronization result for app Power Saver mode. This format-specific diagnostics gap is recorded for follow-up rather than filled with inferred timestamps.

Local runner target builds passed in Debug and Release. The Normal-mode recording and verifier JSON remain local at `../m429-final-confirmation-20261202/normal-mode-charging/run01`; no recording or settings were added to Git.

### 2026-12-02 Normal (fixed-FPS) battery comparison

After the user disconnected AC, the same short Normal-mode desktop test ran on battery. The runner's read-only preflight confirmed AC disconnected and battery above the 30% test floor. Recorder diagnostics independently reported `Battery power; requested HQ profile preserved`, 720p60, 8 Mbps, Intel Quick Sync hardware encoding, and `cadence=fixed_fps`. The temporary app settings were restored byte-for-byte to the same baseline SHA-256. No Windows power plan or Energy Saver setting was changed.

The full-screen synthetic coverage and 420/420 workload accounting passed; the runner exited successfully and produced one MP4. Independent verification passed full decode and strict per-stream timing checks.

| Normal fixed-FPS result | AC run | Battery run |
| --- | ---: | ---: |
| Video / AAC packets | 868 / 678 | 870 / 680 |
| Video / audio end | 14.466667 / 14.464000 s | 14.500000 / 14.506666 s |
| Absolute stream-end difference | 2.667 ms | 6.666 ms |
| Maximum video sample | 16.667 ms | 16.667 ms |
| Gaps, overlaps, PTS/DTS errors | None | None |
| Full decode / FFmpeg timestamp warnings | Pass / none | Pass / none |
| Encoder inputs accepted / outputs | 868 / 868 | 870 / 870 |
| Capture, encoder, audio, writer, drain errors | 0 | 0 |
| MP4 size | 13.815 MB | 13.849 MB |

These are two short functional runs, not a controlled performance or energy benchmark. Similar frame counts and successful integrity checks show that this Normal profile completed on both AC and battery in these trials; they do not close the previously tracked battery-dependent 720p60 motion reliability issue or establish sustained battery performance. The fixed-FPS diagnostics still lack common QPC origin/stop fields for decoded marker-ID A/V scoring, so marker alignment remains unverified for both Normal runs. Evidence remains local under `../m429-final-confirmation-20261202/normal-mode-{charging,battery}/run01`.
### Common recording timing metadata for Normal-mode verification

The recording timing sidecar is now mode-neutral. Adaptive and fixed-FPS sessions both export the QPC anchor/frequency, first usable video media origin, exact stop-admission cutoff relative to that origin, pause intervals, profile, power state and build provenance to the same `.timing.json` schema. Fixed-FPS Stop captures its cutoff at the same state/admission transition used by adaptive mode; the CFR encode loop writes the sidecar after producer shutdown and its final audio boundary are known. This enables the existing independent marker verifier to score Normal-mode decoded content without inferring QPC values. The timing-sidecar unit test asserts the fixed-FPS mode, origin, cutoff and pause fields.

Validation after this change: complete local Debug and Release builds succeeded; all 429 CTest tests passed in each configuration, and the adaptive verifier self-tests passed 26/26. After adding explicit fixed-FPS mode/cutoff assertions, the focused sidecar test passed in both Debug and Release. A new hardware confirmation is still required to verify that the desktop CFR session emits a valid sidecar and that marker scoring succeeds.
### 2026-12-02 common timing sidecar and battery confirmation update

The mode-neutral timing sidecar was validated in actual desktop sessions from clean Release commit `d335aaa`. The temporary settings file was restored byte-for-byte after each run; no Windows power setting or power plan was changed. Battery preflights were above the 30% floor.

**App Power Saver (adaptive), battery:** the corrected privacy-cover runner passed full-screen coverage and all 420 workload updates; the mode and complete structured trace were verified. Encoder accounting was 425 accepted inputs / 425 outputs, with zero capture, encoder, audio, writer or drain losses. The independent VFR verifier passed full decoding, per-stream PTS/DTS order, no gaps/overlaps, 425 video / 678 AAC packets, and the common stop cutoff. All 7 visual and 7 audio markers matched; maximum decoded-content A/V offset was **29.833 ms**, within the unchanged 40 ms threshold. Maximum video sample duration was 83.317 ms. The trace exported 4,258/4,258 records with zero drops. This is one short functional battery confirmation, not sustained reliability or an energy benchmark.

**App Normal (fixed-FPS), battery:** the first updated-build attempt was rejected after an intermittent privacy-cover z-order mismatch. The runner stopped the recording immediately and preserved the artifact. A second attempt with the deterministic cover-race injection passed runner coverage and recovery. The new CFR timing sidecar was present and the verifier matched all 7 audio and visual markers, but strict media verification **failed**:

| CFR battery finding | Measured result |
| --- | ---: |
| Video / AAC packets | 870 / 680 |
| Original decoded-content marker result | 7/7 matched; 70.000 ms maximum under the original detector (marker 3) |
| Video / audio end | 14.500000 s / 14.506666 s |
| Recorded common stop cutoff | 14.4817826 s |
| Video / audio end beyond cutoff | 18.2174 ms / 24.8834 ms |
| Packet gaps, overlaps, PTS/DTS errors, decode warnings | None |

Under the original detector, this CFR run did not pass the 40 ms A/V criterion or strict stop-cutoff check. The later offline detector review below revises the marker-3 onset; the recording still fails its stop boundary. Preserve the original report and do not widen thresholds. The source has a final-pending-frame path that can submit outside the ordinary regular-frame admission gate, but the saved evidence does not prove that path caused the final timestamp overrun. The earlier intermittent approximately 320 ms audio displacement and separate sustained 720p60 battery-motion reliability issue remain open and distinct.

The adaptive battery confirmation passes, but M4.2.9 is **not closed** because the new formal Normal-mode battery verification found these failures. Next work should analyze the preserved CFR sidecar, packet timestamps, stop-transition diagnostics and marker 3 references, then make only evidence-supported corrections. No further hardware repetition is needed before that offline analysis.

### 2026-12-02 offline CFR boundary and marker-3 review

Offline review used the preserved `normal-mode-battery/run03-forced-cover-recovery` MP4, timing sidecar, workload events and controller diagnostic log. The original `media-verification.json` is unchanged. A second result, `media-verification-detector-review.json`, was written beside that evidence after a focused verifier correction.

**CFR stop boundary:** the sidecar records a 14.4817826 s media cutoff. The last five decoded video intervals start at 14.416667, 14.433333, 14.450000, 14.466667 and 14.483333 s, with nominal 16.667 ms durations. Thus the final packet starts 1.5504 ms after the cutoff and the video ends 18.2174 ms after it. Stop admission was logged at QPC 386723823446; mapping the final packet time through the recorded anchor and origin places its PTS about 0.915 ms after that logged Stop event. The cutoff precedes the Stop log by about 0.636 ms, as expected because the cutoff is captured inside the state-transition action before the later diagnostic event. The recording has 870 scheduled/accepted/output/written frames and no encoder, writer or drain losses.

The source has two plausible contributing paths: a pending CFR frame can be emitted through `final_frame_can_submit` while Stopping, outside `try_begin_regular_video_submission()`, and final audio is drained to `last_paced_pts + one_frame_interval`, not the recorded stop cutoff. The packet timeline proves a post-cutoff final sample, but the available aggregate diagnostics do not identify whether this exact sample was admitted by the final-pending path or had already passed admission before Stop. The log reports zero generated silence, so the AAC tail is not explained by silence padding. The audio mixer is flushed to the video watermark (14.500000 s); AAC packets are 21.333 ms, and the MP4 audio end at 14.506666 s includes packetization beyond that PCM watermark. This separates the demonstrated media overrun from ordinary AAC packet duration; it does not prove how many PCM samples were submitted after the authoritative cutoff. Do not treat AAC packetization as justification for video past the stop boundary.

The CFR contract is now explicit in the controller: a pending shutdown frame can only be assigned a CFR slot on or before the exact stop cutoff; an allowed final frame may finish its nominal interval, so video end may straddle the cutoff by at most one frame. Already admitted inputs still drain. Final PCM generation is capped at the exact stop cutoff; AAC may add at most one access-unit of encoded tail. No rounding of the cutoff later is allowed. Deterministic policy tests cover before/at/after a slot, capacity recovery with an unchanged cutoff, paused Stop using the frozen cutoff, and final audio watermark capping. The preserved run violates the policy because its final packet starts after the cutoff.

The last five packet intervals from the preserved recording are:

| Video PTS–end (s) | AAC PTS–end (s) |
| --- | --- |
| 14.416667–14.433334 | 14.400000–14.421333 |
| 14.433333–14.450000 | 14.421333–14.442666 |
| 14.450000–14.466667 | 14.442667–14.464000 |
| 14.466667–14.483334 | 14.464000–14.485333 |
| 14.483333–14.500000 | 14.485333–14.506666 |

The Stop cutoff is 14.4817826 s. The diagnostic `audio_packets=1450` corresponds to 1,450 mixed 10 ms PCM blocks (14.5 s total), so the submitted audio timeline also exceeded cutoff by 18.2174 ms; this is not solely AAC padding. The final AAC access unit extends the container tail to 14.506666 s, with one sample marked as discard padding. The saved aggregate log does not expose per-source PCM sample counts at Stop, so it cannot establish how much of that final PCM interval contained microphone versus loopback content.

**Marker 3:** all visual detections occur 43.291–44.293 ms after their GDI paint-completion references; this common offset is consistent across markers and GDI paint completion is not compositor presentation. The original tone detector reported marker 3 at 4.980 s because it accepted one qualifying 10 ms 1 kHz window, then joined it to a later pair across a 30 ms gap. Decoded PCM inspection confirms qualifying windows at 4.98 and 5.01–5.02 s; the latter pair is near the expected IAudioClock reference at 5.0043902 s. The detector now anchors onset at that pair, yielding 5.010 s, a +5.610 ms audio-to-source residual, and a −40.000 ms decoded audio-minus-video offset. This is the unchanged acceptance limit exactly, not margin below it. The synthetic transient regression reproduces the detector's early-onset bias; the real file does not prove whether its isolated window is AAC pre-echo or unrelated narrowband sound. No stage-resolved WASAPI/resampler trace exists for this fixed-FPS run, so rendering, capture and mixer causes cannot be apportioned.

| Marker | Visual reference (s) | Video decoded (s) | Video residual (ms) | Audio reference (s) | Audio decoded (s) | Audio residual (ms) | Audio − video (ms) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1.0065302 | 1.050 | +43.470 | 1.0043932 | 1.060 | +55.607 | +10 |
| 2 | 3.0057073 | 3.050 | +44.293 | 3.0043920 | 3.040 | +35.608 | −10 |
| 3 | 5.0058916 | 5.050 | +44.108 | 5.0043902 | 5.010 | +5.610 | −40 |
| 4 | 7.0066907 | 7.050 | +43.309 | 7.0044017 | 7.040 | +35.598 | −10 |
| 5 | 9.0067091 | 9.050 | +43.291 | 9.0043997 | 9.040 | +35.600 | −10 |
| 6 | 11.0062261 | 11.050 | +43.774 | 11.0043972 | 11.050 | +45.603 | 0 |
| 7 | 13.0060244 | 13.050 | +43.976 | 13.0043940 | 13.040 | +35.606 | −10 |

Re-run of the independent verifier after detector correction reports all 7 marker pairs and a maximum decoded-content offset of 40.000 ms, within the unchanged limit. Overall verification still fails because video and audio exceed the authoritative stop cutoff by 18.2174 ms and 24.8834 ms respectively. The preserved run therefore remains a failed recording. The earlier approximately 320 ms displacement is a separate unresolved observation; this offline review does not connect it to marker 3 or to the CFR stop defect.

Focused offline validation: `python tools/experimental/verify_adaptive_recording.py --self-test` passes 28/28. The preserved MP4 was fully decoded again with no FFmpeg warnings; packet timing and original evidence remain unchanged. Overall verification still fails the stop cutoff, as expected. Local Debug and Release C++ suites pass 432/432 after the CFR gate and audio-watermark correction. One targeted Normal-mode confirmation remains necessary before M4.2.9 closure.

### 2026-12-02 Normal-mode CFR stop-boundary confirmation

One short Release desktop run was performed on battery (62%, Windows Energy Saver off), Normal fixed-FPS, 720p60, 8 Mbps, loopback test workload, and synthetic-only covered desktop. The runner exited successfully, verified full-screen coverage (25 checks), and observed workload completion. The settings file was restored byte-for-byte to SHA-256 `947F490641110541693E1D56E6F7E218F98195C2C6745B0B5F22D658CC0D8E1F`; no Windows power setting was changed. App build provenance is clean commit `90c826c`.

The targeted CFR boundary behavior is confirmed in this run: the sidecar cutoff is 14.4619614 s, video ends at 14.466667 s (4.706 ms after cutoff, within one CFR interval), and audio ends at 14.464000 s (2.039 ms after cutoff, within the AAC tail allowance). The last admitted video start is before cutoff; six queued pending captures for the next slot at 14.466667 s were explicitly discarded, and the controller reports `stop_boundary_video_discards=6`. There were 868/868 video outputs/writes, 1,446/1,446 mixed PCM blocks accepted/written, zero drops or writer losses, continuous per-stream packet timing, full decode, and a maximum of 23.333 ms across the seven decoded A/V marker pairs.

The complete verifier still marks this run invalid because it finds an additional decoded 1 kHz segment at 11.610 s. The runner reported `audio_mode=loopback_only`, but source review showed that this option did not mute the microphone; the timing sidecar confirms microphone capture was enabled. Thus this recording confirms the CFR stop-boundary correction and A/V alignment of the seven expected pairs, but does not constitute complete marker-verification acceptance. The extra segment's source cannot be established from the mixed audio file. The local desktop runner is being corrected to mute the microphone for loopback-only tests before one confirmation retry. Preserve this run and its verifier output; do not relabel the extra tone as a false positive.

### 2026-12-02 bounded M4.2.9 acceptance

The desktop runner now mutes the microphone before workload markers for `loopback` tests and reports `microphone_muted=1`. A single corrected Normal-mode battery confirmation was run using the clean Release application from `90c826c`; Windows Energy Saver remained off, the battery was 58%, and the runner's cover/coverage checks passed. It produced one MP4 and completed Stop and teardown. Settings were restored to the same original SHA-256. The installed recorder, shortcut, Windows power settings and `main` were not changed.

Independent verification passed: 868 video packets and 678 AAC packets; strict per-stream PTS/DTS order; no gaps or overlaps; full FFmpeg decode with no timestamp warnings; all seven visual/audio marker identities present with no extras; maximum decoded-content A/V offset **13.333 ms**. Video ended at 14.466667 s against the exact 14.459274 s cutoff, a 7.393 ms final-frame-grid tail. The last video sample starts before the cutoff; five queued captures for the next slot were classified as stop-boundary discards. Audio ended at 14.464000 s, 4.726 ms after cutoff; 1,445 complete 10 ms PCM blocks ended at 14.450 s, so the remaining container tail is AAC packetization. Accounting completed with 868/868 encoder inputs accepted/outputs/writes and 1,445/1,445 PCM blocks submitted/written, zero pipeline/writer losses and successful encoder drain. The fixed-FPS stop-boundary policy is therefore accepted for this short Normal 720p60 battery profile.

The preceding unmuted run remains preserved as exploratory and invalid due to the unexpected 11.610 s tone; it was not overwritten. The earlier intermittent approximately 320 ms audio displacement did not recur in the corrected confirmation, but its root cause remains unknown and it is tracked for M5. Sustained 720p60 battery-motion reliability remains a separate M5 issue. M4.2.9 is closed as a bounded timing and desktop validation milestone, not as certification of sustained reliability or resolution of those separate issues. No long recording, energy benchmark, hosted CI or power-setting change was performed.
