# Camera preview readback and incomplete recording investigation

## Scope

This investigation uses one local failed Release recording from the build based on `08e98858e6c33c56db48fded0ad6559a459c245d`. The recording and its raw diagnostics contain private desktop, camera, and audio content and are intentionally not included in this repository.

## Findings from the failed run

- The WGC path initialized and the recording began. A same-device, 1280x720 BGRA camera sample was published, and the D3D11 video processor reported camera composition active.
- The run ended as **incomplete**, with 17 captured desktop frames, 20 encoded frames, 66 audio packets written, 101 microphone packets evicted by the mixer's two-second bound, and one terminal pipeline failure.
- The writer reported no packet rejection, sink write failure, or drain timeout. This does not implicate the mux writer.
- At the five-second resource sample, system memory load was 95% with 647 MiB available. WGC capture delivery was 3.389 frames/s; conversion submission averaged 27,961 microseconds and peaked at 143,630 microseconds.
- The MFT accepted and emitted all 20 submitted frames. The log recorded 17 encoder-capacity waits, a maximum wait of 292,232 microseconds, and 96 microseconds average `ProcessInput` call time. This points to delayed encoder input capacity under the observed conditions; it does not establish why capacity was delayed.
- The mixer reached 201 packets / 2.01 seconds against its two-second limit. Audio overflow was a consequence of the video timeline not advancing quickly enough to consume audio. The existing incomplete-recording outcome correctly reported the loss.
- Recording setup was unusually slow: the encoder fallback chain began around 11:22:29 and the Intel hardware MFT became active around 11:22:49. Audio capture started just before WGC. This is a separate startup-latency issue; it did not put 20 seconds of pre-recording audio into the mixer.

## Change

The same-device camera preview copied a frame to a staging texture and called blocking `ID3D11DeviceContext::Map` on the immediate context shared with WGC conversion and recording. The preview now uses `D3D11_MAP_FLAG_DO_NOT_WAIT`. If the GPU is still using the staging resource, the callback skips that preview update and logs a bounded-rate `camera_preview_readback_skipped` event. Recording continues; a subsequent camera sample can update the preview.

This removes a possible CPU wait from the shared immediate-context path. It is a targeted mitigation, **not a proven root-cause fix** for the failed recording: the saved diagnostics do not include the camera preview Map duration or an ETW/GPU trace, and no post-change camera recording was performed during this build validation.

The audio queue limit and loss policy were not changed. Increasing them would hide delay rather than resolve it, and would risk extending A/V divergence.

## Verification

- Release application built with FFmpeg enabled and disabled.
- Debug application built with FFmpeg enabled and disabled.
- Full unit suite passed in all four configurations: 537/537 each.
- The targeted `CameraOverlayRuntime.BusyGpuPreviewReadbackIsSkippedWithoutBlocking` test passed.
- Microsoft documents that `D3D11_MAP_FLAG_DO_NOT_WAIT` makes `Map` return `DXGI_ERROR_WAS_STILL_DRAWING` when the GPU has not completed the resource operation: <https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_map_flag>.

## Remaining validation

Repeat local camera recordings with preview visible and hidden, monitor the new skip counter and the existing capture/encoder/audio diagnostics, and compare a 60-second run against the failed trace. If encoder-capacity waits or low WGC cadence persist, collect a WPR/GPUView trace and instrument the CFR deadline wait and camera sample lease age before changing queue policy.
