# Local Windows recording probe

The opt-in `recording_probe` exercises the production capture, microphone,
loopback, encoder, and muxer on the current Windows device. Its small animated
window provides a visible motion reference. By default it records the real
desktop and both audio sources, so use a private disposable directory and do
not publish the output. It never uploads a recording. The probe is not part of
the default build or CTest run.

From the repository root in PowerShell:

```powershell
cmake --build build --config Release --target recording_probe
$probeOutput = Join-Path $env:TEMP ('screen-recorder-probe-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $probeOutput | Out-Null
.\build\Release\recording_probe.exe $probeOutput 150 15
```

For isolated audio-source checks, select `both`, `loopback-only`, or
`microphone-only`. Disabled sources are not initialized or started. The
production application continues to use both sources by default.

```powershell
.\build\Release\recording_probe.exe $probeOutput 20 `
  --profile 640x360@15@1000000 --audio-mode loopback-only
```

For an active loopback check, play a known low-level digital signal through the
selected Windows render endpoint during the recording, then verify nonzero
loopback packet counts and the decoded AAC waveform. A valid AAC stream without
the expected signal is not an active loopback pass.

For hardware pause-path checks, add `--pause-resume` to pause for three seconds
and then resume, or `--stop-paused` to request stop while paused. Use at least
six seconds for either scenario; the probe requires a `complete` result.

```powershell
.\build\Release\recording_probe.exe $probeOutput 30 15 --pause-resume
.\build\Release\recording_probe.exe $probeOutput 30 15 --stop-paused
```

To validate the one-time slow-start CFR bootstrap with real hardware encoding and
an MP4, request a delay before the first GPU conversion. The delay is compiled
only into the opt-in probe core. These runs record the desktop and microphone;
use a private disposable output directory. Test 30 and 60 FPS separately:

```powershell
.\build\Release\recording_probe.exe $probeOutput 20 --fps 30 --startup-delay-ms 70
.\build\Release\recording_probe.exe $probeOutput 20 --fps 60 --startup-delay-ms 500
```

The probe fails if the delay was not triggered or if the recording outcome is
not `complete`. Check the diagnostics for `video_timeline_started` and
`video_startup_hold_completed`, then use FFprobe to confirm consecutive video
packet timestamps and nominal frame durations, with audio remaining on the
shared session clock. Repeat with 70 ms at 60 FPS and 500 ms at 30 FPS if the
first two runs pass.

Keep the animated window visible and wait for the process to stop. The output
path and counters are printed to the console; the diagnostics file is under
`_diagnostics` in the supplied output directory. Check the entire video for
changing marker motion, listen to both audio sources, and compare stream
durations and packet timestamps with `ffprobe`. Check logs for stalled writes,
queue drops, and the stop/finalize summary. A run without audible input does
not establish microphone intelligibility or loopback quality.

To exercise audio-writer stall handling with an injected delay, build
the same probe and set the following variables only in the test shell before
running it. An 18-second stall is longer than the writer's 15-second queued-media
drain deadline; expect a retained partial MP4 and use `--expect-drain-timeout`.
Shorter injected stalls can be used to exercise the watchdog without asserting a
drain timeout, but queue saturation can still trigger terminal media loss first.

```powershell
$env:SR_PROBE_STALL_AUDIO = '1'
$env:SR_PROBE_STALL_AUDIO_MS = '18000' # optional; 1–120000 ms, default 18000
$env:SR_PROBE_STALL_AUDIO_AFTER_WRITES = '20' # let initial media reach the sink first
.\build\Release\recording_probe.exe $probeOutput 60 --expect-drain-timeout
Remove-Item Env:SR_PROBE_STALL_AUDIO
Remove-Item Env:SR_PROBE_STALL_AUDIO_MS -ErrorAction SilentlyContinue
Remove-Item Env:SR_PROBE_STALL_AUDIO_AFTER_WRITES -ErrorAction SilentlyContinue
```

Pass `15` as the optional third argument to use the 360p/15 fps profile;
omit it to use 1080p/60 fps. If the active-write watchdog fires, diagnostics
should report `event=recording_loss stage=watchdog_mux_write_stall`; a queue
rejection can instead latch terminal loss before the watchdog fires. The probe
should request a stop and finalize after the injected delay returns. The delay is compiled only into a
separate probe-only copy of the recording core, never the production app. The
probe exits with a failure if the requested injection was not actually triggered
or if its expected outcome is not observed. With `--expect-drain-timeout`, it
requires `failed_partial_kept`, exact packet reconciliation and a decodable
partial. Without that flag, it expects `incomplete`; queue saturation may still
cause a drain timeout if the active write outlasts the drain deadline. A normal
run must report `complete`.
A permanently blocked operating-system call cannot be safely
interrupted by this watchdog; the partial file may still require recovery.

To exercise the writer's 15-second queued-media drain deadline, use disposable
probe content and an injected delay of at least 18 seconds. The probe expects
`failed_partial_kept`, checks for `writer_drain_timed_out=1`, and requires the
diagnostics to satisfy `accepted = written + discarded`. It also requires a
nonempty retained `.partial.mp4`, then probes and fully decodes it with FFprobe
and FFmpeg. Ensure both executables are on `PATH` before this test:

```powershell
$env:SR_PROBE_STALL_AUDIO = '1'
$env:SR_PROBE_STALL_AUDIO_MS = '18000'
$env:SR_PROBE_STALL_AUDIO_AFTER_WRITES = '20'
.\build\Release\recording_probe.exe $probeOutput 60 --fps 30 --expect-drain-timeout
Remove-Item Env:SR_PROBE_STALL_AUDIO
Remove-Item Env:SR_PROBE_STALL_AUDIO_MS
Remove-Item Env:SR_PROBE_STALL_AUDIO_AFTER_WRITES
```

This verifies the queue-drain timeout, packet accounting, and best-effort
partial-file recovery after the injected active write returns. It does not test safely interrupting a
permanently hung operating-system or vendor-driver call; the worker remains
joined and retains its COM resources until that call returns.

## Local RTMP midstream failure injection

Build the FFmpeg-enabled manual packet passthrough probe, ensure `ffmpeg.exe` is on PATH, then run this loopback-only script. It creates a short H.264/AAC source under TEMP, starts an FFmpeg RTMP listener on localhost, terminates that listener after packet delivery begins, and verifies visible failure plus reconciled accepted-packet accounting with reconnect explicitly disabled. Temporary source and logs are removed on exit. This tests local RTMP failure handling; it does not test RTMPS/TLS or YouTube archive recovery.

```powershell
pwsh -NoProfile -File .\tests\manual\run_rtmp_midstream_disconnect.ps1
```

## Local RTMP reconnect and keyframe recovery

Build the same FFmpeg-enabled probe and ensure `ffmpeg.exe` is on PATH. This loopback test stops the RTMP listener during a paced stream, restarts it on the same port, and checks that the sender reconnects, resumes from a queued video keyframe, completes and reconciles packet accounting.

```powershell
pwsh -NoProfile -File .\tests\manual\run_rtmp_reconnect.ps1
```

The test validates a local RTMP listener restart only. It does not validate RTMPS/TLS, YouTube ingest behavior, or remote archive continuity.

## WGC surfaces through native D3D12 H.264

Build the opt-in native probe with the repository's CMake 4.5.1 toolchain. It captures the current display, converts frames through the normal D3D11 video processor, imports the shareable NV12 pool resources into D3D12, and encodes them through the isolated native D3D12 H.264 experiment. The required output is a short compressed test bitstream; use TEMP and remove it after validation.

```powershell
& 'C:\Tools\cmake\4.5.1\cmake-4.5.1-windows-x86_64\bin\cmake.exe' --build .\build_ffmpeg_aac --config Release --target wgc_native_d3d12_probe
.\build_ffmpeg_aac\Release\wgc_native_d3d12_probe.exe "$env:TEMP\sr-wgc-native-d3d12.h264"
ffprobe -v error -f h264 -framerate 30 -count_frames -select_streams v:0 `
  -show_entries stream=codec_name,profile,width,height,nb_read_frames -of default=nw=1 `
  "$env:TEMP\sr-wgc-native-d3d12.h264"
ffmpeg -v error -f h264 -framerate 30 -i "$env:TEMP\sr-wgc-native-d3d12.h264" -f null -
Remove-Item "$env:TEMP\sr-wgc-native-d3d12.h264"
```

This validates actual WGC-derived GPU resources through native D3D12 H.264, not production readiness. The current prototype waits for D3D11 work on the CPU and encodes one frame at a time; measure performance only after adding asynchronous shared-fence scheduling. Do not run while sensitive desktop content is visible because captured frames are encoded into the temporary bitstream.
