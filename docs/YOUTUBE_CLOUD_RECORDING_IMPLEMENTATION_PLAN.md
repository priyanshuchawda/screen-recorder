# YouTube Cloud Recording and Local Transcription

Status: M0 audit complete; M1 packet-contract foundation implemented and
validated. No production recording path has been changed.

This document records the repository audit and implementation decisions for
GitHub issue #175. It is intentionally explicit about work that remains
unverified. The target is Windows x64; Fedora is outside this feature scope.

## Repository baseline

- Starting commit: `8af62d66bd878c61d12ce0d488d8bead83547dfb` (current `main`).
- Current app is native C++23 / Win32, Windows Graphics Capture, D3D11, Media
  Foundation, Quick Sync, WASAPI and an asynchronous MP4 `MuxWriter`.
- `VideoEncoder::encode_frame` and the async MFT drain produce H.264
  `IMFSample`s with media timestamps. `SessionController` sends those samples
  directly to `MuxWriter::write_video`.
- `MuxWriter` accepts interleaved PCM/float PCM audio and asks the Media
  Foundation Sink Writer to encode AAC internally. The recorder does not
  currently publish encoded AAC packets to a second sink.
- There is no YouTube API, OAuth, RTMP(S), FFmpeg library or Python-worker
  integration in the application. FFmpeg is used by development verification
  tools only.
- The existing test project discovers unit sources with CMake globbing.
- The validated inference environment is
  `C:\Tools\python-stack\environments\inference\.venv\Scripts\python.exe`;
  it reports OpenVINO `2026.5.1` and OpenVINO GenAI `2026.5.1.0`. The validated
  Qwen3-ASR FP16 IR directory exists at
  `C:\Tools\models\asr\Qwen3-ASR-1.7B-FP16-OV`.
- The checked-in validation script returns transcript text through
  `pipe.generate(...).texts`; that validation does not establish subtitle
  timestamps or alignment quality.

## Architecture decisions

1. Keep the capture and Quick Sync video encoder single-pass. Introduce a
   bounded encoded-packet dispatch boundary after video encoding, with explicit
   PTS, duration, keyframe/configuration metadata, ownership and byte budgets.
2. Preserve the current local MP4 path as the first sink and default. Cloud-only
   mode must never quietly create or spool a video file. Hybrid mode fans out
   the same encoded video packet when format compatibility permits.
3. For the first streaming prototype, compare a small dynamically linked
   LGPL-only FFmpeg build (`libavformat` plus the minimum dependencies) against
   another maintained native RTMPS client. Do not download/build or add it to
   the product until codec extradata, TLS/SNI, deployment, measured overhead
   and LGPL source redistribution obligations are documented. Do not use GPL
   components such as `libx264`.
4. Audio is the largest media-pipeline design question: the existing Sink
   Writer hides AAC output. Prototype a Windows Media Foundation AAC encoder
   before changing local muxing; compare it with FFmpeg's native AAC encoder.
   The chosen path must retain a single authoritative mixed-audio timeline,
   bounded compressed-audio retention, and correct local/cloud synchronization.
5. Use system-browser Google desktop OAuth with PKCE, loopback redirect,
   unpredictable state, least privilege, DPAPI/Credential Manager storage and
   token/key redaction. Keep OAuth client ID configuration outside secrets and
   source-controlled machine configuration. A Google Cloud project/client and
   YouTube-enabled test channel will be required for real integration tests.
6. Create a broadcast and stream, bind them, send RTMPS, and report `LIVE` only
   after YouTube reports the bound stream `active` and the broadcast transition
   completes. Handle privacy explicitly. The current feature request specifies
   **Unlisted** as the initial UI default; Private must be available, and Public
   always requires an explicit choice. Explain that unlisted links are
   accessible to anyone who has them.
7. The supported Qwen3-ASR inference test currently returns text, not verified
   word/segment times. YouTube caption upload requires timed captions; API
   auto-sync is deprecated. Investigate a compatible local forced aligner
   without downloading a new large model until its size, licensing, OpenVINO
   compatibility and value are presented and accepted. Never synthesize
   timestamps by spreading words uniformly across a segment.
8. Keep recording and transcription state machines separate. Release recorder
   GPU resources and stop the broadcast before loading the ASR model, whose
   measured GPU-memory use is large. Keep compressed audio within an explicit
   limit; on exhaustion, fail visibly or use an explicitly enabled audio-only
   recovery file, never silently discard the transcript prefix.

## Milestones

- [x] M0: Inspect issue #175, recording/controller/writer boundaries, current
  build dependencies, local inference environment and official API behavior.
