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

All 12 outputs reported 300 frames and passed FFprobe plus full decode. The run JSON/logs are preserved under `%TEMP%\ScreenRecorder-GPU-Experiments\run-20261215-133158-811-64b917ad`; generated MP4s were removed after hashes, sizes and decode checks were recorded. A forced H.264 D3D12VA CBR/max-rate/buffer configuration failed on this driver with `No bytes were written to encoded bitstream` / `Invalid argument`; the supported probe therefore uses the encoder's rate-control default and logs that requested-vs-actual configuration separately. Microsoft documents D3D12 video encode as a Windows 11 feature with H.264 and HEVC support, and FFmpeg implements D3D12VA encoders as distinct codec backends ([Microsoft feature overview](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/video-encoding-d3d12), [FFmpeg D3D12VA encoder source](https://www.ffmpeg.org/doxygen/trunk/d3d12va__encode_8c_source.html)).

This pilot does **not** compare matched perceptual quality or the production WGC/Direct3D texture path. It does not measure GPU engine utilization, memory bandwidth, energy, battery, temperature, live frame pacing, audio, SSD traffic from the app, or YouTube archive quality. The very short generated workload cannot justify switching the production encoder. The QSV build has FFmpeg's `--enable-libvpl` option and selected the same Intel adapter, but a separate native oneVPL executable and device/feature report remain future work. The device/runtime association is consistent with Intel's oneVPL deployment model ([oneVPL installation guide](https://www.intel.com/content/www/us/en/developer/articles/guide/onevpl-installation-guide.html)).

## 1080p60 feasibility spot check

A separate single-trial run used the same 300-frame synthetic input at 1920x1080 and 60 FPS. All outputs decoded and reported 300 frames. Throughput was 247.19 FPS (D3D12VA H.264), 122.13 FPS (D3D12VA HEVC), 160.44 FPS (QSV H.264), and 105.23 FPS (QSV HEVC). This confirms the installed FFmpeg/driver path can produce decodable 60 FPS-profile output in this short synthetic probe. It is one trial per backend, not a reliable speed ranking. Artifacts and logs are under `%TEMP%\ScreenRecorder-GPU-Experiments-1080p60\run-20261215-135429-644-a38d6737`; generated MP4s were removed after inspection.

## Implementation order

1. Add an off-by-default CMake option for experimental harness targets only after confirming required SDK/runtime availability on the local machine.
2. Build the common deterministic GPU input fixture and MF control adapter; validate artifact schema and decoded output first.
3. Add one candidate at a time, starting with the backend that can import the existing D3D11 textures without introducing a CPU copy. Keep candidate code under an experimental source subtree.
4. Add fault/device-loss and cleanup probes before long-run tests.
5. Run matched trials on this laptop, then compare results with the same provenance and integrity checks as the existing benchmark kit.
6. Propose production integration only after the full evidence gate passes; production continues to use MF until then.

## Current limitations

The isolated probe currently covers FFmpeg's D3D12VA and QSV/libvpl encoder implementations with CPU-generated frames uploaded to the selected GPU. It does not yet provide a common GPU-resident D3D11 fixture, an MF control adapter, native oneVPL API or native D3D12 Video API target. The prior and new synthetic FPS values use backend-specific rate-control/preset behavior and must not be treated as matched comparative quality evidence. SDK/runtime presence, driver feature exposure, resource interoperability, GPU engine counters, power and thermal telemetry must be verified before those harnesses can produce valid end-to-end comparisons.
