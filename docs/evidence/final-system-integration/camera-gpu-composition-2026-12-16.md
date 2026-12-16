# GPU camera composition runtime evidence — 2026-12-16

## Result

The Windows Release recorder directly composited camera frames into local MP4 output with D3D11 Video Processor multi-stream processing. The camera Source Reader supplied a 1280x720 same-device DXGI texture in `DXGI_FORMAT_B8G8R8X8_UNORM` (`0x58`). The compositor sampled that texture as stream 1 and converted the desktop plus camera into the encoder's NV12 input.

The camera preview was excluded from desktop capture only after the compositor successfully submitted a camera frame. A second local-only run minimized the floating camera preview after recording began; the saved video still contained the camera inset. A decoded frame was inspected locally. The frame and recordings are intentionally excluded from this repository because they contain private desktop content.

## Runtime measurements

| Run | Preview | MP4 video | Captured / encoded | Loss accounting |
| --- | --- | --- | --- | --- |
| visible preview | visible | 1920x1080 H.264, 30/1 FPS, 14.000 s, 420 decoded frames | 334 / 420 | 0 captured-frame drops; 0 writer rejections, discards, write failures, or drain timeouts |
| hidden preview | minimized during recording | 1920x1080 H.264, 30/1 FPS, 8.033 s, 241 decoded frames | 197 / 241 | 0 captured-frame drops; 0 writer rejections, discards, write failures, or drain timeouts |

Both runs also contained AAC audio and passed a full FFmpeg decode to the null muxer. The hidden-preview run's writer accepted and wrote 241 video samples and 800 audio packets. Audio source initialization and packet muxing succeeded; calibrated A/V sync and audible-content quality were not measured.

One later automated regression attempt, after adding stale-frame fallback handling, was **incomplete** and is not included in the successful-run table: the compositor became active, but the diagnostic session ended `incomplete` with 17 captured frames, 20 encoded frames, 101 microphone packets evicted from a full 20-second mixer queue, and one terminal pipeline failure. The resulting MP4 decoded, but contained only 20 frames over 0.667 seconds. The exact cause of the long test stall was not isolated. This result is retained here so the failed run is not mistaken for a passing soak test.

Diagnostic events confirmed:

- `camera_mailbox_at_capture_start`: texture available, 1280x720, format `0x58`, sample lease present.
- `camera_sample_memory_during_recording`: DXGI, same recorder device, mailbox publication succeeded.
- `camera_gpu_composition`: active, shared DXGI texture, event-query lease tracking, inset destination rectangle `(1382,756)-(1843,1036)` in the 1920x1080 output.
- `camera_preview_excluded_from_desktop_capture`: active only after GPU composition became active.
- The hidden-preview recording retained the camera inset after the floating window was minimized.
- The later incomplete run confirmed that the stale-sample fallback change compiles and still reached the active composition path; it did not pass the recording-completeness check.

## Implementation

- `src/capture/camera_frame_mailbox.h`: bounded latest-frame handoff retaining both the texture and Media Foundation sample-buffer lease; includes the source DXGI format.
- `src/app/camera_overlay.cpp`: publishes every camera DXGI sample independently of preview throttling, recognizes the camera's actual BGRX output, preserves camera acquisition when the preview is hidden for recording, and gates capture exclusion on successful composition.
- `src/capture/capture_engine.cpp`: checks multi-stream VP support, imports the shared camera texture as a second input, composites it into NV12, and holds decoder-surface leases until a D3D11 event query completes. Pending leases are bounded at eight; shutdown flushes and drains them for up to two seconds, retaining leases in a process-lifetime quarantine if GPU completion cannot be confirmed.
- `src/app/main.cpp`, `src/controller/session_controller.*`: share the camera mailbox between acquisition and the recording pipeline and track recording-composition lifecycle.
- `tests/unit/test_phase9.cpp`: covers capture lifecycle with a hidden preview.

The floating preview itself still uses the existing CPU readback/GDI path. GPU-rendered preview, user-configurable inset placement, camera cadence profiling, calibrated A/V synchronization, local/cloud fan-out testing, and YouTube validation remain outstanding.

## Reproduction

Hardware/software for this run:

- Intel Core i7-1255U, 10 cores / 12 logical processors.
- Intel Iris Xe Graphics, driver `32.0.101.7095` dated 2026-11-24.
- Windows 11 Home, build 26300.
- Release build with MSVC/MSBuild 18.13.1 and CMake 4.5.1.
- FFmpeg 9.1 full build for media validation.
- `SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=OFF` for this CMake tree.

Build and test:

```powershell
$cmake = Join-Path $env:LOCALAPPDATA 'Programs\CMake-4.5.1\cmake-4.5.1-windows-x86_64\bin\cmake.exe'
& $cmake --build build --config Release --target ScreenRecorder unit_tests -j 6
& .\build\tests\Release\unit_tests.exe --gtest_color=no
```

The full local Release test executable passed **536/536 tests**. The camera lifecycle subset passed **3/3**. This is not the full Debug/Release and FFmpeg-enabled/disabled matrix.

For the runtime check, start the Release application with the camera enabled, select local recording at 1080p30, record for at least ten seconds, and stop. For the hidden-preview check, minimize the floating camera preview a few seconds after recording starts and continue recording before stopping. Confirm the diagnostics events above. Then validate a local artifact:

```powershell
ffprobe -v error -count_frames -show_entries stream=codec_name,width,height,r_frame_rate,nb_read_frames,duration -of json <recording.mp4>
ffmpeg -v error -i <recording.mp4> -f null -
```

Do not commit the recording or extracted frame; the screen content can contain private information.

## Limitations and interpretation

- This proves successful local GPU composition on the tested adapter and driver. It does not prove GPU-native camera preview, zero-copy from the webcam sensor, camera frame-rate stability, or A/V sync accuracy.
- Camera data is DXGI-backed and on the recorder's D3D11 device, but Media Foundation may have performed an upstream conversion; no hardware decoder was claimed.
- Capture and encoded frame totals are not the same metric: the encoder schedules CFR output, including repeated images when the screen is static.
- No YouTube broadcast or remote archive test was performed.
- Media Foundation remains the production encoder. Native D3D12 remains experimental.
