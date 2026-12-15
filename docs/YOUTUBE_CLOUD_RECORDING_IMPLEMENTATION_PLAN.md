# YouTube Cloud Recording and Local Transcription

Status: M0 audit complete; packet/lifecycle contracts, an optional
worker-backed FFmpeg FLV sink, and a separately tested Media Foundation AAC
packet encoder are available behind the opt-in streaming build. Production
recording path remains unchanged.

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
- There is no YouTube API, OAuth or Python-worker integration in the
  application. The optional FFmpeg sink is a separate prototype and is not
  linked into the production app or recorder core.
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
   The opt-in prototype accepts the mixer's float PCM, converts it to the
   documented PCM16 input, and emits raw AAC access units with the encoder's
   AudioSpecificConfig. This proves a packet source exists, but it is not yet
   connected to SessionController or the MP4 writer. The chosen path must
   retain one authoritative mixed-audio timeline, bounded compressed-audio
   retention, and correct local/cloud synchronization.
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
9. Keep the FFmpeg dependency opt-in. The initial development SDK is isolated
   outside the repository and the normal local-only build remains independent
   of it. Retain licensing notices and corresponding-source/build-configuration
   obligations before distributing any FFmpeg-based binary.

## Milestones

- [x] M0: Inspect issue #175, recording/controller/writer boundaries, current
  build dependencies, local inference environment and official API behavior.
- [x] M1: Capture Debug/Release baseline results on the exact starting commit;
  add packet and sink interfaces/tests without changing the production path.
- [ ] M2 (in progress): Validate the opt-in FFmpeg sink, FLV packet passthrough,
  and RTMPS/TLS behavior. Local RTMPS receiver and successful network publish
  remain open. A standalone Media Foundation AAC encoder now emits tested raw
  AAC packets and ASC; production packet extraction/fan-out remains open.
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

## FFmpeg SDK investigation (2026-12-14)

The user approved downloading the pinned LGPL shared SDK for development,
keeping it isolated, and deferring pruning/custom compilation until the
streaming architecture is demonstrated. The SDK is stored under
`C:\Tools\screen-recorder-deps\ffmpeg-9.1-lgpl-shared`, outside this Git
checkout. It is not committed; no global PATH or FFmpeg installation changed.

- Package: FFmpeg `n9.1-34-g0cad0744d7-20261214`, release
  `autobuild-2026-12-14-12-45`; archive size 82,802,379 bytes; SHA-256
  `8bf817dd094cb899615703aeee9a677483000679261118ad839eaf0a702bb187`.
- Build configuration reports shared libraries enabled, static libraries
  disabled, `--enable-version3`, SChannel enabled, and neither `--enable-gpl`
  nor `--enable-nonfree`. It includes H.264 Media Foundation and Quick Sync,
  AAC and Media Foundation AAC encoders, FLV, RTMP/RTMPS and TLS. It does not
  include libx264. This is an LGPLv3 broad build, not a minimal build.
- PE dependency inspection established the runtime chain used by avformat:
  `avformat-63.dll` -> `avcodec-63.dll` and `avutil-61.dll`;
  `avcodec-63.dll` -> `avutil-61.dll` and `swresample-7.dll`;
  `swresample-7.dll` -> `avutil-61.dll`. The optional ABI smoke therefore
  copies only these four FFmpeg DLLs. `avfilter`, `avdevice` and `swscale` are
  outside this chain. These four DLLs in the broad package total about 121.7
  MB; the desired <=20 MB runtime remains a later unproven target.
- CMake integration is gated by `SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING`
  (default OFF) and `SCREEN_RECORDER_FFMPEG_ROOT`. `sr_ffmpeg_streaming` is
  currently for focused prototypes; it is not linked into the application or
  `screen_recorder_core`.
- The ABI smoke linked to the pinned MSVC import libraries, loaded the four
  copied DLLs and reported the expected majors: avformat 63, avcodec 63,
  avutil 61, swresample 7.
- `FfmpegFlvSink` is an optional worker-backed sink with a 64 MiB default
  bounded queue, a 2,048-packet ceiling, and a 20-second transport-open
  deadline. The byte budget includes queued plus one in-flight packet, and the
  packet ceiling also counts that in-flight packet. Submit returns Accepted,
  Backpressure or Failed; mux/network writes run on the worker. It currently
  accepts only H.264 AVCC with an AVCDecoderConfigurationRecord and raw AAC-LC
  with AudioSpecificConfig. It does not yet convert Annex-B H.264 or ADTS AAC,
  nor extract either format from the recorder's Media Foundation outputs. The
  worker currently copies each compressed packet once into FFmpeg's packet
  buffer. The first video packet must be a keyframe.
