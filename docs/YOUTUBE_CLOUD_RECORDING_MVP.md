# Manual YouTube RTMPS prototype

This is an opt-in Windows prototype on `feat/youtube-cloud-recording`. It connects the existing capture and hardware H.264 encoder to the optional FFmpeg FLV/RTMPS sink, and feeds the existing mixed 48 kHz stereo audio timeline through Media Foundation AAC. It does not add OAuth, YouTube API broadcast creation, a new settings page, reconnect, local+cloud mode, transcription, or captions.

## Build

Use the pinned FFmpeg 9.1 LGPL shared SDK outside the repository. Configure with the project-local CMake 4.5.1 and the SDK root:

```powershell
$cmakeExe = Join-Path $env:LOCALAPPDATA 'Programs\CMake\4.5.1\bin\cmake.exe'
& $cmakeExe -S . -B build_youtube_check -G 'Visual Studio 18 2026' -A x64 `
  -DSCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=ON `
  -DSCREEN_RECORDER_FFMPEG_ROOT='C:/Tools/screen-recorder-deps/ffmpeg-9.1-lgpl-shared/ffmpeg-n9.1-34-g0cad0744d7-win64-lgpl-shared-9.1'
& $cmakeExe --build build_youtube_check --config Release --target ScreenRecorder
```

The required FFmpeg DLLs are copied beside that build's executable. The normal build with the option off retains the existing local MP4 path and does not require the FFmpeg SDK.

## Run a manual cloud-only test

1. In YouTube Studio, create or open a private/unlisted live stream and keep the Studio page open. Livestreaming must already be enabled for the channel.
2. From the repository root, launch the helper below. It prompts for the stream key without echoing it, passes the RTMPS URL only to the ScreenRecorder child process, and clears its parent-side key references immediately after launch. The key is not placed in command-line arguments, PowerShell history, or this process's environment:

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\manual\run_youtube_cloud_test.ps1
```

For a different YouTube RTMPS ingest base URL or executable path, supply `-IngestBaseUrl` or `-ExecutablePath`. Do not include the stream key in either argument.

In ScreenRecorder, use the existing Start control. A valid RTMPS environment value selects cloud-only mode for that launch. The value is removed from the application process environment as it is read, and application log messages do not include it. Only `rtmps://` is accepted. The prototype requires the hardware H.264 MFT and fixed cadence; it fails visibly instead of silently switching to local video or software encoding. No MP4 writer or local video filename is created in this mode. Stop when the preview is live, then use YouTube Studio's Go Live/End Live controls and verify the resulting archive there.

The app removes `SR_YOUTUBE_RTMPS_URL` from its own environment as it reads it. As with any local process, the key briefly exists in process memory while the child environment is constructed; this development helper minimizes that lifetime but is not a replacement for a credential vault. Do not paste the key into chat, a source file, a diagnostic log, or a command line.

## Scope and acceptance status

Locally built: direct MFT H.264 sample extraction and Annex-B/AVCC conversion, SPS/PPS AVC configuration, AAC encoding of actual mixed audio, shared 100 ns timestamps, bounded queue admission, RTMPS open/write timeouts, TLS peer verification enabled, and bounded sink finalization. Network writes run on the FFmpeg sink worker and never occur on the capture callback.

The prototype reuses the selected ScreenRecorder bitrate and hardware encoder, but requests a streaming-only GOP size of `2 × fps` frames. This follows YouTube's current recommendation of a two-second keyframe interval; the local recording profile is unchanged. The Media Foundation transform may ignore or reinterpret the request, so the actual Iris Xe keyframe interval still needs verification in YouTube's stream-health panel. Bitrate suitability also depends on the selected resolution/FPS and actual upload stability.

Not yet verified: a real YouTube publish/archive, actual Media Foundation video framing from the target Iris Xe encoder, stream playback audio/video sync, upload interruption behavior, or CPU/GPU/RAM/network and disk-I/O measurements. Those require the user's authorized live channel and must not be inferred from local unit tests. Initial connection failures and stream failures stop visibly; reconnect is deliberately deferred.

No GitHub Actions or other CI/CD workflow changes are part of this prototype.
