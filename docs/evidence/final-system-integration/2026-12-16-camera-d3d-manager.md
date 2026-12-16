# Camera Media Foundation D3D11-manager reader path

Date: 2026-12-16

## Change

`CameraOverlay` now attempts to create its asynchronous Source Reader with an `IMFDXGIDeviceManager`, `MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`, and DXVA enabled. This GPU-manager path does not request `MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING`; Microsoft’s Media Foundation sample guidance warns that the Source Reader's legacy video-processing path can be slow. If D3D device/manager creation, reader creation, or RGB32 format negotiation fails, the code recreates the reader using the established CPU-compatible video-processing path.

The follow-up implementation shares the recorder's initialized D3D11 device, immediate context, and `IMFDXGIDeviceManager` with the camera Source Reader when all three are available. The same-device setup already enables D3D11 multithread protection in `EncoderProbe`. If these resources are unavailable, the camera retains its private-device fallback. Source Reader samples are inspected buffer-by-buffer for `IMFDXGIBuffer` before `ConvertToContiguousBuffer`; the code reports sample memory type, DXGI format, dimensions, device match, and GPU readback status per camera generation or representation change. For same-device BGRA8 surfaces, the existing CPU/GDI preview receives pixels through a cached staging texture. Other formats and system-memory samples use the existing CPU buffer fallback.

The format selector now logs each Media Foundation native camera media type (subtype GUID, dimensions, and frame rate), the selected native type, and the RGB32 output type requested from the Source Reader. This makes the runtime choice inspectable without relying on DirectShow-only capability probes.

The first delivered RGB32 sample is identified as DXGI-backed or system-memory-backed in the application log. A D3D manager request is not treated as proof that a hardware MFT was selected.

The overlay still copies RGB32 pixels to CPU memory and paints with GDI. The staging copy still synchronizes before CPU access. This change does not provide zero-copy camera composition into the recorder's NV12 encoder surfaces, and no performance improvement is claimed. A GPU-backed output sample must be observed and its preview/recording path measured before claiming a camera acceleration benefit.

## Device and camera capability observation

- OS: Windows 11 Home, build 26100.9974.
- GPU: Intel Iris Xe Graphics, driver 32.0.101.7095.
- Camera: Integrated Webcam, USB VID_1BCF / PID_2B9D.
- DirectShow capability enumeration reported MJPEG 1280x720 at 30 FPS; MJPEG 848x480, 960x540, 640x480 and 640x360 at 30 FPS; and YUY2 640x480, 640x360, 424x240, 320x240, 320x180 and 160x120 at 30 FPS, plus YUY2 1280x720 at 10 FPS.
- Five-second local `ffmpeg -f dshow ... -f null NUL` probes received 151 frames in both MJPEG 1280x720@30 and YUY2 640x480@30 modes. No media file was written. These are device/format probes, not measurements of ScreenRecorder's Media Foundation camera path.

## Build and regression results

- `ScreenRecorder` built in all four configurations: FFmpeg enabled/disabled, Debug/Release.
- FFmpeg-enabled Debug: 581/581 tests passed (56.57 s).
- FFmpeg-enabled Release: 581/581 tests passed (40.62 s).
- FFmpeg-disabled Debug: 564/564 tests passed (52.81 s).
- FFmpeg-disabled Release: 564/564 tests passed (49.57 s).
- Full CTest output is committed alongside this report as `ctest-ffmpeg-{enabled,disabled}-{debug,release}.log`.
- After adding the Media Foundation native-type diagnostics, all four application targets rebuilt successfully and the camera-focused CTest filter passed 15/15 in each configuration. Outputs are `camera-ffmpeg-{enabled,disabled}-{debug,release}.log`.

The Source Reader shared-device path was compiled but not exercised through the ScreenRecorder camera UI in this run. Actual MFT selection, DXGI-backed sample delivery, camera GPU utilization, CPU reduction, and screen+camera+audio synchronization remain unverified.

## Reproduction

List camera modes:

```powershell
ffmpeg -hide_banner -list_options true -f dshow -i video="Integrated Webcam"
```

Capture five seconds to a null sink without saving a video:

```powershell
ffmpeg -hide_banner -f dshow -video_size 1280x720 -framerate 30 -vcodec mjpeg `
  -i video="Integrated Webcam" -t 5 -an -f null NUL

ffmpeg -hide_banner -f dshow -video_size 640x480 -framerate 30 -pixel_format yuyv422 `
  -i video="Integrated Webcam" -t 5 -an -f null NUL
```

The full CTest runs used `ctest --test-dir <build-dir> -C <Debug|Release> --output-on-failure --parallel 1` in `build_ffmpeg_aac` and `build_ffmpeg_disabled`. The four logs and the subsequent camera-focused logs are included beside this report.

## References

- [Microsoft: `MF_SOURCE_READER_D3D_MANAGER`](https://learn.microsoft.com/windows/win32/medfound/mf-source-reader-d3d-manager)
- [Microsoft: Media Foundation Source Reader processing](https://learn.microsoft.com/windows/win32/medfound/processing-media-data-with-the-source-reader)
- [Microsoft: MFCaptureD3D sample](https://learn.microsoft.com/windows/win32/medfound/mfcaptured3d-sample)
- [Microsoft: D3D12 video capture in PIX](https://learn.microsoft.com/en-us/windows/pix/gpu-captures/d3d12-video)
