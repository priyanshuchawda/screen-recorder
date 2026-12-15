# GPU backend experiment harness plan

Status: isolated FFmpeg probe implemented; synthetic capability/throughput pilot run. This is not a production backend.

## Goal and isolation

Compare experimental GPU processing and encoding paths against the existing Media Foundation (MF) production path without linking experiments into `ScreenRecorder.exe` or changing its encoder selection. Experimental targets must be opt-in, separate executables, off by default, and must emit raw run artifacts outside the repository. No CI workflow is part of this plan.

The existing benchmark runner under `tools/benchmark/` supplies deterministic static, scrolling, motion, cursor, and fine-text workloads plus process/resource sampling and media validation. `tools/experimental/Invoke-GpuEncoderProbe.ps1` is now a separate FFmpeg encoder capability probe. It uses the installed FFmpeg executable, writes output to a unique system-temp run directory, verifies each encoded file with FFprobe and a full decode, retains logs and JSON evidence, and removes the generated MP4s after verification unless `-KeepMedia` is supplied. It does not change PATH or enter the production build.

## Shared input and output contract

First harness milestone: a deterministic frame source produces the same timestamped BGRA/NV12 frames and audio marker timeline to each backend. Where the backend accepts D3D11 textures, reuse the same device and texture pool. A backend that requires an upload, cross-device bridge, readback, or format conversion must report each copy and its cost; it cannot hide setup work outside the measured interval. Record device and adapter LUIDs and reject cross-adapter comparisons unless that transfer is the experiment.

Every adapter reports a common JSON result: backend/driver/runtime versions, adapter LUID, input dimensions/FPS, codec/profile/bitrate/GOP, configuration requested and read back, first-output and steady-state latency, CPU time, GPU Video Encode/Video Processing/Compute utilization where measurable, memory, copies, accepted/output/missed/dropped frame counts, output timestamps, output bytes, decode status, and run errors. The runner retains media, JSON, logs and resource samples per trial.

Run the MF control and candidate with identical input frames, audio, output dimensions, target bitrate, GOP, duration and power mode. Prewarm separately; include initialize, steady-state, drain and total wall time separately. Repeat alternating trials and report median/range plus P50/P95/P99 latency. Use static, fine text/equations, scrolling, continuous motion, and camera-overlay workloads. Validate decoded frames and A/V markers; throughput alone is not an acceptance result.

## Isolated candidates and gates

| Experiment | Boundary | Initial feasibility question | Promotion gate |
| --- | --- | --- | --- |
| Intel oneVPL H.264/HEVC | Separate `onevpl_encoder_probe` executable and adapter; do not link production controller | Can oneVPL import the same D3D11 surfaces on Iris Xe, enumerate the intended implementation, and report requested properties? | Correct decode, cadence, A/V timing and quality with lower measured cost or a needed capability absent from MF |
| FFmpeg D3D12VA | Separate FFmpeg probe executable/process | Can FFmpeg's D3D12VA H.264/HEVC encoder consume GPU frames without readback/cross-adapter copies for this device and workload? | Verified zero/known bridge copies, correct output and repeatable end-to-end benefit |
| Native D3D12 Video Encode | Standalone Windows SDK sample-derived executable | Does the Intel driver expose the required encode profile and resource support, and can WGC D3D11 textures cross the API boundary efficiently? | Full resource lifetime/device-loss handling plus quality, synchronization, reliability and power parity against MF |
| HEVC | Codec mode within each supported candidate harness, separate output files | Does HEVC improve readable text/equations or file/stream quality at equal measured bitrate on target playback? | Tested archive compatibility, quality improvement and no unacceptable latency/power/resource regression |
| Intel VPP / D3D12 Video Processing / HLSL | Separate processing-only probes before encoder integration | Which operation is actually accelerated, and does it remove CPU work or a copy while preserving color/chroma and text detail? | Identical geometry/color metadata and measurable whole-pipeline benefit; no visual/timing regression |
| Adaptive capture | Existing adaptive workload harness, separate from encoder comparisons | Are static regions skipped without stale cursor/caret/text/video changes or timestamp gaps? | Decoded marker correctness across static, animation, cursor, resize, pause and resume; CFR remains control |

## Initial local synthetic encoder pilot

