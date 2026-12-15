# ASR desktop integration hardening — 2026-12-16

## Scope

This milestone adds a persisted desktop setting for automatic English transcription, exposes running/cancel/retry state in the native UI, strengthens the ASR child-process boundary, validates actual worker success, and removes the machine-specific default Qwen model path.

The worker remains an asynchronous post-recording process using the existing `uv` environment. The local and YouTube recording pipelines retain compressed AAC only when transcription is enabled. The local probe has an opt-in wait switch for end-to-end verification; normal recording finalization remains asynchronous.

## Implementation

- `src/app/app_settings.h`, `src/app/settings_dialog.cpp`: persisted automatic transcription toggle, default off.
- `src/app/main.cpp`: progress/status display, recording controls disabled during ASR, cancel action, and click-to-retry for a failed/cancelled job.
- `src/controller/session_controller.h`, `src/controller/session_controller.cpp`: settings propagation, lifecycle accessors, retry/cancel, and no AAC retention when automatic transcription is disabled.
- `src/streaming/transcription_job.h`, `src/streaming/transcription_job.cpp`: explicit job outcome, JSON event handling, exit-code/output validation, bounded process wait, explicit inherited-handle allowlist with `STARTUPINFOEXW`, RAII handle ownership, Job Object process-tree ownership, and removal of credential-like variables from the child environment.
- `tools/youtube_worker/postprocess_worker.py`: model path must be configured; no machine-specific default.
- `CMakeLists.txt`: refresh copied Python worker files for each app/probe build so source updates are included without a clean build.
- `tests/unit/test_app_settings.cpp`: default and persistence regression coverage.
- `tests/manual/desktop_ui_smoke.cpp`: smoke coverage for the transcription setting control.

## Reproduction

Run from a Windows developer shell with the existing Visual Studio 2026 generator, MSVC 19.52+, Windows SDK 10.0.28000+, and the repository's existing FFmpeg SDK configuration. Python tests use `uv`; no system Python environment is created.

```powershell
cmake -S . -B build_ffmpeg_aac -DCMAKE_CONFIGURATION_TYPES='Debug;Release' `
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST='<existing local googletest source>'
cmake --build build_ffmpeg_aac --config Release --target ScreenRecorder unit_tests
ctest --test-dir build_ffmpeg_aac -C Release --output-on-failure

cmake -S . -B build_ffmpeg_disabled -DCMAKE_CONFIGURATION_TYPES='Debug;Release' `
  -DSCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=OFF `
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST='<existing local googletest source>'
cmake --build build_ffmpeg_disabled --config Release --target ScreenRecorder unit_tests
ctest --test-dir build_ffmpeg_disabled -C Release --output-on-failure

uv run --no-project --python C:\Python314\python.exe -- `
  python -m unittest discover -s .\tools\youtube_worker\tests
```

Desktop UI smoke:

```powershell
cmake --build build_ffmpeg_disabled --config Release --target ScreenRecorderUiSmoke desktop_ui_smoke
.
build_ffmpeg_disabled\Release\desktop_ui_smoke.exe `
  .\build_ffmpeg_disabled\Release\ScreenRecorderUiSmoke.exe '<empty temporary output directory>'
```

Local recording-to-transcript smoke (no YouTube connection): set `SR_ASR_PYTHON`, `SR_QWEN_ASR_MODEL`, `SR_UV_EXECUTABLE`, and `SR_ASR_FFMPEG` to existing local installations; then run:

```powershell
$env:SR_AUTO_TRANSCRIBE = '1'
$env:SR_PROBE_WAIT_FOR_TRANSCRIPTION = '1'
.
build_ffmpeg_disabled\Release\recording_probe.exe '<temporary output directory>' 20 `
  --profile 1280x720@30@4000000 --audio-mode loopback-only
```

The wait variable is for this local probe only. Normal desktop recording queues ASR in the background. Use synthetic or otherwise non-sensitive audio for verification; do not commit captured media or transcripts.

## Results

Environment reported by the local probe: MSVC 19.52.37032.0, Windows SDK 10.0.28000.0, x64, Release, C++23. Target laptop: Intel Core i7-1255U, Iris Xe, 16 GB RAM.

| Check | Result |
| --- | ---: |
| FFmpeg-enabled Release CTest | 573/573 passed |
| FFmpeg-disabled Release CTest | 556/556 passed |
| FFmpeg-enabled Debug CTest | 573/573 passed |
| FFmpeg-disabled Debug CTest | 556/556 passed |
| Python worker tests via `uv` | 13/13 passed |
| Desktop UI smoke | Passed; settings dialog and recording controls verified |
| Local 720p30 recording-to-ASR probe | Exit 0; recording outcome complete; ASR wait reported completed=1 |
| Captured / CFR encoded / dropped frames | 418 / 599 / 0 |
| Audio packets | 1,996 |
| AAC sidecar / TXT / JSON | 326,040 / 6 / 430 bytes |
| ASR JSON validation | Valid JSON with one segment |

The short synthetic probe validates lifecycle and output production, not transcription accuracy. Word-level alignment was not produced in this run, so no SRT/VTT result is claimed. The test did not measure GPU utilization, ASR throughput under load, or long-duration behavior. Temporary recording, AAC, transcript, JSON and smoke reports were kept outside the repository and are not included.

Build warnings observed were existing alignment-padding and unused/conversion warnings; both Release configurations built successfully.

Sanitized per-test CTest logs for the Debug runs are stored beside this report. Release totals are recorded above; the Release CTest logs are generated under each build directory by rerunning the documented `ctest` commands.

## Known limitations

- The AAC retention path is still bounded in memory and writes the sidecar after recording stops; incremental sidecar storage is not part of this milestone.
- Local recording still has a separate AAC encoding stage for transcription.
- Only one transcription job runs at a time; a persistent multi-recording job manifest is not implemented.
- ASR requires the user to configure the existing interpreter, model and FFmpeg locations. Defaults are not machine-specific.
- SRT/VTT require valid alignment timings.
- No real YouTube broadcast or archive was started or verified.
- Asynchronous native D3D12 encoding, GPU-native camera processing, native HEVC, and recovery completeness remain separate unfinished workstreams.

## Technical reference

- Microsoft process creation and explicit inherited-handle lists: <https://learn.microsoft.com/en-us/windows/win32/procthread/creating-processes>
- Microsoft Job Objects: <https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects>
- `uv` command reference: <https://docs.astral.sh/uv/reference/cli/>
