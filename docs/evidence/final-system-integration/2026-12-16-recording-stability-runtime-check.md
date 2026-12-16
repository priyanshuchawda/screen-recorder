# Recording stability runtime check — 2026-12-16

## Scope and limits

Ran two 60-second, local Release recording-probe trials from commit `945cf40ea63d71320f32a6d49df8038a7ef612fd`. Both used the generated continuous-motion desktop workload at 1920x1080, 30 FPS, 8 Mbps. Trial A disabled physical audio sources; trial B enabled microphone and system loopback. The laptop was on AC and began at approximately 72% system memory load (4.5 GB available). These tests do not exercise the camera overlay, camera sample mailbox, or the camera preview readback path, and do not reproduce the earlier 95% memory condition.

The recordings, raw logs, and diagnostics contain local machine data and remain outside the repository under `C:\Users\Admin\Videos\Recordings\_diagnostics\stability_945cf40`. No private media or speech is committed.

## Runtime results

| Trial | Outcome | Captured / encoded / dropped | Audio | Decode |
| --- | --- | ---: | --- | --- |
| A: screen only | Complete, 60.000 s | 1,253 / 1,800 / 0 | Sources disabled; silent AAC track | Full FFmpeg decode passed |
| B: screen + microphone + loopback | Complete, 60.000 s | 1,268 / 1,800 / 0 | 5,998 audio packets; zero mixer drops/rejections/late frames, zero audio queue loss | Full FFmpeg decode passed |

Both produced 1080p30 H.264 hardware-encoded MP4 files. Neither reported terminal pipeline failures, encoder errors, writer failures, queue rejections, or incomplete finalization. The screen+audio run's measured mixer high-water mark was 7 packets / 26,880 bytes / 70.7 ms. At its 55-second sample, system memory load was 78% with 3.4 GB available; recorder private bytes were 222 MiB and DXGI local usage was 129,232,896 bytes against a reported 7,734,978,868-byte process budget. The resource sample does not indicate the prior extreme system-memory condition.

Unique WGC delivery averaged about 20.7 FPS in both runs based on final capture counts and elapsed time; the fixed-rate scheduler wrote 1,800 CFR frames and reported no missed deadline slots. These are probe measurements, not a claim that every CFR frame contains a unique desktop image.

## Test-count reconciliation and regression matrix

The earlier `537/537` figure counted tests in `unit_tests.exe`; it was not the total CTest discovery count. CTest includes additional probe, integration, sink, and smoke tests. Current discovery is 583 tests with FFmpeg enabled and 566 with it disabled. The earlier 581/564 discovery totals predate two additional tests per configuration. The equal 537 counts reported for both modes therefore did not mean that FFmpeg-enabled and disabled CTest suites had equal coverage.

All four local CTest configurations passed:

| Configuration | CTest result |
| --- | ---: |
| FFmpeg enabled, Release | 583/583 |
| FFmpeg disabled, Release | 566/566 |
| FFmpeg enabled, Debug | 583/583 |
| FFmpeg disabled, Debug | 566/566 |

Commands used:

```powershell
ctest --test-dir build_youtube_check -C Release --output-on-failure -j 1
ctest --test-dir build_ffmpeg_disabled -C Release --output-on-failure -j 1
ctest --test-dir build_youtube_check -C Debug --output-on-failure -j 1
ctest --test-dir build_ffmpeg_disabled -C Debug --output-on-failure -j 1
```

The FFmpeg-enabled Release build also supplied `recording_probe.exe` for both local trials. The exact private probe logs contain the command/session diagnostics and may be inspected at the path above; they are intentionally not committed.

## Assessment

The latest nonblocking preview readback change is not validated by these runtime trials because they did not start the camera overlay. The two trials establish that screen-only and screen-plus-audio recording work for one minute under ordinary memory conditions on this build. They do not resolve the previous camera-enabled stall, explain the 95% memory event, prove preview behavior, or establish long-duration stability. No causal conclusion is drawn about the earlier capture/encoder slowdown.

The existing `D3D11_MAP_FLAG_DO_NOT_WAIT` behavior is documented by Microsoft as returning `DXGI_ERROR_WAS_STILL_DRAWING` instead of waiting when the GPU blocks CPU access; this API guarantee does not establish that the full camera path is nonblocking. DXGI video-memory budget telemetry is relevant because Microsoft's `QueryVideoMemoryInfo` documentation warns that exceeding a process budget can cause stutter and paging. A short GPUView trace is an appropriate next diagnostic if the camera-enabled failure recurs; GPUView captures GPU scheduling, resource events, context switches, and page faults.

References:

- <https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_map_flag>
- <https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiadapter3-queryvideomemoryinfo>
- <https://learn.microsoft.com/en-us/windows-hardware/drivers/display/using-gpuview>

## Next validation

Repeat the 60-second 1080p30 test with the actual desktop app and camera preview visible, then hidden, with microphone and loopback enabled. Save a local recording, verify camera presence and full audio/video decode, and record process/system memory, DXGI budget, preview busy-skip counts, camera sample age, and capture/encoder progress. Test once at ordinary memory load before attempting representative everyday application load. Keep the original failed-run diagnostics for comparison. Do not increase audio buffering or silently discard audio.