- [x] M1: Capture Debug/Release baseline results on the exact starting commit;
  add packet and sink interfaces/tests without changing the production path.
- [ ] M2: Prove a minimal RTMPS + FLV H.264/AAC prototype with a bounded local
  test endpoint; document dependency and license configuration.
- [ ] M3: Add encoded audio output and bounded local/cloud fan-out while keeping
  the current local recording behavior as the default.
- [ ] M4: Add OAuth credential storage and YouTube broadcast orchestration;
  validate mocked API flows before using a private/unlisted test broadcast.
- [ ] M5: Add destination/settings/live/post-processing UI and history.
- [ ] M6: Retain compressed audio, integrate one supervised Python ASR worker,
  cancellation/progress/recovery, and prove timestamp generation before
  enabling caption upload.
- [ ] M7: Add mock integration tests, local RTMPS tests, real account/channel
  tests and measurable local/cloud/hybrid performance comparisons.

## Acceptance and explicit limitations

### M1 evidence (2026-12-14)

- Starting commit baseline in the existing sibling build: 535/535 Debug and
  534/534 Release tests passed before feature changes.
- Feature branch configured using CMake 4.5.1, MSVC 19.52.37032.0,
  MSVC toolset 14.52.37025 and Windows SDK 10.0.28000.0. The CMake archive
  SHA-256 matched Kitware's published release checksum.
- Four new `EncodedPacket` tests passed directly. Full feature-branch CTest:
  538/538 Debug and 538/538 Release passed, including pipeline-wake and
  integration test executables. The application and test targets built in
  both configurations.
- Existing warnings surfaced in bounded-queue alignment and unrelated test
  conversion/unused-variable code; no warning was reported in the new packet
  contract or its tests.
- The packet/sink interfaces are currently a tested contract only. They are
  not connected to `SessionController`, the Media Foundation encoder, or
  `MuxWriter`; no RTMPS, OAuth, UI, audio retention, transcription, caption
  upload, hardware or live-channel validation has occurred.
- A local tool inventory found FFmpeg `9.1-full_build-www.gyan.dev`; its build
  configuration includes `--enable-gpl` and static linking, and it exposes
  RTMPS, FLV, H.264 Quick Sync and Media Foundation AAC encoders. It is a
  GPL-enabled developer tool, not a product dependency candidate as
  configured. A 4-second synthetic
  H.264/AAC FLV stream was sent to an FFmpeg localhost RTMP listener: sender
  and receiver exited successfully. The captured FLV was independently probed
  and fully decoded: 120 H.264 frames at 30 FPS, 189 AAC packets at 48 kHz, and
  monotonic per-stream DTS ending at 3.988 s (video) and 4.010 s (audio). This
  confirms only the installed FFmpeg plain-RTMP/FLV local probe; it does not
  validate RTMPS, the recorder's encoder packets, YouTube, performance, or a
  redistributable LGPL build. No new FFmpeg package was downloaded. Current
  Windows shared LGPL prebuilt bundles are around 79.4 MiB before pruning, but
  are broad bundles rather than an accepted minimal product dependency
  ([FFmpeg-Builds releases](https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases)).

The cloud-only acceptance gate includes file-I/O tracing proving there is no
full local video file or video spool; merely seeing no `.mp4` filename is not
enough. Reconnect tests must report irrecoverable media and wait for a valid
keyframe/configuration before resuming. YouTube archive readiness and caption
upload are asynchronous and must not be represented as complete prematurely.

No OAuth client, account authorization, private broadcast, caption upload,
forced-aligner model, streaming dependency or hardware/network benchmark has
been configured or tested yet. Do not describe the feature as implemented
until its actual end-to-end acceptance flow passes on the target Windows
hardware and an authorized YouTube test channel.

## Research references (checked 2026-12-14)

- [YouTube Live broadcast lifecycle](https://developers.google.com/youtube/data/live/life-of-a-broadcast)
- [YouTube broadcast/stream implementation](https://developers.google.com/youtube/data/live/guides/implementation/broadcasts-and-streams)
- [YouTube RTMPS ingestion](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion)
- [Live stream resource and health states](https://developers.google.com/youtube/data/reference/rest/v3/liveStreams)
- [Google OAuth for desktop applications](https://developers.google.com/identity/protocols/oauth2/native-app)
- [YouTube caption upload (`captions.insert`)](https://developers.google.com/youtube/data/reference/rest/v3/captions/insert)
- [Qwen3-ASR models and forced alignment](https://github.com/QwenLM/Qwen3-ASR)
- [FFmpeg licensing guidance](https://www.ffmpeg.org/legal.html)
