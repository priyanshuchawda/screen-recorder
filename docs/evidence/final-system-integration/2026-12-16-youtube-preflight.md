# First YouTube stream preflight — 2026-12-16

## Build and configuration inspected

- Source branch: `feat/final-system-integration`, application source at `945cf40ea63d71320f32a6d49df8038a7ef612fd`; the local `a753e3c` commit adds runtime evidence only.
- Built the FFmpeg-enabled Release targets `ScreenRecorder` and `recording_probe` with the existing `build_youtube_check` configuration. CMake reports `SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=ON`; the pinned FFmpeg 9.1 SDK and `avcodec-63.dll`, `avformat-63.dll`, `avutil-61.dll`, and `swresample-7.dll` are beside the application.
- Existing settings are 1920x1080 at 30 FPS, 8 Mbps. Destination settings are absent, so the app currently defaults to **Local**. Camera overlay is persisted enabled. The app settings UI offers a separate YouTube-only destination; the secure launcher only provides the credential and does not change destination settings.
- The streaming startup path requires a hardware H.264 MFT and fixed cadence. For cloud sessions it requests GOP size `2 × FPS` (60 frames at 30 FPS), sets CBR, requests the selected bitrate, and uses 48 kHz stereo AAC at 128 kbps. The local preflight confirmed Intel Quick Sync H.264 1920x1080@30 and an 8,000,000 bps output-type readback. This did not verify the cloud GOP or stream bitrate on YouTube.
- The FFmpeg sink rejects non-`rtmps://` URLs and sets `tls_verify=1`. The launcher uses a hidden `Read-Host -AsSecureString`, passes the completed URL only in the ScreenRecorder child environment, and does not put the key in a command line. The app consumes and removes that environment variable when a session starts.

## Local baseline result

Reproduction command:

```powershell
& .\build_youtube_check\Release\recording_probe.exe `
  'C:\Users\Admin\Videos\Recordings\_diagnostics\youtube_first_local_baseline' `
  20 --profile 1920x1080@30@8000000 --scenario motion --audio-mode both
```

The 20-second screen-plus-audio trial ended **incomplete**. It captured 410 unique desktop frames, encoded 581 frames, and reported 19 missed CFR deadline slots. It wrote 1,997 microphone packets; packet/mixer loss and terminal pipeline-failure counters were zero. Loopback was enabled, but no loopback packets were observed, so system-audio content was not demonstrated in this run.

The partial MP4 is 19.999967 seconds, H.264 1920x1080 at 30/1 with 581 frames, plus stereo 48 kHz AAC. FFprobe and full FFmpeg decoding both exited successfully. The stream reports 7.34 Mbps average video and 192 kbps audio for this local MP4. The configured cloud AAC path is a separate 128 kbps encoder.

At test start, about 2.0 GB RAM was available. The probe recorded system memory load around 89–90% and 1.5–1.7 GB available during the run, process private bytes around 222 MiB, and DXGI local usage around 110–130 MB against a 7.73 GB process budget. Encoder output was produced for every accepted input, but there were 24 input-backpressure episodes with a maximum wait of about 156 ms. These correlated observations do not establish a single root cause. The app UI camera path was not used.

## Network check

One Ookla Speedtest run selected Jio/Pune and measured 14.83 Mbps down, 16.24 Mbps up, 6.5 ms latency, 0.8 ms jitter, and 0% reported packet loss. It sent only synthetic speed-test traffic, not screen/audio. This is a single short capacity sample, not a sustained upload test. It provides limited headroom for the requested 8 Mbps stream and does not prove RTMPS stability.

## Secure launch command

Run from the repository root in PowerShell 7.4 or newer. Use the RTMPS **base URL only** shown by YouTube Studio; do not append or paste the stream key in the command. If Studio's base URL matches the repository launcher default, the command is:

```powershell
Set-Location 'C:\Users\Admin\Videos\Recordings\screen-recorder'
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\manual\run_youtube_cloud_test.ps1 `
  -ExecutablePath .\build_youtube_check\Release\ScreenRecorder.exe `
  -IngestBaseUrl 'rtmps://a.rtmps.youtube.com:443/live2'
```

The script then prompts locally with hidden key entry. In the app, select **YouTube** (cloud only), 1080p30/8 Mbps, and turn the camera off for the initial attempt. Do not choose Both. Before pressing Start, confirm YouTube Studio's auto-start is disabled and the stream visibility is Private. Start the encoder only after the explicit test authorization; wait for preview before manually using Go Live as appropriate for the selected Studio mode.

## Outcome and limits

No YouTube connection was opened and no screen/audio was transmitted. The baseline ended incomplete under high memory load, so the first real streaming test was held. The app's camera preview/composition regression remains untested in this preflight. Current GitHub Actions includes an active Windows workflow triggered by every push; this report is local-only and was not pushed.