- A manual packet-passthrough probe used FFmpeg `h264_qsv` on Intel Iris Xe
  (device `8086:46a8`) and `aac_mf` to produce a four-second 640x360/30 FPS
  H.264 + 48 kHz AAC MP4. The sink remuxed 120 H.264 and 188 AAC access units
  into FLV without decoding or re-encoding. FFprobe counted 120 H.264 frames,
  reported 30/1 frame rate and 4.010-second duration; the output decoded fully
  with the pinned FFmpeg build. This validates the local FLV packet/timestamp
  path for the synthetic input format, not a ScreenRecorder capture or YouTube
  upload. The four FFmpeg-only unit tests and the manual remux/decode probe
  passed in both Debug and Release configurations.
- A pinned-SDK RTMPS probe to YouTube's public ingest hostname reached TLS,
  completed the RTMP handshake and received the server version and window
  acknowledgement. Publishing then failed as expected because no stream key
  was supplied. This demonstrates connectivity and protocol negotiation from
  this machine, not successful media publishing, broadcast activation, packet
  passthrough, or recording quality. No insecure verification override was
  used; peer verification is enabled by default in the TLS options. A local
  self-signed certificate was rejected by SChannel and was never added to the
  Windows trust store. This FFmpeg build does not support RTMPS listen mode, so
  a direct local RTMPS receive test remains open.
- `MfAacEncoder` is an opt-in prototype that accepts the recorder mixer's
  interleaved float samples, converts them to signed PCM16, and uses the native
  Media Foundation AAC-LC transform to produce raw AAC access units. It reads
  the AudioSpecificConfig from the documented 12-byte HEAACWAVEINFO tail in
  `MF_MT_USER_DATA` and returns packets using the shared 100 ns timestamp
  contract. Debug tests on this machine verified raw framing, ASC presence,
  packet ordering and approximately one second of output after draining. This
  does not yet validate sustained real-time audio, packet sharing with the MP4
  sink, synchronization against captured video, or network delivery.
- After adding the AAC prototype, the isolated local-only build completed with
  542/542 Debug and 542/542 Release CTest cases passing. In the FFmpeg-enabled
  build, the AAC encoder tests passed 2/2 and the FFmpeg sink tests passed 3/3
  in both Debug and Release. The AAC test uses a generated one-second 48 kHz
  stereo sine input; it is a format/timeline smoke check, not a quality or
  real-time performance benchmark. Existing queue-padding and test conversion
  warnings remain; the new AAC encoder/test produced no compiler warnings in
  the final Debug/Release builds.
- Earlier localhost plain-RTMP evidence used the machine's unrelated GPL
  FFmpeg CLI, not this pinned SDK; it is not evidence of RTMPS or product
  behavior.

### Lifecycle-state foundation

`src/streaming/workflow_state.h` defines independent recording and
transcription transitions plus an atomic compare/exchange lifecycle wrapper.
Unit tests exercise local start/stop, waiting for explicit LIVE confirmation,
reconnect transitions, idempotent concurrent duplicate transitions,
transcription failure/retry and subtitle stages. This is a state contract
only; no UI, worker or network side effects are connected yet.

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
- The encoded-packet contract and optional FFmpeg sink are not connected to
  `SessionController`, the Media Foundation encoder, or `MuxWriter`. No
  successful RTMPS media publish, OAuth, UI, audio retention, transcription,
  caption upload, app-path hardware or authorized live-channel validation has
  occurred.
- After adding the optional FFmpeg target and workflow-state tests, full CTest
  passed 542/542 Debug and 542/542 Release. The FFmpeg-enabled ABI/sink test
  group passed 4/4 in each configuration; the separate hardware packet-remux
  probe also passed in Debug and Release. These results do not imply that the
  unconnected application can stream.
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
  validate the recorder's encoder packets, performance or a successful YouTube
  stream. The pinned LGPL SDK was subsequently obtained and inspected above.

The cloud-only acceptance gate includes file-I/O tracing proving there is no
full local video file or video spool; merely seeing no `.mp4` filename is not
enough. Reconnect tests must report irrecoverable media and wait for a valid
keyframe/configuration before resuming. YouTube archive readiness and caption
upload are asynchronous and must not be represented as complete prematurely.

No OAuth client, account authorization, live YouTube broadcast, successful
RTMPS media publish, caption upload, forced-aligner model or hardware/network
benchmark has been configured or tested yet. The manual cloud-only vertical
slice is now wired in the feature branch, but the real encoder-to-YouTube
acceptance gate is still pending. Do not describe the feature as complete
until it passes on the target Windows hardware and an authorized YouTube test
channel.

