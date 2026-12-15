# Manual YouTube RTMPS prototype

This is an opt-in Windows prototype on `feat/youtube-cloud-recording`. It connects the existing capture and hardware H.264 encoder to the optional FFmpeg FLV/RTMPS sink, and feeds the existing mixed 48 kHz stereo audio timeline through Media Foundation AAC. The native settings now include a Local/YouTube preference and a browser-based account connect action in the FFmpeg-enabled build. The manual RTMPS launcher remains the only path wired into the recorder's session start; account-created broadcasts are managed by the separate worker commands and are not yet automatically started from the main Start button.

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

Not yet verified: a real YouTube publish/archive, stream playback audio/video sync, upload interruption recovery, or CPU/GPU/RAM/network and disk-I/O measurements. A raw sample from the tested Intel Iris Xe Media Foundation H.264 configuration was inspected and begins with Annex-B start codes, including AUD/SPS/PPS/SEI; alternate encoder configurations still need validation. A local RTMP receiver termination was exercised and the sender failed visibly with reconciled packet accounting. Initial and midstream failures stop visibly; reconnect is deliberately deferred.

No GitHub Actions or other CI/CD workflow changes are part of this prototype.

## OAuth and API worker prototype

The opt-in UI's Connect YouTube account action uses `uv` to launch
`tools.youtube_worker` with the existing Python 3.14 installation. Before
using it, set these process environment values:

```powershell
$env:SR_GOOGLE_OAUTH_CLIENT_FILE = 'C:\path\to\desktop-oauth-client.json'
$env:SR_YOUTUBE_WORKER_PYTHON = 'C:\Python314\python.exe'
```

The OAuth client JSON is read in place, never copied or committed. Google
opens its own browser page, and the resulting OAuth token is encrypted with
Windows DPAPI under `%APPDATA%\ScreenRecorder\YouTube`. The worker requests
`youtube.force-ssl`, uses an ephemeral loopback redirect, and does not print
token values. If the existing uploader OAuth client is still in Google's
testing mode, its refresh token may expire after seven days; production
publishing requires the appropriate Google verification and channel setup.

The worker supports `status`, `create-broadcast`, `stream-active`, `go-live`,
`complete-broadcast`, and timed SRT/VTT `upload-captions` operations. Broadcast
creation defaults to unlisted and stores its RTMPS key only in a second DPAPI
file. A transition to live is refused until YouTube reports the bound stream
active. These API operations are locally mock-tested but are not wired into
the app's recording start/stop lifecycle. Actual API authorization and channel
activation are still required for real broadcast calls.

The worker specifically uses YouTube's `rtmpsIngestionAddress` field; it
rejects an absent secure endpoint instead of falling back to the cleartext
`ingestionAddress`. The RTMPS endpoint uses TLS on port 443 with server-name
authentication as described in [YouTube RTMPS ingestion](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion).

## Compressed audio and local transcription progress

Cloud AAC access units are now shared into a 256 MiB bounded in-memory
retention buffer. It preserves the captured prefix and marks the retained
source incomplete at its byte or packet limit; streaming continues. No audio
is written to a recovery file. The snapshot is exposed for a future post-stop
worker handoff.

`tools.youtube_worker.asr_worker` calls the existing OpenVINO GenAI
`ASRPipeline` with the already-installed Qwen3-ASR FP16 IR model, loads it only
when invoked, defaults to English, and caps segments at 120 seconds. A 15.05-
second public English WAV ran locally on the Intel Iris Xe in 9.75 seconds of
measured inference time and produced verified TXT and JSON exports; this does
not establish accuracy on the user's recordings. The worker currently accepts
a prepared mono 16 kHz PCM16 WAV; AAC-in-memory decoding and automatic post-stop
launch are not connected yet.

The installed Qwen3 forced-aligner material is not a compatible OpenVINO GenAI
runtime bundle: it has a single generic `model.xml`, while GenAI 2026.5 requires
the split audio-encoder, text-embeddings, language-model XMLs and a config file.
The worker now detects this and continues ASR without timestamps; it does not
create a subtitle file or synthesize timestamps. We did not download or convert
another model. OpenVINO currently lists forced-aligner timestamp support for
Chinese, Cantonese, English, German, Spanish, French, Italian, Portuguese and
Russian; Hindi is not in that list. Caption upload accepts only validated,
ordered SRT/VTT cues, and no subtitle upload has been performed.
