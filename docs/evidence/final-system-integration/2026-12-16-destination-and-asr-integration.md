# Destination fan-out and desktop ASR validation — 2026-12-16

## Implemented in this milestone

- Added a persisted **Both (Local + YouTube)** destination to the native settings menu.
- Routed app settings tests through the production INI load/save methods and changed test INI files to unique temporary names to avoid cross-run collisions.
- Routed the same Media Foundation H.264 output to the local MP4 writer and the optional RTMPS sink. Each sink keeps its own bounded worker/queue.
- Made runtime sink failures independent: a cloud failure leaves the local output running, and a local writer failure leaves cloud submission running. The app reports per-output failure and does not claim that a finalized RTMPS transport proves a YouTube archive is available.
- Corrected a video-output accounting fall-through that marked a successfully submitted cloud-only encoded sample as a local mux failure.
- Hardened the local ASR postprocessor to parse and validate the JSON schema, stage files in a temporary directory, remove stale subtitle files when alignment is unavailable, and publish JSON last as the completion marker.
- Replaced blocking worker event-pipe reads with overlapped named-pipe reads while retaining the process Job Object and explicit inherited-handle list. Worker inference has no arbitrary overall timeout; model startup is separately bounded and cancellation terminates the worker job.

## Local verification

Host: Windows 11 Home, build 26300; Intel Iris Xe Graphics, driver `32.0.101.7095`; Chrome `158.0.8127.108`; MSVC `19.52.37032.0`; Windows SDK `10.0.28000.0`; C++23.

| Configuration | Result |
|---|---:|
| FFmpeg enabled, Release | 576/576 CTest passed |
| FFmpeg enabled, Debug | 576/576 CTest passed |
| FFmpeg disabled, Release | 559/559 CTest passed |
| FFmpeg disabled, Debug | 559/559 CTest passed |
| YouTube worker tests via `uv` | 15/15 passed |

The final output routing and settings persistence changes were rebuilt in FFmpeg-enabled and disabled Release and Debug configurations. CTest totals were read from each completed test log. Python tests ran with `uv run --no-project`.

### Local recording-to-ASR smoke

Reproduction used the existing `recording_probe` and the configured local `uv` environment/model; no YouTube URL, account, stream key, or network broadcast was used. The run used a 20-second 640×360@15, 1 Mbps profile and no physical audio source. ASR processed the resulting silent AAC track.

```text
event=probe_transcription_wait completed=1
Stopped; outcome=complete startup_delay_ms=0 startup_delay_triggered=0 expected_drain_timeout=0 captured=247 encoded=300 dropped=0 audio_packets=1998
event=benchmark_workload_summary scenario=motion external=0 paints=252 elapsed_ms=36640
```

FFprobe reported a 19.999933-second H.264 640×360 video stream and 48 kHz stereo AAC. Full FFmpeg decode to a null output exited 0. ASR emitted fresh schema-version-1 English JSON with one segment; text was 14 bytes, JSON 474 bytes, and the retained AAC sidecar 326,389 bytes. The text itself is intentionally not included. No aligned words were reported, so no SRT/VTT result is claimed. This silent-input smoke checks desktop process lifecycle and artifact validation, not recognition accuracy.

An earlier probe run, before the accounting fix, was incomplete and produced only two capture frames. Its diagnostic identified `stage=video_mux`; that exposed the fall-through corrected above. The clean rerun after the fix completed with zero dropped frames.

Generated MP4, AAC, transcript and logs remain in temporary local directories outside the repository; none are included in the repository.

## Chrome D3D12 relevance

Chrome 158's Windows hardware video encoder is a useful architectural reference. Its documented implementation manages reference pictures and codec headers in the application, uses D3D12 video processing for GPU-resident inputs, and falls back to Media Foundation when its platform/GPU/driver conditions are not met. This supports our experimental direction but does not prove our recorder's custom encoder is faster or production-ready. This host meets the documented OS/GPU class and has Chrome 158 installed; the active encoder for a Chrome workload was not independently inspected in `chrome://media-internals`.

References:

- https://developer.chrome.com/blog/d3d12-video-encoding
- https://chromium.googlesource.com/chromium/src/+/HEAD/media/gpu/windows/d3d12_video_encode_delegate.cc

## Limitations and remaining work

- Both-mode has not yet been tested against a live YouTube endpoint; no broadcast was started. It also encodes AAC separately for the local MP4 writer and RTMPS sink.
- Native D3D12 encoding is still a serial experiment; genuinely in-flight frames and a measured asynchronous implementation remain unfinished.
- Camera composition remains on its existing CPU/GDI path.
- Network reconnect tests have not established complete source-to-archive preservation.
- ASR still uses a single in-memory audio retention/job path; persistent multiple-job manifests and incremental AAC storage are unfinished.
- This milestone does not select a production encoder backend or establish performance superiority over Media Foundation.
