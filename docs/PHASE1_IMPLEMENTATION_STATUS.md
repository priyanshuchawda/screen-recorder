# Phase 1 implementation status

Date: 2026-12-15

Branch: `feat/youtube-cloud-recording`

Starting revision: `36dee5116a720ac2d0a3d0571417e97738ab18d8`

This note records the first targeted implementation pass against `Screen-Recorder-Blueprint.md`. The requested `Recorder-Benchmark-Kit.zip` was not present at the supplied Downloads location, so the repository's existing recording probe and benchmark runner were used. No CI configuration or workflow was changed or run.

## Implemented

- Recording destination is now an explicit `SessionController::start` input. The UI selection is authoritative. A stale `SR_YOUTUBE_RTMPS_URL` is consumed and cleared but cannot turn a Local session into a network session. Selecting YouTube without its local manual-test URL fails before recording starts; builds without the optional FFmpeg feature reject YouTube mode clearly.
- Media Foundation H.264 samples now have a declared source framing (`AnnexB` or four-byte length-prefixed). The parser no longer guesses from ambiguous bytes and rejects malformed NAL headers. The production MF H.264 route declares Annex B; Microsoft documents H.264 samples and sequence-header NAL units with Annex B start codes ([subtype documentation](https://learn.microsoft.com/vi-vn/windows/win32/medfound/video-subtype-guids), [sequence-header documentation](https://learn.microsoft.com/pl-pl/Windows/win32/medfound/mf-mt-mpeg-sequence-header-attribute)). The specific hardware MFT's emitted sample bytes have not yet been captured in a real streaming session.
- AAC retention validates the first access-unit sequence, every subsequent sequence, and PTS/duration against cumulative rational sample boundaries with one 100 ns tick tolerance. Gaps mark the retained prefix incomplete, and byte/packet capacity loss is separately reported. The AAC timestamp fallback is anchored to the mixed-audio origin and uses rational packet boundaries.
- Video MFT media-type attribute failures are checked; negotiated output subtype, dimensions and frame rate are verified. Encoder API property support/modifiability, set HRESULTs and readback are recorded instead of silently ignored. The produced stream still needs targeted inspection for each selected driver/MFT.
- Streaming startup obtains actual AAC AudioSpecificConfig from a temporary Media Foundation encoder before opening the FFmpeg output. This removes the placeholder ASC. The actual worker encoder checks that its format agrees. This adds one MFT initialization during YouTube startup; no steady-state work is added to the frame path.
- Added regressions for explicit destination policy, ambiguous H.264 length prefixes, framing mismatch, AAC missing packets, timestamp gaps, rational cadence, capacity loss and actual MF AAC packet cadence.

## Build and test evidence

Toolchain observed locally: MSVC 19.52.37032.0, Windows SDK 10.0.28000.0, Windows x64. C++23 remains enabled. Streaming-enabled and streaming-disabled configurations were built independently.

| FFmpeg streaming | Configuration | Tests |
| --- | --- | ---: |
| Off | Debug | 553/553 passed |
| Off | Release | 553/553 passed |
| On | Debug | 564/564 passed |
| On | Release | 564/564 passed |

These are local Windows results. CI/CD was neither changed nor invoked. No actual YouTube broadcast was started.

## Laptop smoke run (not a comparative baseline)

One 30-second static desktop smoke run was made on the target laptop with AC power, Windows Graphics Capture, Intel hardware Media Foundation H.264, 1280x720, 30 FPS, and a 5 Mbps target. The recording decoded successfully as H.264/AAC, duration 29.999967 seconds, size 18,846,062 bytes. It contained 900 encoded/written frames, zero missed deadline slots, zero queue drops and zero video/audio write failures. Peak sampled process private bytes were 191,311,872; peak working set was 146,608,128; process CPU time was 0.359375 s (0.097% normalized across logical processors). Battery remained at the same reported 80% during this short AC run.

The benchmark's provenance gate intentionally marked the run unsuccessful because the working tree was dirty. The media and recorder checks passed, but this run is not a clean-build comparison and must not be presented as a before/after performance improvement. The static workload changed once, so 1 captured frame and subsequent CFR duplicates are expected for this scenario. Silent AAC packets were present because the mixer produces silence with disabled audio sources.

The harness reports per-process CPU/memory, counters, PTS and decode validation, and process-local DXGI memory. It does not measure GPU engine utilization, physical SSD bytes/latency, battery energy, thermal behavior, or calibrated end-to-end audio/video offset. Those require paired ETW/GPUView or sensor capture and dedicated marker workloads. The MP4 byte size above is not a measurement of physical SSD writes.

## Phase 1 optimization inventory

| Area | Status |
| --- | --- |
| Explicit destination and local-network isolation | Implemented and unit-tested; actual local-only benchmark ran with no stream selected |
| H.264 source-framing contract and NAL validation | Implemented and unit-tested; verify emitted hardware MFT samples during a later authorized stream |
| AAC retention continuity and timestamp cadence | Implemented and unit-tested |
| Encoder media-type HRESULTs and negotiated output readback | Implemented; actual per-MFT property/bitstream characterization remains |
| AAC configuration preflight before RTMPS open | Implemented; FFmpeg-on tests passed; no network open/live broadcast tested |
| Startup cancellation | Asynchronous/cancellable UI path implemented; local stalled-handshake cancellation test passes. UI interaction itself has not yet been exercised end-to-end. |
| Transport deadlines and per-packet terminal accounting | Implemented and locally fault-tested for stalled/disconnected startup and cancellation; same-process deadlines remain cooperative. |
| Mid-stream failure injection | Verified with a local RTMP listener reset; sink fails visibly and packet accounting reconciles. |
| Reconnect, outage replay, keyframe/header recovery | Local reconnect is implemented. A later 20-second loopback test resumed and decoded output, but the restarted receiver decoded 480 of 600 source frames; recovery is not lossless. |
| Actual GPU engine, SSD, battery-energy and thermal benchmark | Not measured; smoke run is not a performance campaign |

## Cross-workstream follow-up (2026-12-15)

The merged `main` revision `8295664` includes the shared D3D11/D3D12 producer
fence experiment. The WGC-to-native-D3D12 probe remains serial: the capture
loop calls `WaitForEncodedFrame` before it submits another frame. A safe
multi-frame pipeline requires independent input leases, allocators, bitstream
and metadata resources, ordered DPB updates, and per-slot completion tracking;
no asynchronous slot implementation or promotion to the production encoder
has been made.

The latest local 1080p results from the fence experiment were 26.23 unique FPS
at a 30 FPS target and 58.44 unique FPS at a 60 FPS target. The 60 FPS run
decoded 900/900 frames from its own run. These were not a matched before/after
comparison against Media Foundation and do not include camera or audio.

The cloud recovery harness was updated to count source and restarted-receiver
frames. In a 20-second 720p30 local RTMP test, the source had 600 video frames;
after one listener interruption and reconnect, the restarted listener decoded
480. The sink reported 600 accepted, 598 locally muxed and 2 abandoned video
packets, plus 939 accepted, 937 locally muxed and 2 abandoned audio packets.
Local mux accounting is not proof of remote receipt. Frame identity, duplicate
ordering, audio continuity and A/V synchronization across the interruption
remain unverified.

The ASR worker now defaults to English and can atomically export TXT and
structured JSON, plus SRT/VTT only when all chunks have validated forced
alignment. The local Python test suite passed 12/12 via `uv`. One 15.05-second
public English sample ran on the installed Iris Xe OpenVINO GPU in 9.75 seconds
of inference and produced non-empty TXT/JSON files. This is a worker test, not
automatic desktop-app integration or an accuracy benchmark. The application
still does not decode its retained AAC snapshot or launch the ASR worker after
stop.

The camera overlay still requests RGB32 and copies camera samples to a CPU
bitmap for its GDI preview. No GPU-native camera path has been implemented or
measured. The installed machine's FFmpeg 9.1 full build exposes D3D12VA
H.264/HEVC encoders, QSV encoders, D3D12VA hardware acceleration and
`scale_d3d12`; direct import of WGC-derived surfaces into FFmpeg frames remains
unverified. This installation is only a local experiment reference, not the
project's pinned LGPL runtime.

## Experiment boundaries for next-generation paths

Keep the production Media Foundation H.264 path as the control. The smallest useful experiment harness should consume the same recorded GPU-resident D3D11 inputs and fixed CFR schedule, report any cross-device/import/copy path, and write separate outputs. Do not add a production abstraction until at least two implementations need it.

1. **Intel oneVPL:** separate local adapter; compare shared D3D11 surface and any required copy mode against MF at the same resolution, frame rate, target bitrate/quality, GOP and latency. Record actual API property readback, device LUID, output quality, latency and energy.
2. **FFmpeg D3D12VA:** first test whether the same-adapter D3D11 resources can be imported without a costly readback or copy. Count synchronization and bridge work. Promote native D3D12 encode only if this path exposes a concrete limitation.
3. **Native D3D12 Video Encode:** independent experimental backend, with explicit resource lifetime, encode/resolve completion, bitstream metadata and device-loss handling. No replacement of the MF control without equivalent decode, CFR, A/V, stability and power evidence.
4. **HEVC:** isolated codec comparison at equal measured bitrate and matched text/UI quality, including moving and held text, playback compatibility and YouTube support. Do not infer a win from throughput alone.
5. **Intel VPP, D3D12 Video Processing, HLSL compute:** compare each stage against current D3D11 processing on identical inputs and output geometry/color metadata. Count GPU copies, engine utilization, quality and battery power; fuse compute only if it removes real work without text/color regressions.
6. **Adaptive capture:** retain the existing CFR output as the acceptance control. Validate static, caret, cursor, video, animation, resize, pause and resume behavior; require decoded output and timing markers to prove no stale or missed visual changes.

For comparisons, freeze the driver/build, power mode, source content, resolution/FPS, codec profile, bitrate, GOP, audio workload and run length. Prewarm each backend, perform repeated trials on AC and battery, and report variability, P50/P95/P99 latency, dropped/missed slots, quality, CPU/GPU engines, memory, SSD writes, A/V offset and battery energy. Separate setup and drain from steady state.

## Remaining issues and next milestone

The implementation does not prove an end-to-end YouTube stream, archive, or audio/video synchronization over RTMPS. Stalled/disconnected startup, cancellation, local RTMP reconnect and keyframe restart have local fault coverage; see the detailed Phase 1B update below. Remote archive completeness, process-level hard cancellation, UI automation and long/repeated outage testing remain open. Raw Media Foundation output has been inspected directly: the tested Intel Quick Sync H.264 sample begins with Annex-B start codes and contains AUD/SPS/PPS/SEI. This supports packetizer framing for that configuration, but alternate configurations still need inspection. Perform an authorized YouTube test when permitted. Continue GPU-resident encoder comparisons with matched input and GPU/SSD/power telemetry before considering backend changes.

## Phase 1B transport reliability update

The follow-up implementation adds:

- One atomic absolute deadline spanning RTMPS open plus FLV header writing, and another spanning accepted-queue drain, trailer writing and transport close. Individual network writes retain a 10-second operation deadline; FFmpeg `rw_timeout` is also configured. FFmpeg documents `rw_timeout` as the maximum wait for network reads/writes and its interrupt callback as the mechanism for aborting supported blocking operations ([protocol options](https://www.ffmpeg.org/ffmpeg-protocols.html), [AVIO interrupt callback](https://www.ffmpeg.org/doxygen/8.1/structAVIOInterruptCB.html)).
- Checked `avio_closep` results, explicit thread-creation errors, startup timeout reporting, and idempotent `abort()` after successful completion.
- Per-track accepted, queued, in-flight, muxed and abandoned packet counters, byte/packet high-water marks, and final reconciliation. The controller requires reconciled, fully muxed sink accounting before reporting transport finalization; diagnostics explicitly say `archive_verified=0` because YouTube archive receipt/processing is a separate state.
- Local FLV tests for successful finalization, abort accounting and concurrent finalize/abort.

The queue remains bounded to 64 MiB and 2,048 packets. At 14 Mbps, 64 MiB is about 38 seconds of compressed video before audio and packet overhead; it cannot cover long outages. `muxed` means the FFmpeg mux call succeeded locally, not that YouTube acknowledged or archived that packet. The sink now retries a failed connection up to eight times with 500 ms exponential backoff capped at 4 seconds. It retains accepted compressed packets in the existing byte-bounded queue, recreates the FLV context (including codec configuration), then resumes at the next queued H.264 keyframe. Packets earlier than that restart point are counted abandoned; audio access units overlapping the keyframe are retained. If the queue reaches its cap, submission returns backpressure and the controller reports recording loss; there is no silent local-file fallback. The FFmpeg FIFO pseudo-muxer was evaluated but not used: its documented queue limit is packet-count based and its asynchronous write return does not expose the per-packet terminal accounting this sink requires. See [FFmpeg FIFO documentation](https://ffmpeg.org/ffmpeg-formats.html#fifo).

The deadlines are cooperative. FFmpeg's callback can interrupt operations that check it, but a same-process `std::thread::join()` cannot forcibly stop a protocol/close implementation that ignores cancellation. Therefore the configured deadline is not yet a hard wall-clock guarantee for every failure mode. If local fault injection demonstrates a blocking path that ignores the callback, isolate the transport in a worker process before promising a hard stop bound.

The FFmpeg-enabled sink test target now has 9 tests, including a local stalled RTMP handshake, an immediate peer disconnect, and a non-joining cancellation request during handshake. All three fault-injection cases pass. The desktop YouTube start path now runs on a worker; Stop requests cancellation while the UI remains responsive, and closing the window waits for bounded cooperative startup cancellation. Session startup has an exception rollback guard so an allocation/setup exception does not leave the state machine recording. These UI interactions have been compiled but not exercised with a live UI automation test.

An actual local Media Foundation recording was inspected on the laptop (Release build, AC, Intel Iris Xe, Intel Quick Sync H.264 MFT, 1920x1080 at 30 FPS, requested 8 Mbps, 15 seconds, no audio sources, static fine-text desktop). The MFT negotiated H.264 Main, 1920x1080, 30/1, 8,000,000 bps; encoder property set/readback succeeded for bitrate, low latency, B frames and the requested local GOP. The produced MP4 was 14.999967 seconds, 450 frames, 7,464,172 bps average, H.264 Main, level 4.0, 53-byte codec extradata; FFmpeg `trace_headers` found SPS, PPS and IDR NAL units, and keyframes occurred once per second for this local profile. The run had 0 missed deadline slots, 0 dropped frames, 0 queue drops, 0 encoder errors and a complete drain. Peak sampled working set was 146 MiB and private bytes 204 MiB; this single static-content smoke test is not a comparative benchmark. A separate raw MFT sample inspection has since confirmed Annex-B start codes and AUD/SPS/PPS/SEI in the tested H.264 configuration. No YouTube connection or broadcast was made.

The FFmpeg-enabled and disabled Windows configurations were rebuilt in Debug and Release after these changes. Direct execution of all test executables yielded:

| FFmpeg streaming | Configuration | Tests |
| --- | --- | ---: |
| Off | Debug | 553/553 passed |
| Off | Release | 553/553 passed |
| On | Debug | 570/570 passed |
| On | Release | 570/570 passed |

Streaming-disabled builds emitted existing C4324 aligned-queue padding warnings and a C4100 unused fallback timestamp parameter warning; no build errors occurred. No CI job or live YouTube stream was used. These are regression results, not transport performance measurements. Totals are from the test executables present in this checkout and differ by one from the preceding report; each current executable exited successfully.

The local startup fault tests use an in-process loopback RTMP peer that stalls or disconnects during handshake. They verify the configured cooperative startup deadline, prompt failure, accounting reconciliation and cancellation without caller-thread joining. `tests/manual/run_rtmp_midstream_disconnect.ps1` still checks fail-visible behavior with reconnect disabled by terminating the listener. New `tests/manual/run_rtmp_reconnect.ps1` exercises recovery: on a 30-second paced H.264/AAC stream, the local listener was killed after 6 seconds and restarted 3 seconds later on the same port. The sender made two reconnect attempts, one succeeded; counters reconciled (900 video accepted, 898 muxed, 2 abandoned; 1,408 audio accepted, 1,404 muxed, 4 abandoned). The restarted listener finalized an FLV containing 720 decodable H.264 frames. The AAC priming timestamp is normalized with a common A/V offset. This verifies local RTMP recovery, codec header restoration, keyframe restart and packet accounting. It does not exercise RTMPS/TLS, YouTube acceptance of a reconnected session, or archive continuity/completeness. The memory buffer is the existing 64 MiB queue, not a separate RAM copy.

Recovery state is surfaced in sink snapshots (`reconnecting`, attempt and success counters). The destination URL remains in memory only while the active sink may reconnect, is never logged, and is erased after finalize or abort. Retry exhaustion abandons the remaining bounded queue and reports failure; cancellation interrupts retry waits and transport operations cooperatively. The queue cap and packet counters bound and account for accepted data, but backpressure submissions are not accepted and the production cloud-only controller reports loss instead of promising indefinite outage retention.

The localhost recovery verification was repeated after the final implementation: the restarted receiver's 720-frame H.264 output was checked with `ffprobe -count_frames` and fully decoded by FFmpeg. A separate retries-disabled run still failed visibly on listener termination (180 video accepted, 179 muxed, 1 abandoned; 281 audio accepted, 280 muxed, 1 abandoned; accounting reconciled). The full current Release CTest suites passed: FFmpeg-enabled 570/570 and FFmpeg-disabled 553/553. Existing aligned-queue C4324 warnings remain; the disabled build also reports the existing unused fallback timestamp C4100 warning. No CI/CD or YouTube broadcast was run.

## Experimental backend harness preparation

`tools/experimental/Invoke-GpuEncoderProbe.ps1` now runs isolated FFmpeg D3D12VA and QSV (FFmpeg built with libvpl) H.264/HEVC encode/decode trials on the Iris Xe. At 1080p30, three alternating-order synthetic trials per mode all produced 300 decoded frames; medians are in `docs/GPU_BACKEND_EXPERIMENT_HARNESS_PLAN.md`. A single 1080p60 feasibility pass also succeeded for all four modes (300 frames decoded): H.264 D3D12VA 247.19 FPS, HEVC D3D12VA 122.13 FPS, H.264 QSV 160.44 FPS and HEVC QSV 105.23 FPS. These numbers measure CPU-generated frames uploaded to the GPU, one run per 60 FPS mode, backend-specific controls and synthetic decode validation. They are not matched-quality results and do not justify replacing MF. They exclude WGC interop, the real-time capture path, GPU engine utilization, power, thermals, multi-hour operation, audio/video synchronization and YouTube archive quality. JSON and logs are preserved under `%TEMP%`; generated media was removed after decode and frame-count verification. This is not a native D3D12 Video API integration and the FFmpeg QSV path is not a standalone oneVPL integration.

### GPU-resident and D3D12 feasibility follow-up (2026-12-15)

The opt-in `gpu_resident_capture_mf_probe` feeds actual WGC D3D11 NV12 surfaces from the recorder's pool directly to the production MF Quick Sync encoder. A 10-second static 720p30 run submitted and encoded 38 samples with zero reported drops; static input makes this a path smoke test, not a cadence/performance result. A 12.4-second dynamic 1080p30 scrolling workload captured/submitted/encoded 310 samples with zero capture or queue drops, but produced about 25 FPS rather than requested real-time 30 FPS. Mean/max CPU-side encoder submission was 36/119 microseconds, and leased-surface high-water was one. No media file or network output was created. This establishes the actual GPU-resident capture-to-MF path, but not the common deterministic replay fixture or a matched backend comparison.

The D3D11/D3D12 feasibility probe created a 1920x1080 NV12 D3D11 texture with a shared NT handle, imported it into D3D12, and completed a shared fence exchange (D3D11 signal 1, D3D12 wait 1/signal 2) without copying. The production capture pool was later made optionally shareable for an isolated experiment; ordinary production initialization continues using non-shared surfaces. Native D3D12 Video profile, input-format, combined-support and object-creation checks are covered by the 2026-12-15 follow-up below.

Raw output from the tested Media Foundation Intel Quick Sync H.264 configuration begins with Annex-B start codes and contains AUD, SPS, PPS and SEI NAL units. This direct IMFSample observation supports the packetizer's Annex-B setting for this configuration.

### CBR retest

The earlier D3D12VA H.264 CBR failure was not reproduced with FFmpeg 9.1 when explicitly requesting `-rc_mode CBR -b:v 8M -maxrate 8M -bufsize 16M -g 60 -bf 0`. A 120-frame 1080p30 H.264 output fully decoded at 8.304 Mbps. One short 1080p30 four-backend CBR pilot also decoded all outputs: D3D12VA H.264/HEVC were 211.81/199.71 FPS at 8.304/8.497 Mbps; QSV H.264/HEVC were 80.44/69.91 FPS at 9.298/9.224 Mbps. This was a single short trial per backend, synthetic CPU frames, backend-specific controls, no visual quality matching, and short duration; above-target rates require longer measurements. The previous driver/configuration failure is therefore not a current general limitation, but exact bitrate control is not established.

The installed oneAPI tree did not contain native oneVPL development headers or dispatcher SDK; FFmpeg has a `--enable-libvpl` QSV path, but no native oneVPL adapter was built and no SDK was downloaded.

### Native D3D12 encoder follow-up (2026-12-15)

The prior HEVC `CODEC_CONFIGURATION_NOT_SUPPORTED` result came from probing combinations that omitted codec flags the driver reported as supported. The probe now transfers the selected candidate's returned HEVC capabilities into the actual combined configuration, following FFmpeg 9.0's D3D12VA HEVC setup (AMP, SAO, loop-filter-across-slices and transform-skip flags). On the Iris Xe, 1920x1080 CBR combined support now passes with validation flags zero for HEVC Main/NV12 and Main10/P010 at both 30 and 60 FPS. At 30 FPS, resource-requirement queries and `CreateVideoEncoder`/`CreateVideoEncoderHeap` also succeeded for both HEVC profiles. These results establish API configuration and object creation only, not HEVC bitstream output. H.264 Main/High combined support remains successful at 30/60 FPS; H.264 encoder and heap creation remain successful.

An isolated reference prototype was built and run from upstream `artemiuzzz/DX12VideoEncoding` revision `858d0f2bd3a2f95d90fe388537302e6bcedf3d67`. Its source, reproduction runner, build instructions and local deviations are preserved under `tools/experimental/d3d12_native_reference/`. It uses MSVC 14.52 and Windows SDK 10.0.28000.0, with no FFmpeg build dependency. The sample's B-frame configuration failed during command-list close with `E_INVALIDARG`. With B-frames disabled and a 60-frame IDR interval, the runner encoded 120 synthetic 1080p NV12 frames to raw Annex-B H.264; FFprobe and a full FFmpeg decode confirmed 120 frames.

The isolated `wgc_native_d3d12_probe` uses the recorder's actual WGC capture and D3D11 video-processor pool, imports its 18 shareable NV12 surfaces into the same-adapter D3D12 device, and gives those GPU resources directly to the native D3D12 H.264 encoder. On 2026-12-15, the prototype replaced its per-frame CPU-polled D3D11 event query with a shared D3D11/D3D12 fence: D3D11 signals after video-processor work and the D3D12 encode queue waits on that value. Microsoft's API contract states that D3D11 context `Signal` occurs after prior work and supports D3D11/D3D12 interop ([Microsoft Learn](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_3/nf-d3d11_3-id3d11devicecontext4-signal)). This keeps producer synchronization on the GPU and adds only a fence value to the experimental frame metadata; normal capture does not configure or signal the fence.

A Release motion run used the existing generated full-screen workload (60 updates/sec; 1,200/1,200 updates painted over 20 seconds) on the Intel Iris Xe and Balanced power plan. At a 1080p30 capture target, it captured/submitted/encoded 360/360/360 frames, with zero capture or queue drops. The 360-frame source PTS span was 13.682 s (26.23 unique frames/sec); wall time was 13.707 s. Stage averages were 0.482 ms D3D11 conversion submission, 0.024 ms texture import lookup, 1.010 ms encoder submission, 7.334 ms blocking encoded-output wait and 0.066 ms buffered file write. FFprobe reported H.264 Main, 1920x1080 and 360 frames; full FFmpeg decoding completed.

A separate longer Release run used the same generated 60-update/sec motion workload at a 1080p60 capture target. The workload painted all 1,200 scheduled updates over 20 seconds. The native path captured/submitted/encoded 900/900/900 frames over 15.410 s, for 58.44 unique frames/sec from source PTS, with zero capture drops, queue drops or cadence rejections. WGC reported MinUpdateInterval support and that the 60 FPS interval was applied. Stage averages were 0.467 ms D3D11 conversion submission, 0.011 ms imported-texture lookup, 0.851 ms encoder submission, 6.285 ms blocking output wait and 0.047 ms buffered file write. FFprobe reported H.264 Main, 1920x1080 and 900 frames; a full FFmpeg decode completed. The compressed test bitstream was written under TEMP. This establishes near-60 FPS experimental H.264 encoding of GPU-resident desktop surfaces under this 20-second motion workload; it does not establish production behavior, audio/video sync, long-run thermal stability, matched quality against Media Foundation, or streaming readiness.

The 1080p30 motion run remains below its 30 FPS unique-frame target. The earlier 8.2 FPS run used a mostly static desktop and a CPU event-query wait, so neither is a matched A/B comparison. The remaining 30 FPS shortfall needs a focused capture/serial-pipeline investigation; the output wait alone is not evidence that the hardware encoder is the bottleneck. The probe accepts optional frame-count and target-FPS arguments and reports WGC interval support, first-frame delay, source PTS cadence and per-stage timing. This remains experimental; Media Foundation is still the production backend.

The complete current local CTest matrix was rerun after preserving the reference: FFmpeg-disabled Debug and Release passed 553/553 each; FFmpeg-enabled Debug and Release passed 570/570 each (2246 test executions total). The local RTMP midstream disconnect script was also rerun against a local FFmpeg listener; it killed the listener after 6 seconds, observed a visible sender failure, and reconciled accounting (169 video accepted / 168 muxed / 1 abandoned; 264 audio accepted / 264 muxed / 0 abandoned). This verifies local failure detection only.

Bounded reconnect, replay of queued compressed packets and keyframe-aware restart are implemented in the FFmpeg sink. The local listener restart test decoded 720 frames from the restarted listener, but it does not prove that all source frames survived across both listener generations. Per-packet `muxed` means the FFmpeg mux/write call accepted a packet; RTMP provides no packet-level remote delivery acknowledgement here, so it must not be interpreted as YouTube receipt. The current reconnect queue defaults to 64 MiB and 2,048 packets; accepted data is bounded/accounted, while submissions that exceed either limit are rejected and reported as loss. The configured retry budget is finite and cancellation remains cooperative. RTMPS/TLS, YouTube auto-stop behavior, real archive continuity, audio/video sync over a reconnect, and long/repeated outage soak tests remain open. No YouTube broadcast was started. No CI/CD workflow was changed or run, and no changes were pushed.

### Matched WGC motion-capture spot check (2026-12-15)

Using the same generated full-screen motion workload (60 scheduled updates/sec, 1,320/1,320 paints over 22 seconds), 1920x1080 capture, Intel Iris Xe and rebuilt Release probes, one exploratory run per configuration produced:

| Backend / target | Captured or encoded | Elapsed | Reported unique/output rate | Capture/queue drops |
| --- | ---: | ---: | ---: | ---: |
| Media Foundation / 30 FPS | 396 captured, 396 output | 15.033 s | 26 output FPS | 0 / 0 |
| Native D3D12 / 30 FPS | 450 captured, submitted and encoded | 16.694 s | 26 encoded FPS; source PTS span 16.665 s (26.94 unique FPS) | 0 / 0 |
| Media Foundation / 60 FPS | 883 captured, 883 output | 15.023 s | 58 output FPS | 0 / 0 |
| Native D3D12 / 60 FPS | 900-frame bitstream | probe timing output was not captured | not measured in this run | not established |

All three timed bitstreams were fully decodable; the native 60 FPS bitstream also decoded all 900 frames. The workload itself generated every scheduled update with no missed paint deadlines. This single-trial spot check suggests that the shared 1080p30 shortfall is before or at unique-frame acquisition/scheduling rather than proof of an encoder throughput limit. It does not isolate WGC cadence from probe timing, and the Native D3D12 60 FPS output has no recoverable timing metric in this run. These are exploratory observations, not a matched performance conclusion: no repeated/alternated trials, CPU/GPU counters, power mode, thermals, or quality-matched bitrate comparison were captured. Do not infer a backend winner from these data.
