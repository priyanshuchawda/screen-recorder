# Overlapped ASR pipe cancellation safety

Date: 2026-12-16

## Change

`TranscriptionJob` previously called `CancelIoEx` for pending named-pipe connect/read operations and could leave the scope without waiting for completion. `CancelIoEx` only requests cancellation: Windows may still complete the I/O, and the `OVERLAPPED`, event, and buffers must remain valid until that completion is observed.

The new `src/streaming/overlapped_io.h` helper calls `CancelIoEx` and then `GetOverlappedResult(..., TRUE)` to reap the outstanding operation. A completion race is handled by accepting normal completion, while `ERROR_OPERATION_ABORTED` is reported as cancellation. `TranscriptionJob::run` uses the helper on all its pending-I/O cancellation paths before those resources leave scope.

The production model-startup deadline remains 15 minutes. It is injectable only to make timeout behavior practical to test; no overall ASR inference timeout was added.

## Regression coverage

- `OverlappedPipeReadTest.CancellationWaitsUntilPendingReadIsReaped`
- `OverlappedPipeReadTest.CompletionRaceReturnsCompletedReadInsteadOfAssumingCancellation`
- `TranscriptionJobProcessTest.StartupDeadlineCancelsPendingWorkerReadAndTerminatesChild`
- `TranscriptionJobProcessTest.CancellationAfterModelStartTerminatesOwnedWorkerProcess`
- `TranscriptionJobProcessTest.MalformedWorkerEventCannotReportCompletion`

The process tests use a small test-only worker executable and synthetic one-byte AAC input. They do not require Python, model files, private recordings, or credentials.

## Local Windows verification

Built `unit_tests` and `asr_worker_stub`, then ran the complete CTest matrix sequentially:

| FFmpeg streaming | Configuration | Result |
| --- | --- | --- |
| Enabled | Debug | 581/581 passed, 51.02 s |
| Disabled | Debug | 564/564 passed, 48.23 s |
| Enabled | Release | 581/581 passed, 42.69 s |
| Disabled | Release | 564/564 passed, 45.20 s |

The FFmpeg-disabled build directory was reconfigured using the locally available CMake 4.5.1 because the system CMake 4.4.4 does not meet the repository's minimum version. The existing build directories were retained.

Reproduction from the repository root (PowerShell):

```powershell
cmake --build build_ffmpeg_aac --config Debug --target unit_tests asr_worker_stub -j 8
ctest --test-dir build_ffmpeg_aac -C Debug --output-on-failure
cmake --build build_ffmpeg_aac --config Release --target unit_tests asr_worker_stub -j 8
ctest --test-dir build_ffmpeg_aac -C Release --output-on-failure
cmake --build build_ffmpeg_disabled --config Debug --target unit_tests asr_worker_stub -j 8
ctest --test-dir build_ffmpeg_disabled -C Debug --output-on-failure
cmake --build build_ffmpeg_disabled --config Release --target unit_tests asr_worker_stub -j 8
ctest --test-dir build_ffmpeg_disabled -C Release --output-on-failure
```

The disabled configuration's CMake configure step used CMake 4.5.1 from `%TEMP%\screen-recorder-cmake-4.5.1\cmake-4.5.1-windows-x86_64\bin` with `SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=OFF`.

## Scope and limitations

This change closes the `OVERLAPPED` lifetime hole for the current transcription pipe paths. It does not add a persistent transcription queue, GPU encoder concurrency, camera GPU composition, or live YouTube validation. No Python worker/model inference or real broadcast was run. GitHub Actions were not changed or run.

## References

- Microsoft: [CancelIoEx function](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)
- Microsoft: [GetOverlappedResult function](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-getoverlappedresult)
