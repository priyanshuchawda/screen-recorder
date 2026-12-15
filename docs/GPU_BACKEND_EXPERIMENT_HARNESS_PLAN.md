# GPU backend experiment harness plan

Status: preparation only. This document does not claim that experimental backends have been implemented or benchmarked.

## Goal and isolation

Compare experimental GPU processing and encoding paths against the existing Media Foundation (MF) production path without linking experiments into `ScreenRecorder.exe` or changing its encoder selection. Experimental targets must be opt-in, separate executables, off by default, and must emit raw run artifacts outside the repository. No CI workflow is part of this plan.

The existing benchmark runner under `tools/benchmark/` supplies deterministic static, scrolling, motion, cursor, and fine-text workloads plus process/resource sampling and media validation. Extend that runner only where backend measurements need additional events; do not duplicate its workload generator or treat an FFmpeg throughput-only probe as comparable production evidence.

## Shared input and output contract

First harness milestone: a deterministic frame source produces the same timestamped BGRA/NV12 frames and audio marker timeline to each backend. Where the backend accepts D3D11 textures, reuse the same device and texture pool. A backend that requires an upload, cross-device bridge, readback, or format conversion must report each copy and its cost; it cannot hide setup work outside the measured interval. Record device and adapter LUIDs and reject cross-adapter comparisons unless that transfer is the experiment.

Every adapter reports a common JSON result: backend/driver/runtime versions, adapter LUID, input dimensions/FPS, codec/profile/bitrate/GOP, configuration requested and read back, first-output and steady-state latency, CPU time, GPU Video Encode/Video Processing/Compute utilization where measurable, memory, copies, accepted/output/missed/dropped frame counts, output timestamps, output bytes, decode status, and run errors. The runner retains media, JSON, logs and resource samples per trial.

Run the MF control and candidate with identical input frames, audio, output dimensions, target bitrate, GOP, duration and power mode. Prewarm separately; include initialize, steady-state, drain and total wall time separately. Repeat alternating trials and report median/range plus P50/P95/P99 latency. Use static, fine text/equations, scrolling, continuous motion, and camera-overlay workloads. Validate decoded frames and A/V markers; throughput alone is not an acceptance result.

## Isolated candidates and gates

| Experiment | Boundary | Initial feasibility question | Promotion gate |
| --- | --- | --- | --- |
| Intel oneVPL H.264/HEVC | Separate `onevpl_encoder_probe` executable and adapter; do not link production controller | Can oneVPL import the same D3D11 surfaces on Iris Xe, enumerate the intended implementation, and report requested properties? | Correct decode, cadence, A/V timing and quality with lower measured cost or a needed capability absent from MF |
| FFmpeg D3D12VA | Separate FFmpeg probe executable/process | Can current FFmpeg use D3D12VA without readback/cross-adapter copies for this device and workload? | Verified zero/known bridge copies, correct output and repeatable end-to-end benefit; D3D12VA is not itself assumed to be a video encoder |
| Native D3D12 Video Encode | Standalone Windows SDK sample-derived executable | Does the Intel driver expose the required encode profile and resource support, and can WGC D3D11 textures cross the API boundary efficiently? | Full resource lifetime/device-loss handling plus quality, synchronization, reliability and power parity against MF |
| HEVC | Codec mode within each supported candidate harness, separate output files | Does HEVC improve readable text/equations or file/stream quality at equal measured bitrate on target playback? | Tested archive compatibility, quality improvement and no unacceptable latency/power/resource regression |
| Intel VPP / D3D12 Video Processing / HLSL | Separate processing-only probes before encoder integration | Which operation is actually accelerated, and does it remove CPU work or a copy while preserving color/chroma and text detail? | Identical geometry/color metadata and measurable whole-pipeline benefit; no visual/timing regression |
| Adaptive capture | Existing adaptive workload harness, separate from encoder comparisons | Are static regions skipped without stale cursor/caret/text/video changes or timestamp gaps? | Decoded marker correctness across static, animation, cursor, resize, pause and resume; CFR remains control |

## Implementation order

1. Add an off-by-default CMake option for experimental harness targets only after confirming required SDK/runtime availability on the local machine.
2. Build the common deterministic GPU input fixture and MF control adapter; validate artifact schema and decoded output first.
3. Add one candidate at a time, starting with the backend that can import the existing D3D11 textures without introducing a CPU copy. Keep candidate code under an experimental source subtree.
4. Add fault/device-loss and cleanup probes before long-run tests.
5. Run matched trials on this laptop, then compare results with the same provenance and integrity checks as the existing benchmark kit.
6. Propose production integration only after the full evidence gate passes; production continues to use MF until then.

## Current limitations

This repository currently has a strong general recording benchmark harness and prior synthetic encoder probes, but no common GPU-resident fixture or isolated oneVPL/native D3D12 backend targets. The prior reported FPS values used unmatched settings and must not be used as comparative performance evidence. SDK/runtime presence, driver feature exposure, resource interoperability, GPU engine counters, power and thermal telemetry must be verified before those harnesses can produce valid results.
