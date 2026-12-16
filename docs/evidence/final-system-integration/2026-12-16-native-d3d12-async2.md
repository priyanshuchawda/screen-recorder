# Native D3D12 two-slot submission experiment

Date: 2026-12-16

## Implementation

The isolated `wgc_native_d3d12_probe` now supports async submission depth 1 or 2. The default remains 2 for the experiment; the production recorder continues to use Media Foundation.

- `EncoderH264DX12::SendFrame` records and submits without waiting for its encode fence. Each of the two frame slots owns its command allocator/list, bitstream buffer, metadata output/resolved buffers, codec-header copy and completion fence value.
- A slot is reset only after its prior fence completed. The encoder now treats the D3D12 `UINT64_MAX` fence result as device removal and fails explicitly.
- The existing `ReferenceFramesManager` advances submitted reference state after the encode work is queued. Its pooled reconstructed textures remain owned through subsequent ordered queue work.
- `EncoderH264` stores in-flight frame metadata in decode order, assigns each submission a slot and retains its input resources/surface lease until output collection. Completed packets are collected in order.
- The WGC probe submits up to the selected depth before collecting the oldest output. It reports submitted-but-not-collected slots and the number of actual pending GPU fence operations at submission.

This preserves H.264 I/P encoding with B-frames disabled. The encoder, capture path and output remain experimental; no production backend changed.

## Hardware runs

The Release probe captured the repository's generated moving workload through WGC and encoded its 1920x1080 NV12 surfaces. Each run encoded 120 frames, then FFprobe counted 120 H.264 Main frames and FFmpeg decoded the complete stream without error. The workload window was generated locally; no mouse input, YouTube connection or user recording was involved.

The complete sanitized per-run measurements, output frame counts, binary SHA-256 hashes and limitations are in [native-d3d12-async2-results.json](native-d3d12-async2-results.json).

At target 1080p60, two alternating depth-1/depth-2 pairs measured:

| Pair | Depth 1 | Depth 2 | Maximum GPU fences pending | Submits while earlier GPU work was pending |
| --- | ---: | ---: | ---: | ---: |
| A, depth 1 then 2 | 57 FPS | 59 FPS | 1 | 0 |
| B, depth 2 then 1 | 57 FPS | 56 FPS | 1 | 0 |

All trial outputs decoded 120/120 frames. The reversed pair shows the small throughput difference is within observed capture/workload variation. Depth 2 reached two submitted-but-not-collected frames, but every run showed only one encode fence pending and zero submissions made while an earlier encode was still pending. In this workload the hardware completes the encode before the next WGC frame is submitted, so the experiment establishes asynchronous submission/output ownership but does **not** establish overlapping GPU encode operations or a performance win.

At target 1080p30, depth 1 measured 26.54 source FPS and depth 2 measured 27.40 source FPS. Both had zero reported capture/queue drops and decoded all 120 output frames. These short trials do not isolate the 30 FPS cadence shortfall from WGC timing.

## Build and regression verification

The probe built in Release with FFmpeg enabled and Debug with FFmpeg disabled. Release `ScreenRecorder.exe` also built in both configurations. The full current-worktree Windows test matrix passed:

| FFmpeg streaming | Configuration | Result |
| --- | --- | ---: |
| Enabled | Debug | 581/581 |
| Enabled | Release | 581/581 |
| Disabled | Debug | 564/564 |
| Disabled | Release | 564/564 |

Reproduction commands for the test matrix are listed in [the overlapped-pipe cancellation report](2026-12-16-overlapped-pipe-cancellation.md). For a direct two-slot run after building `wgc_native_d3d12_probe` and `benchmark_workload`, launch the motion workload, touch its start flag, then run:

```powershell
build_ffmpeg_aac/Release/wgc_native_d3d12_probe.exe `
  "$env:TEMP\native-d3d12-depth2.h264" 120 60 2
ffprobe -v error -f h264 -count_frames -select_streams v:0 `
  -show_entries stream=codec_name,profile,width,height,nb_read_frames -of json `
  "$env:TEMP\native-d3d12-depth2.h264"
ffmpeg -v error -f h264 -i "$env:TEMP\native-d3d12-depth2.h264" -f null NUL
```

The corresponding depth-1 control changes the final argument to `1`. The raw H.264 outputs were temporary files under `%TEMP%`; they are not included in the repository.

## Upstream implementation research

The experiment borrows no Chromium source. Chromium's D3D12 encoder is useful for resource and codec-header design, but its current `D3D12VideoEncodeDelegate::Encode()` path waits on producer fences before encoding and its error handling explicitly relies on a CPU sync in `D3D12VideoEncoderWrapper::Encode()`. Its D3D12 integration therefore is not evidence that Chromium provides fully asynchronous multi-frame hardware encoding. See [Chromium's current D3D12 encode delegate](https://chromium.googlesource.com/chromium/src/+/HEAD/media/gpu/windows/d3d12_video_encode_delegate.cc) and [Chrome's D3D12 availability and diagnostics](https://developer.chrome.com/blog/d3d12-video-encoding).

On this machine, Chrome 158, Windows 11 build 26300 and the Iris Xe satisfy Google's listed platform-generation conditions, subject to current driver/codec rollout. Actual active Chrome encoder selection is not verified; inspect `chrome://media-internals` and confirm `kVideoEncoderName=D3D12VideoEncodeAccelerator`.

## Decision and next work

Keep Media Foundation in production. The next worthwhile experiment is to measure the two-slot path under GPU load from camera composition or video processing, where an encode may still be pending when the next capture arrives. Do not increase depth or promote this encoder based on the current short tests. Native HEVC, camera composition, local/YouTube failure isolation and complete recovery remain unaddressed by this change.

No GitHub Actions or other CI/CD was changed or run. No live YouTube broadcast was started.