On 2026-12-15, FFmpeg 9.1 (`--enable-libvpl`, GPL full build used as a local tool only) ran 3 alternating-order trials per encoder on the Iris Xe adapter `8086:46a8`. Each trial encoded and decoded 300 generated 1920x1080, 30 FPS `testsrc2` frames, requested 8 Mbps, two-second GOP, Main profile and no B frames. Frames originate in the CPU filter graph and are uploaded to the GPU. Rate-control and quality/preset settings remain backend-specific, so these results are feasibility/throughput evidence only.

| Encoder | Median throughput (FPS) | Trial range | Median process CPU (s) | Max process working set |
| --- | ---: | ---: | ---: | ---: |
| D3D12VA H.264 | 224.46 | 213.57–234.12 | 2.95 | 152,084,480 bytes |
| D3D12VA HEVC | 261.75 | 256.71–289.03 | 2.20 | 185,647,104 bytes |
| QSV/oneVPL H.264 | 160.02 | 156.05–171.62 | 3.25 | 235,466,752 bytes |
| QSV/oneVPL HEVC | 143.32 | 132.44–147.10 | 3.08 | 272,752,640 bytes |

All 12 outputs reported 300 frames and passed FFprobe plus full decode. The run JSON/logs are preserved under `%TEMP%\ScreenRecorder-GPU-Experiments\run-20261215-133158-811-64b917ad`; generated MP4s were removed after hashes, sizes and decode checks were recorded. An earlier forced H.264 D3D12VA CBR/max-rate/buffer attempt failed with `No bytes were written to encoded bitstream` / `Invalid argument`. A later controlled retest with the installed FFmpeg 9.1 command-line encoder and explicit `-rc_mode CBR -b:v 8M -maxrate 8M -bufsize 16M -g 60 -bf 0` encoded and fully decoded a 1080p30 H.264 stream. A 120-frame run reported 8.304 Mbps; this short sample is 3.8% above the nominal target and does not establish long-run rate accuracy. A single alternating-order 120-frame CBR pilot on 2026-12-15 also decoded all four backends: D3D12VA H.264 211.81 FPS / 8.304 Mbps, D3D12VA HEVC 199.71 FPS / 8.497 Mbps, QSV H.264 80.44 FPS / 9.298 Mbps, and QSV HEVC 69.91 FPS / 9.224 Mbps. It used synthetic CPU frames, backend-specific rate control, one short trial per backend and no matched-quality evaluation. Thus the prior failure is not reproduced with this explicit configuration, but rate control and visual quality still need longer, equivalent tests. Microsoft documents D3D12 video encode as a Windows 11 feature with H.264 and HEVC support, and FFmpeg implements D3D12VA encoders as distinct codec backends ([Microsoft feature overview](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/video-encoding-d3d12), [FFmpeg D3D12VA encoder source](https://www.ffmpeg.org/doxygen/trunk/d3d12va__encode_8c_source.html)).

This pilot does **not** compare matched perceptual quality or the production WGC/Direct3D texture path. It does not measure GPU engine utilization, memory bandwidth, energy, battery, temperature, live frame pacing, audio, SSD traffic from the app, or YouTube archive quality. The very short generated workload cannot justify switching the production encoder. The QSV build has FFmpeg's `--enable-libvpl` option and selected the same Intel adapter, but a separate native oneVPL executable and device/feature report remain future work. The device/runtime association is consistent with Intel's oneVPL deployment model ([oneVPL installation guide](https://www.intel.com/content/www/us/en/developer/articles/guide/onevpl-installation-guide.html)).

## 1080p60 feasibility spot check

A separate single-trial run used the same 300-frame synthetic input at 1920x1080 and 60 FPS. All outputs decoded and reported 300 frames. Throughput was 247.19 FPS (D3D12VA H.264), 122.13 FPS (D3D12VA HEVC), 160.44 FPS (QSV H.264), and 105.23 FPS (QSV HEVC). This confirms the installed FFmpeg/driver path can produce decodable 60 FPS-profile output in this short synthetic probe. It is one trial per backend, not a reliable speed ranking. Artifacts and logs are under `%TEMP%\ScreenRecorder-GPU-Experiments-1080p60\run-20261215-135429-644-a38d6737`; generated MP4s were removed after inspection.

## GPU-resident feasibility probes (2026-12-15)

The isolated `gpu_resident_capture_mf_probe` uses actual Windows Graphics Capture output, the recorder's D3D11 NV12 surface pool, and the production Media Foundation Quick Sync encoder. It creates no media file and does not initialize RTMPS. A 10-second static 720p30 run observed 38 captured/submitted/output samples and zero drops; this is a path smoke test, not a cadence or performance result because the desktop was static. A 12.4-second dynamic 1080p30 scrolling workload observed 310 captured, 310 submitted, and 310 encoded samples, with zero capture/queue drops; output was approximately 25 FPS, lower than the requested 30 FPS. The workload updated 373 times, so this run is a useful real-text feasibility check but does not demonstrate real-time 1080p30. The probe reported a 36 microsecond average and 119 microsecond maximum encoder submission time, one leased surface at high-water, and a successful drain. These CPU submission timings do not measure GPU execution time.

`d3d11_d3d12_shared_texture_probe` successfully created a same-adapter 1920x1080 NV12 D3D11 texture with a shared NT handle, imported it into D3D12, and transferred completion using a shared fence (D3D11 signal 1, D3D12 wait 1/signal 2). It performed no copy and no encoding. The current production capture pool does not mark its NV12 surfaces shareable, so direct import of those existing resources is not established; a separate shareable resource/copy or a production pool change would be needed. The D3D12 capability probe reports H.264 and the CBR, VBR, CQP, QVBR and absolute-QP-map feature queries as supported. The driver raises a structured exception when queried for H.264 NV12 input-format support; the probe catches that fault and stops safely. This leaves native D3D12 encode input compatibility unresolved despite the successful generic shared-texture test.

The first raw Media Foundation H.264 output sample was also inspected from a local Quick Sync session: it begins with Annex-B start codes and contains AUD, SPS, PPS and SEI NAL units before the first keyframe. This is direct sample evidence supporting the packetizer's Annex-B framing for the tested encoder/configuration; H.264 packetizer regression tests remain the contract for alternate implementations/configurations.

## Implementation order

1. Add an off-by-default CMake option for experimental harness targets only after confirming required SDK/runtime availability on the local machine.
2. Build the common deterministic GPU input fixture and MF control adapter; validate artifact schema and decoded output first.
3. Add one candidate at a time, starting with the backend that can import the existing D3D11 textures without introducing a CPU copy. Keep candidate code under an experimental source subtree.
4. Add fault/device-loss and cleanup probes before long-run tests.
5. Run matched trials on this laptop, then compare results with the same provenance and integrity checks as the existing benchmark kit.
6. Propose production integration only after the full evidence gate passes; production continues to use MF until then.

## Current limitations

The isolated probes now include real WGC D3D11 surfaces entering the production MF encoder, a D3D12 encoder capability inventory, and generic D3D11-to-D3D12 shared NV12 texture/fence interoperability. There is not yet a common deterministic GPU-resident fixture replayed to both the MF control and candidate encoder, nor a native oneVPL or native D3D12 Video Encode implementation. The WGC→MF probe and synthetic FFmpeg encoder probes are separate paths. Synthetic FPS numbers use backend-specific settings and are not matched comparative quality evidence. SDK/runtime presence, full resource support, GPU engine counters, power and thermal telemetry remain outstanding.

The machine has FFmpeg built with `--enable-libvpl`, but the oneAPI installation does not contain the oneVPL development headers/dispatcher SDK. The FFmpeg QSV encoder path therefore remains the only oneVPL-related experiment; a native oneVPL target needs the SDK installed or an explicitly approved package source. No package was downloaded for this milestone.

## Local RTMP midstream disconnect reproducer

`tests/manual/ffmpeg_packet_passthrough_probe` now supports `--pace-realtime`. It normalizes negative AAC priming timestamps by applying one common nonnegative offset to every audio/video PTS and DTS, preserving their relative timeline. With a local FFmpeg RTMP listener, a 20-second H.264/AAC file completed remuxing with 600 video and 939 audio packets. In a second run the listener process was terminated after about six seconds; the sender detected the socket failure, returned exit code 9, and reported 459 packets accepted across both tracks, of which 458 were muxed and one abandoned. Per-track terminal accounting reconciled. This verifies visible failure and sink accounting on a local TCP RTMP peer, not reconnect behavior, TLS/RTMPS, YouTube archive completeness, or outage replay. Reconnection is still not implemented.
