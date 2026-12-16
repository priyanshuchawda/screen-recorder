# Camera Media Foundation D3D11-manager reader path

Date: 2026-12-16

## Change

`CameraOverlay` now attempts to create its asynchronous Source Reader with an `IMFDXGIDeviceManager`, `MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`, and DXVA enabled. This GPU-manager path does not request `MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING`; Microsoft’s Media Foundation sample guidance warns that the Source Reader's legacy video-processing path can be slow. If D3D device/manager creation, reader creation, or RGB32 format negotiation fails, the code recreates the reader using the established CPU-compatible video-processing path.

The first delivered RGB32 sample is identified as DXGI-backed or system-memory-backed in the application log. A D3D manager request is not treated as proof that a hardware MFT was selected.

The overlay still copies RGB32 pixels to CPU memory and paints with GDI. This change does not yet provide zero-copy camera composition into the recorder's NV12 encoder surfaces. A GPU-backed output sample must be observed and its preview/recording path measured before claiming a camera acceleration benefit.

## Device and camera capability observation

- OS: Windows 11 Home, build 26100.9974.
- GPU: Intel Iris Xe Graphics, driver 32.0.101.7095.
- Camera: Integrated Webcam, USB VID_1BCF / PID_2B9D.
- DirectShow capability enumeration reported MJPEG 1280x720 at 30 FPS; MJPEG 848x480, 960x540, 640x480 and 640x360 at 30 FPS; and YUY2 640x480, 640x360, 424x240, 320x240, 320x180 and 160x120 at 30 FPS, plus YUY2 1280x720 at 10 FPS.
- Five-second local `ffmpeg -f dshow ... -f null NUL` probes received 151 frames in both MJPEG 1280x720@30 and YUY2 640x480@30 modes. No media file was written. These are device/format probes, not measurements of ScreenRecorder's Media Foundation camera path.

## Build and regression results

- FFmpeg-enabled Release `ScreenRecorder` build passed.
- FFmpeg-disabled Debug `ScreenRecorder` build passed.
- FFmpeg-enabled Debug: 581/581 tests passed.
- FFmpeg-enabled Release: 581/581 tests passed.
- FFmpeg-disabled Debug: 564/564 tests passed.
- FFmpeg-disabled Release: 564/564 tests passed.

The Source Reader D3D manager path was compiled but not exercised through the ScreenRecorder camera UI in this run. Actual MFT selection, DXGI-backed sample delivery, camera GPU utilization, CPU reduction, and screen+camera+audio synchronization remain unverified.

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

The four CTest runs used `ctest --test-dir <build-dir> -C <Debug|Release> --output-on-failure --parallel 1` in `build_ffmpeg_aac` and `build_ffmpeg_disabled`. Test logs are in the local `%TEMP%` directory and are not committed.

## References

- [Microsoft: `MF_SOURCE_READER_D3D_MANAGER`](https://learn.microsoft.com/windows/win32/medfound/mf-source-reader-d3d-manager)
- [Microsoft: Media Foundation Source Reader processing](https://learn.microsoft.com/windows/win32/medfound/processing-media-data-with-the-source-reader)
- [Microsoft: MFCaptureD3D sample](https://learn.microsoft.com/windows/win32/medfound/mfcaptured3d-sample)
- [Microsoft: D3D12 video capture in PIX](https://learn.microsoft.com/en-us/windows/pix/gpu-captures/d3d12-video)
