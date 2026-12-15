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
| Startup cancellation, transport deadlines, reconnect, per-packet terminal accounting, safe concurrent stop | Remain separate reliability work; this pass did not redesign the network sink lifecycle |
| Actual GPU engine, SSD, battery-energy and thermal benchmark | Not measured; smoke run is not a performance campaign |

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

The implementation does not prove an end-to-end YouTube stream, archive, or audio/video synchronization over RTMPS. Unit tests cover accounting and concurrent stop, but stalled-network protocol fault injection, a UI-cancellable startup path, automatic reconnect, and hard process-level cancellation are still open. Next, capture actual MF H.264 samples and perform a real authorized YouTube test when the channel is active; then establish a clean repeated hardware baseline with GPU and disk telemetry before running the isolated encoder experiments.

## Phase 1B transport reliability update

The follow-up implementation adds:

- One atomic absolute deadline spanning RTMPS open plus FLV header writing, and another spanning accepted-queue drain, trailer writing and transport close. Individual network writes retain a 10-second operation deadline; FFmpeg `rw_timeout` is also configured. FFmpeg documents `rw_timeout` as the maximum wait for network reads/writes and its interrupt callback as the mechanism for aborting supported blocking operations ([protocol options](https://www.ffmpeg.org/ffmpeg-protocols.html), [AVIO interrupt callback](https://www.ffmpeg.org/doxygen/8.1/structAVIOInterruptCB.html)).
- Checked `avio_closep` results, explicit thread-creation errors, startup timeout reporting, and idempotent `abort()` after successful completion.
- Per-track accepted, queued, in-flight, muxed and abandoned packet counters, byte/packet high-water marks, and final reconciliation. The controller requires reconciled, fully muxed sink accounting before reporting transport finalization; diagnostics explicitly say `archive_verified=0` because YouTube archive receipt/processing is a separate state.
- Local FLV tests for successful finalization, abort accounting and concurrent finalize/abort.

The queue remains bounded to 64 MiB and 2,048 packets. At 14 Mbps, 64 MiB is about 38 seconds of compressed video before audio and packet overhead; it cannot cover long outages. `muxed` means the FFmpeg mux call succeeded locally, not that YouTube acknowledged or archived that packet. A failed stream currently stops visibly after bounded buffering is exhausted. There is no automatic reconnect or silent local-file fallback. Reconnecting without a real ingest validation could introduce a discontinuity, duplicate/split archive, or incorrect timestamps, so it remains gated on protocol fault-injection and an authorized YouTube test.

The deadlines are cooperative. FFmpeg's callback can interrupt operations that check it, but a same-process `std::thread::join()` cannot forcibly stop a protocol/close implementation that ignores cancellation. Therefore the configured deadline is not yet a hard wall-clock guarantee for every failure mode. If local fault injection demonstrates a blocking path that ignores the callback, isolate the transport in a worker process before promising a hard stop bound.

The FFmpeg-enabled sink test target now has 6 tests and passes in Debug and Release. Full local Windows results after this 1B follow-up:

| FFmpeg streaming | Configuration | Tests |
| --- | --- | ---: |
| Off | Debug | 553/553 passed |
| Off | Release | 553/553 passed |
| On | Debug | 567/567 passed |
| On | Release | 567/567 passed |

Streaming-disabled builds emitted existing C4324 aligned-queue padding warnings and a C4100 unused fallback timestamp parameter warning; no build errors occurred. No CI job or live YouTube stream was used. These are regression results, not transport performance measurements.

## Experimental backend harness preparation

The existing benchmark harness is a useful workload/resource collector, but it does not yet provide a controlled common GPU-resident input adapter for Media Foundation, oneVPL, FFmpeg D3D12VA, or native D3D12 Video Encode. The prior synthetic encoder throughput figures are therefore motivation only. `docs/GPU_BACKEND_EXPERIMENT_HARNESS_PLAN.md` defines isolated executable boundaries and the matched-input evidence required before backend comparisons. No production encoder was changed and no backend experiment is reported as run in this milestone.