### 2026-12-14 — Manual cloud-only vertical slice

- Added an opt-in `SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING` path to the native
  application. It reads one process-scoped `SR_YOUTUBE_RTMPS_URL`, accepts
  only RTMPS, removes the variable from the app process after reading it, and
  omits the URL/key from application diagnostics.
- Reuses the existing hardware H.264 MFT samples, converts Annex-B or
  four-byte length-prefixed NAL units to AVCC, and uses the negotiated
  sequence-header SPS/PPS. It rejects software encoder fallback and adaptive
  cadence for this prototype.
- Encodes the existing mixed audio timeline with the Media Foundation AAC
  encoder and queues H.264/AAC packets to the bounded FFmpeg FLV sink. Cloud
  mode skips output filename generation and `MuxWriter` initialization, so it
  does not create a local video recording.
- Added TLS peer verification, per-I/O timeouts, bounded sink finalization,
  stream-specific error/status handling, and local H.264 packetizer tests.
- The FFmpeg-enabled Release application and focused tests compiled locally;
  focused streaming tests passed 8/8. These results do not verify actual
  Media Foundation output from the Iris Xe encoder or a live YouTube archive.
- Next acceptance step: user launches the opt-in build with their own
  unlisted/private stream key entered locally, confirms preview and playback,
  and reports whether the archived stream and audio are correct. No key is to
  be sent through chat. No CI/CD workflows were changed.

## Research references (checked 2026-12-14)

- [YouTube Live broadcast lifecycle](https://developers.google.com/youtube/data/live/life-of-a-broadcast)
- [YouTube broadcast/stream implementation](https://developers.google.com/youtube/data/live/guides/implementation/broadcasts-and-streams)
- [YouTube RTMPS ingestion](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion)
- [Live stream resource and health states](https://developers.google.com/youtube/data/reference/rest/v3/liveStreams)
- [Google OAuth for desktop applications](https://developers.google.com/identity/protocols/oauth2/native-app)
- [YouTube caption upload (`captions.insert`)](https://developers.google.com/youtube/data/reference/rest/v3/captions/insert)
- [Qwen3-ASR models and forced alignment](https://github.com/QwenLM/Qwen3-ASR)
- [FFmpeg licensing guidance](https://www.ffmpeg.org/legal.html)
- [FFmpeg protocol documentation](https://ffmpeg.org/ffmpeg-protocols.html)
- [YouTube RTMPS ingestion requirements](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion)

### 2026-12-15 — OAuth/UI, bounded AAC retention, and local ASR progress

- Added an opt-in native Local/YouTube selector and Connect/Disconnect account
  action. The action launches the Python helper using the machine's existing
  `uv` and Python 3.14; account tokens remain DPAPI-protected and separate from
  the uploader's plaintext token. The uploader's installed-app flow was
  reviewed without reading token contents; its OAuth client has a loopback
  redirect and can be reused by path.
- Added mockable official Live API operations for channel lookup, broadcast and
  stream creation/binding, active-state checks, transitions, and caption upload.
  YouTube's current API requires the bound stream to be `active` before a live
  transition, and provides a dedicated `rtmpsIngestionAddress`; these are
  enforced by the worker.
- AAC packets accepted by the cloud sink are shared into a 256 MiB bounded RAM
  retention buffer. It preserves the earliest audio and records incomplete
  retention on overflow. The snapshot is not yet handed to the transcription
  worker, and no AAC-to-WAV decode path or post-stop orchestration is connected.
- The local Qwen3-ASR FP16 worker ran one existing public 15-second English WAV
  on Intel Iris Xe and returned text (15.75 s measured inference). This is an
  API/device smoke check, not an accuracy benchmark or user-recording test.
- A timestamp investigation found the installed forced-aligner graph is not a
  GenAI-compatible split export. GenAI 2026.5 needs separate audio encoder,
  text embeddings and language-model XMLs plus config. The worker now detects
  the mismatch and refuses to create timed subtitles; it does not fabricate
  timestamps. No new model was downloaded. The worker unit tests cover bundle
  detection, language mapping, cue grouping, cue bounds, and mocked Live API
  calls. Caption upload has not been exercised against a live channel.
- The build option remains opt-in. Manual RTMPS remains available. The API
  worker and settings do not yet orchestrate broadcast creation, hand the
  protected key into the recorder, mark the broadcast live after ingestion, or
  complete it on Stop. A genuine live YouTube session remains unverified while
  the channel activation period is pending. No CI/CD files were modified or
  run.
