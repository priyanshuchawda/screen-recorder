# Fedora Windows Parity and Linux Performance Roadmap

Updated: 2026-12-30
Baseline: Fedora `main` at `8bd0aad`
Scope: Fedora GNOME Wayland recording app in `fedora-linux-app/` compared with
the Windows app and its checked-in implementation/docs.

## V8 local recording update (2026-12-30)

This is the newest local-recording status and supersedes older local HEVC,
camera preview, audio telemetry, and MP4 faststart statements below. This
cycle excludes YouTube, OAuth, RTMPS, and cloud-streaming changes.

- Local HEVC has a selectable Intel VA QVBR QP 20 mode. It defaults on for
  local HEVC; streaming output continues to select CBR. A deterministic
  90-frame desktop-like matched-input benchmark measured 622,687 bytes for
  QVBR QP 20 versus 1,000,661 bytes for CBR, with VMAF 98.0667 versus 98.1489,
  SSIM 0.996536 versus 0.997495, and OCR similarity 0.9916 versus 0.9952.
  This is a short synthetic result, not a long-duration quality guarantee.
- Local segmented MP4 no longer requests `faststart`. A same-input 3-second
  tmpfs/strace comparison measured 1,667,179 output-plus-temporary bytes with
  faststart versus 834,968 bytes without. The segment-close commit worker,
  atomic manifest updates, fsync, and durable promotion remain enabled.
- PCM telemetry now counts frames present in observed raw audio buffers and
  applies a two-sample timestamp tolerance. Timestamp-derived missing-frame
  values remain estimates, not exact source-loss counts. Device removal,
  injected video failure, and multi-hour audio continuity are not yet proven.
- MJPEG camera frames are bounded and may be dropped before JPEG parsing and
  VA decoding. GTK preview no longer hardcodes a DRM modifier; one tested
  negotiation selected a tiled YU16 modifier. The camera advertises 30 FPS for
  640x480 YUY2 and 1280x720 MJPEG, plus 10 FPS for 1280x720 YUY2; no 15 FPS
  mode was reported. This is not proof of universal DMA-BUF compatibility or
  zero-copy operation.
- GCC and Clang Release builds each pass 124/124 CTest cases after V8 changes.
  The GStreamer audio development dependency is declared for both CMake and
  RPM builds. Multi-hour sessions, hardware failure injection, and the full
  local-RPM runtime installation check remain open.

## V6 integration update (2026-12-30)

This section supersedes older status statements below when they conflict.
Implementation/test evidence is from the current working tree; it is not yet
committed at the time this update was written.

- **Publisher dequeue/poll race fixed:** transport health is polled before the
  pending packet is removed. A delayed fake sink forces multiple health polls
  while 31 packets are queued and verifies 31 accepted, 31 submitted, zero
  dropped, zero pending, and ordered video sequence numbers.
- **Cancellation contract shared by publisher sinks:** `EncodedPacketSink`
  now has nonblocking transport polling and cancellation hooks. Enhanced RTMP
  flushing wakes an in-progress finalization wait; publisher cancellation is
  counted as a normal stop. Regression coverage checks that cancellation does
  not wait for finalization or report a transport failure.
- **Enhanced RTMP appsrc queues:** byte, buffer, and media-time budgets are
  enforced over both audio and video queues in aggregate. Per-track appsrc
  time limits are configured as well. Snapshot diagnostics now expose current
  Enhanced RTMP queued bytes, buffers, and time. Publisher admission now also
  counts publisher pending/in-flight packets and sink-reported queue usage
  against shared byte, packet, and media-time limits. Opaque FLV muxer, TLS,
  kernel socket, and receiver buffers remain outside the observable budget.
- **Production camera graph now uses the proven GPU routes:** the efficient
  route requests the verified 640x480 YUY2 V4L2 DMA-BUF mode; the high-quality
  route uses 1280x720 MJPEG plus `jpegparse ! vajpegdec`. Both feed VA VPP and
  VA composition. The preview branch sends VA-produced DMA-BUF NV12 directly
  to `gtk4paintablesink`, without a BGRA conversion. Existing compatibility
  fallback remains. Standalone live probes for both capture modes, VA output,
  composition/HEVC decode and GTK preview passed; production camera runtime
  has not yet been manually exercised end-to-end.
- **Verification:** GCC and Clang full builds succeeded; both full CTest suites
  passed 117/117 after adding separate aggregate byte, packet, and duration
  queue-budget coverage. The Fedora local quality gate also passed, including
  UI startup smoke, metadata validation, and an RPM build.
- **Full publisher local RTMP path:** the paced HEVC/AAC probe now exercises
  GStreamer samples through `GstRtmpPublisher` and the Enhanced RTMP sink into
  MediaMTX 1.23.0. It accepted/submitted 231 packets, dropped zero, finalized,
  and the 3.25-second received MP4 decoded fully. This remains local RTMP, not
  RTMPS/TLS or YouTube.
- **Packaging:** the full local quality gate initially caught a source-archive
  layout mismatch in `build-rpm.sh`. The staging layout now matches the spec
  and CMake's sibling-source references; the complete local gate and RPM build
  pass, with the FFmpeg streaming worker enabled. The resulting RPM was not
  installed.
- **Audio:** Voice Archive now optionally stores the unprocessed microphone as
  a separate 48 kHz mono Opus track. A synthetic Matroska test found both
  expected audio streams; actual microphone quality/continuity remains untested.
- **Still open:** actual microphone continuity/recovery, HEVC reconnect and
  real RTMPS/TLS, manual app-level camera recording, quality-based local HEVC,
  storage fault injection, and long-duration sessions. No real YouTube
  broadcast was started.

## Goal

Bring Fedora to the Windows app's dependable local-recording experience, then
use Linux-native capture and media APIs to improve efficiency where measured.
“Parity” means the same user-visible job and trustworthy output, not copying
Direct3D or Media Foundation APIs into Linux. Fedora already offers portal-based
monitor/window selection and Linux-specific preview/portal behavior; keep those
strengths.

Keep Fedora hardware-first and split work into capture/GPU performance and
streaming tracks when streaming is in scope. For the current V8 local-only
cycle, prioritize GPU efficiency, HEVC quality, audio continuity, and storage
durability. Share platform-independent
contracts and proven lifecycle ideas with Windows where that lowers risk, but
keep GNOME portal, PipeWire, VA-API and Linux secret storage native. Prove
timing, buffer ownership, memory type, queue bounds, finalization and actual
resource use before promoting a backend or performance claim. Streaming work
must not compromise local recording when the network stalls or disconnects.

The continuing dependency/API and hardware modernization record is in
[`docs/modernization/`](modernization/DEPENDENCY_INVENTORY.md). The project
remains **C++23**; C++26 preview features are not part of the production or
experimental plan.

## Current evidence

- The recorder runs on Fedora 45 GNOME Wayland with active PipeWire and
  WirePlumber. The ScreenCast portal reports v5 and GlobalShortcuts v2.
- A real portal-mediated full-display recording finalized as an H.264 MP4.
  The latest smoke used Intel VA low-power H.264 at 640×360/15 FPS with the
  Battery Saver profile; the diagnostics sidecar reported zero GStreamer QoS
  drops. That short clip does not establish sustained performance.
- The latest capture had camera PiP and system audio enabled. It is not a clean
  no-camera baseline and does not prove the exact CPU/GPU memory route.
- **Screen-only 1080p30 portal baseline (2026-12-30):** with camera, system
  audio, and microphone disabled, a 10.39-second pre-cadence-fix run finalized
  as H.264 at 1920×1080/30 with 312 frames. Its trace confirmed the Intel VA
  low-power encoder and zero QoS drops; this run exposed the static-frame issue
  described below.
- **Fixed-cadence portal validation (2026-12-30):** after removing
  `drop-only=true` from the no-camera hardware path, static-display runs
  produced 220 frames at 30 FPS over 7.33 seconds and 438 frames at 60 FPS over
  7.30 seconds. PipeWire delivered 30 changed frames in each run; `videorate`
  repeated the latest image 189 and 407 times respectively. Both MP4s decoded
  completely to raw video, used Intel VA low-power H.264, and reported zero
  QoS drops. This matches the Windows `FixedFramePacer` behavior. These are
  short static-content checks, not motion or sustained-throughput benchmarks.
- Ten one-second `pidstat` samples of the recorder process during comparable
  static 1080p runs averaged 13.6% CPU at 30 FPS (10–17%) and 20.6% at 60 FPS
  (18–24%). In separate concurrent 48-sample `intel_gpu_top` runs, Video
  averaged 4.1%/6.8% and VideoEnhance 3.1%/4.8% at 30/60 FPS; those averages
  include setup and idle intervals. Treat these as short run observations,
  not general performance claims.
- The same baseline's memory trace reports BGRA `fd` memory at both the
  PipeWire source and VPP input, with zero DMA-BUF memories. VPP output and
  encoder input both use NV12 `VAMemory` at 1920×1080, with matching plane
  layout and timestamps. This confirms VA-backed processing output reaches the
  hardware encoder; it does not establish how the source `fd` is imported or
  whether a copy occurs before/inside VPP. No DRM modifier was exposed in the
  observed caps.
- An opt-in trace run on an 848×480/30 AC profile with camera and audio off
  observed portal source BGRA in `fd` memory with no `GstDmaBuf` memories,
  then NV12 `VAMemory` at both VPP output and hardware encoder input. The
  selected encoder was Intel VA low-power H.264. This proves VA-backed memory
  from VPP output to encoder input; it does not prove zero-copy import from
  PipeWire or tell whether the portal `fd` buffer was mapped/copied.
- **Modifier-aware DMA-BUF portal capture (2026-12-30):** requesting
  `DMA_DRM,drm-format=AR24:0x0100000000000002` fixed the earlier
  “no formats in common” failure. On this Intel Iris Xe, the live trace showed
  `GstDmaBuf` at both PipeWire source and VA VPP input, then NV12 `VAMemory` at
  VPP output and encoder input. `videorate` cannot link directly to imported
  `DMA_DRM` on this installed stack, so this route imports/converts through VA
  first and repeats the latest VA-backed NV12 frame afterward. Setup failures
  before the first encoded frame retry ordinary PipeWire negotiation. This
  verifies DMA-BUF delivery to VA processing, but not the absence of internal
  copies or active explicit synchronization.
- **HEVC screen-content / 4:4:4 capability check (2026-12-30):** local `vainfo`
  advertises HEVC SCC low-power profiles, and GStreamer 1.28.10
  `vah265lpenc` advertises matching `screen-extended-*` output profiles. All
  tested SCC input/profile combinations failed when the VA driver created the
  encoder configuration, so SCC is not usable through this installed path yet.
  Ordinary HEVC Main 4:4:4 did encode a synthetic VUYA sample and fully decode
  (`yuv444p`). The VP9 VA low-power element and 0–3 profiles are present in
  GStreamer caps, but were not encode/decode tested here. See
  [HEVC screen-content research](HEVC_SCREEN_CONTENT_RESEARCH.md) for exact
  versions, commands, and limits. Keep SCC, 4:4:4, and VP9 experimental until
  quality, compatibility, and sustained resource comparisons pass.
- **Sustained DMA-BUF capture (2026-12-30):** a five-minute moving
  1920×1080/60 capture finalized as H.264 with 17,745 frames, 60 FPS, and a
  complete FFmpeg decode. Across 300 one-second process samples, CPU averaged
  4.81% (maximum 23%) and RSS rose about 1.25 MiB. Across 1,200 quarter-second
  Intel GPU samples, Video averaged 8.77% (maximum 42.8%) and VideoEnhance
  averaged 1.01% (maximum 5.43%). Samples include setup/idle periods. The raw
  freshness queue and encoded backpressure queue both reported saturation
  events; no encoded corruption appeared in the full decode. This is one
  machine/run, not a Windows comparison or multi-hour result.
- The installed `pipewiresrc` is PipeWire 1.6.12. Its `always-copy` property
  is deprecated and already defaults to false; the video buffer pool is also
  enabled by default. Neither setting alone proves DMA-BUF negotiation. The
  app now requests a tested modifier-aware path for eligible no-camera hardware
  recordings and retries ordinary caps when setup fails. PipeWire's guide
  requires compatible producer/consumer format and modifier negotiation; keep
  tracing actual buffers and retain fallback behavior.
- The installed GStreamer VA low-power and regular H.264 encoders expose CBR
  on this iHD device; `qsvh264enc` exposes CBR but defaults to VBR. Current
  upstream `vah264lpenc` documentation lists CQP as the generic default. Fedora
  now requests rate control explicitly for every encoder candidate.
- Fedora is now configured for C++23. The app and all 49 unit tests build and
  pass with both GCC 16.2.1 and Clang 23.1.8 on this development system.
- The existing Windows FFmpeg FLV sink and its nine unit tests now build and
  pass on Fedora against FFmpeg 9.0.3 using POSIX sockets. This proves the
  source/test path is portable on the current Linux toolchain; it does not
  select the sink for production or prove RTMPS/YouTube behavior.
- A Fedora GStreamer-to-Windows-packet adapter extracts AVC/AAC codec
  configuration and compressed access units, carries keyframe flags, and
  converts timestamps through the sample TIME segment. A short installed
  VA-H.264 and FFmpeg-AAC probe passed; all eight adapter tests pass. The
  adapter is a tested bridge component and is not yet connected to the app.
- A repeatable `scripts/fedora-vapostproc-benchmark.py` compares the default
  and fast VA scaling methods with wall time, child CPU time and Intel engine
  samples. In three alternating 300-frame 1080p-to-720p runs, fast reduced
  median wall time from 2.035 s to 1.854 s, while median CPU time changed from
  1.612 s to 1.614 s. Median VideoEnhance activity moved from 13.56% to 0%,
  while Render/3D moved from 0.18% to 4.81%. This synthetic test does not
  measure picture quality or the portal path, so the production default stays
  unchanged pending representative screen-content quality and contention tests.
  The benchmark now also accepts `--quality-check`, which runs separate
  lossless PNG fixture passes and compares fast scaling with default output via
  FFmpeg PSNR/SSIM. Three 60-frame synthetic patterns were bit-identical on
  this machine (infinite PSNR, SSIM 1.0); this checks relative output only and
  does not establish portal-image quality or justify changing the production
  scaling method.
- A standalone 20-second moving VA test used 1080p BGRA input, VA VPP scaling
  to 720p NV12, `vah264lpenc` CBR at 8 Mbps and a 2-second GOP. It produced 600
  H.264 frames at 30 FPS, measured 7.60 Mbps, and passed a full FFmpeg decode.
  During 24 half-second GPU samples, Video averaged 2.79% (3.65% peak) and
  VideoEnhance averaged 3.19% (4.43% peak). This proves the synthetic VA/VPP
  encode path, not portal import, sustained screen capture, or 1080p60.
- `fedora-recorder-doctor.sh` and `fedora-recording-smoke.sh` provide repeatable
  inventory and end-to-end checks. `verify-local.sh` passed 49/49 tests, GTK
  smoke, metadata checks and an RPM build with GCC 16.2.1 after the C++23 and
  streaming-test changes. Clang 23.1.8 independently built the app and test
  targets and passed the same 49/49 unit tests.
- The Windows README reports 360p/480p/720p/1080p profiles, 30/60 FPS, WASAPI
  mic/loopback mixing, pause/resume, mute, camera overlay, low-disk handling
  and detailed session diagnostics. Its five-minute 1080p60 test averaged
  about 39.5 encoded FPS, so sustained 60 FPS is not a proven Windows target.

## Feature parity snapshot

| Area | Windows baseline | Fedora status | Work to close the gap |
| --- | --- | --- | --- |
| Screen source | Primary monitor | Portal-selected monitor or window | Keep portal control; test multi-monitor and restore behavior. |
| H.264 / MP4 | Media Foundation, hardware-first, software fallback | GstVA VA low-power / Quick Sync / VA-API, OpenH264 fallback | Trace actual negotiated buffers and validate each fallback. |
| Resolutions | 360p, 480p, 720p, 1080p | 640×360 Battery Saver, 848×480 efficiency, 1920×1080 high quality | Add selectable 360/480/720/1080 profiles with explicit labels and tested rates. |
| Frame rate | 30/60 FPS | 30/60 FPS; battery policy clamps efficiency mode to 15 FPS | Show effective profile and prove cadence/duplicates/drops per mode. |
| Audio | WASAPI mic + loopback, timestamp-aligned mix, gain/limiting | PipeWire system audio + optional mic, AAC; different processing | Verify sync, track contents, mute semantics and speech quality; document intentional Linux differences. |
| Pause / resume / mute | Implemented | UI actions exist | Test short repeated pauses, stop while paused, and audio continuity in saved files. |
| Camera | Optional webcam overlay, high-quality profile | Optional PiP plus independent preview | Test on/off combinations and quantify its extra CPU/GPU work. |
| Disk / recovery | Low-space stop; partials stay unverified, no rename-only recovery | Low-space stop; partials are kept by default and deletion is confirmed | Safety parity is in place; media repair/validation remains future work. |
| Diagnostics | Per-session counters, progress and encoder-stall monitoring | Sidecar counters/profile/encoder plus opt-in pipeline and queue traces | Add a structured summary for memory path, stalls, timing and fault stage. |
| Global stop key | No comparable stable feature documented | Helper can activate Stop through AT-SPI; app has no portal shortcut | Add user-bound XDG GlobalShortcuts stop action as a Linux-native improvement. |
| YouTube streaming | Windows packet sink, bounded reconnecting worker and OAuth prototype; production broadcast not proven | Not implemented | Start a parallel Linux-native track; validate CBR, packet framing, RTMPS, isolation and private API lifecycle. |
| AI transcription | Windows prototype with timing/storage work still under validation | Not implemented | Keep separate from streaming and local-recording gates. |

## Milestones

### F0 — Baseline and repeatable checks: complete

- Keep `scripts/fedora-recorder-doctor.sh` as the read-only environment report.
- Keep `scripts/fedora-recording-smoke.sh` as the short portal-to-finalized-MP4
  integration check.
- Run `fedora-linux-app/verify-local.sh` for application changes and run a
  real capture smoke for portal/pipeline changes.
- Keep the synthetic moving GTK window and recorded clips as test fixtures;
  clips contain the full selected display and remain in the user's output
  folder for inspection.

### F1 — Recovery correctness and lifecycle parity: partial recovery safety complete

1. Remove rename-only promotion of orphan `.partial.mp4` files. A partial MP4
   may lack its final index/metadata even when it is nonempty.
2. Match the Windows safety behavior: detect and report an orphan, keep it
   untouched by default, and only offer deletion after explicit confirmation.
3. If recovery is later added, inspect/decode the media and write a separate
   recovered output; never replace the original until validation succeeds.
4. Add tests for partial preservation, finalized-file collision, diagnostic
   sidecar handling, deletion confirmation and finalization success/failure.
5. Exercise Pause → Resume → Stop, repeated short pauses, Stop while paused,
   disk-low stop and portal cancellation through the live UI smoke suite.

**Gate:** no unfinalized file is labeled as a successful MP4; every normal stop
produces a finalized/decodeable file; all failure outcomes preserve evidence.

**Evidence (2026-12-29):** the Fedora UI now keeps interrupted files by default,
explains that they may not play, and requires a second destructive confirmation
before deleting a selected partial and its diagnostics. It rejects symlinks and
does not touch finalized MP4s. Five recovery tests pass; the live GTK review,
Keep, and two-step Delete paths were exercised against a synthetic dummy file.
Media validation/repair is still not implemented, so Keep remains the default.
Pause/resume, portal cancellation and finalization lifecycle cases remain open.
The periodic disk reserve check now stops safely below 500 MB and also stops
when free space cannot be queried; boundary and query-failure policy tests
cover both cases. A live disk-low UI validation remains outstanding, so only
the policy and stop path are implemented here.
Stop now treats a rejected EOS event as a failed finalization and has a
30-second watchdog if the muxer never returns EOS. Both cases preserve the
`.partial.mp4`, and closing the window waits for that outcome. Live portal
stop/finalization timing still needs manual validation.

### F2 — Prove and optimize the capture-to-encoder path: in progress

1. **Short live portal baseline done:** clean screen-only runs at 1080p30 and
   1080p60 now verify fixed output cadence, alongside a separate camera-PiP/
   audio run. Repeat with controlled motion and for sustained duration before
   claiming performance limits.
2. Source, VPP, and encoder caps, allocation summaries, first-buffer memory
   types, DMA-BUF counts, plane layout, and timestamps are now written to the
   sidecar when memory tracing is enabled. The baseline observed `fd` at the
   source/VPP input and `VAMemory` at VPP output/encoder input. DRM format and
   modifier remain unavailable on this path.
3. **Short-run encoder, CPU, and engine check done:** the sidecar selected
   Intel VA low-power H.264, `pidstat` sampled the recorder process at both
   target rates, and concurrent `intel_gpu_top` captures showed Video and
   VideoEnhance activity. `pw-top` scheduling/error inspection remains
   outstanding.
4. If the source delivers SHM/system memory, measure conversion/copy costs and
   test explicit GstVA import only where supported. Do not infer zero-copy from
   VAMemory pad templates or a hardware encoder name.
5. Keep bounded queues and preserve frame freshness. The H.264 queue blocks to
   retain compressed buffers; upstream raw queues remain leaky. Confirm this
   with delayed mux-input, decode, timestamps and sidecar queue state before
   measuring actual filesystem stalls. Record every queue's buffer, byte and
   time limits so the effective bound is visible.
6. Compare VA scaling methods using `scripts/fedora-vapostproc-benchmark.py`;
   keep wall time, CPU time, VideoEnhance, Render/3D and output quality
   separate. Do not select the fast method from throughput alone.
7. The no-camera hardware route now requests modifier-negotiated DMA-BUF caps
   by default; set `SCREEN_RECORDER_DISABLE_PIPEWIRE_DMABUF=1` to force normal
   negotiation. A successful Intel Iris Xe portal trace and five-minute
   1080p60 capture are documented above. Continue with paired repeated runs,
   long-duration capture, camera/PiP, other device modifiers, explicit
   synchronization evidence, and memory-copy instrumentation. The current
   trace proves DMA-BUF at VA VPP input, not zero-copy within the driver.
8. Use the native C++23 `fedora-compositor-benchmark` target to compare the
   software compositor plus NV12 conversion with VA VPP plus `vacompositor`.
   Keep this synthetic benchmark separate from the live camera path.

**Gate:** a short plus sustained representative capture reports the actual
buffer route, hardware encoder, effective FPS, queue/QoS counts, valid MP4 and
independently decoded video. Compare enabled/disabled trace overhead.

**Headless queue test (2026-12-30):** a C++23 GStreamer test pushes 40
synthetic buffers through a two-buffer `leaky=downstream` queue with a delayed
consumer. It observes the configured level ceiling, overrun events, drops, and
delivery of the newest buffer; 20 repeated runs passed. This validates queue
semantics only, not the recorder's muxed MP4 path or a live writer stall.

**Headless cadence regression (2026-12-30):** a C++23 GStreamer test feeds two
1-FPS synthetic frames through `videorate` negotiated at 30 FPS. It verifies
that the default `drop-only=false` policy emits duplicated frames and reaches
the output cadence, alongside the separate live portal checks above.

**Queue sidecar snapshots (2026-12-30):** each active queue's configured
limits, final buffer/byte/time level and traced overrun count are now recorded
when a session stops. Overrun counts are explicitly marked `not-traced` unless
`SCREEN_RECORDER_TRACE_QUEUES=1` was enabled for that session. The final
snapshot makes sustained and failure runs reviewable; it does not substitute
for the controlled slow-writer recording test in F2.

The headless backpressure test now attaches the same queue tracer and snapshot
helper used by the application. Its delayed sink causes real GStreamer queue
overruns; the test verifies that the persisted snapshot reports those overruns
and retains the configured two-buffer limit while the newest frame is still
delivered.

**Encoded queue policy (2026-12-30):** the H.264 output queue is bounded to
three encoded buffers with blocking backpressure and no byte/time limit. It no
longer drops compressed H.264 buffers. The upstream raw-frame queue retains
its leaky freshness policy, so slow downstream work drops old raw frames
before encoding. A synthetic OpenH264 test delays MP4 mux input by 50 ms per
frame, observes both raw and encoded queue overruns, verifies all frames that
reach the encoded queue emerge from it, and fully decodes every encoded frame
from the finalized MP4. Some of the 60 source frames are dropped before
encoding to preserve freshness. This checks queue and mux/decode behavior; the
actual filesystem slow-write and portal recording tests remain open.

**Synthetic Intel VA gate (2026-12-30):** `verify-intel-va.sh` now explicitly
requests CBR and verifies all 60 frames in an 848×480/30 H.264 clip. The local
hardware run passed. This proves the installed VA low-power encoder accepts the
configured synthetic path; it does not prove portal capture performance.

**Synthetic VA composition check (2026-12-30):** the same gate now feeds two
independent moving test sources through `vapostproc` into `vacompositor`, keeps
the composite in NV12 `VAMemory`, then encodes and fully decodes 60 H.264
frames. The local hardware run passed. This establishes a usable GPU-compositor
experiment for a future camera branch; it does not establish that V4L2 camera
buffers import directly or that live PiP is zero-copy or faster.

**Native compositor comparison (2026-12-30):** a C++23 benchmark runs both
moving inputs through software composition plus NV12 conversion or through VA
VPP and `vacompositor`, and rejects any run that does not emit the requested
frame count. Five alternating 600-frame runs delivered all frames: median wall
time was 0.540 s CPU versus 0.380 s VA; process CPU was 1.018 s versus 0.482 s.
Separate three-run 1800-frame probes measured the VA process at 1.071 s median
wall and 1.361 s process CPU; per-client `intel_gpu_top` samples showed median
VideoEnhance 35.35% and Render/3D 19.62%. The CPU compositor produced no
per-client GPU samples in that monitor run. These are unsynchronized synthetic
fixtures, not camera or screen capture measurements; they motivated the live
camera route, whose initial validation is recorded below. Reproduce the 600-frame run
with `cmake --build build --target fedora-compositor-benchmark` followed by
`./build/fedora-compositor-benchmark --runs 5 --frames 600`; use `--backend va`
or `--backend cpu` for separate GPU-monitor samples.

**GPU camera compositor validation (2026-12-30):** with the VA camera route
enabled by default, a live portal recording used the Intel VA low-power H.264
encoder and rendered the webcam inset through `vapostproc` and `vacompositor`.
The trace showed VA memory at camera VPP output, compositor output, and encoder
input. The nine-second 640×360 Battery Saver clip finalized and decoded fully;
the extracted frame visibly contains the webcam. The separate movable live
preview also opened with the saved preview preference enabled. The selected
left/right behavior is explicit: the camera image is horizontally flipped so
the user's right hand appears on the right side; VA PiP uses `video-direction=horiz`.
Setup and
pre-first-encoded-frame VA failures retry through the software compositor;
`SCREEN_RECORDER_DISABLE_VA_CAMERA_COMPOSITOR=1` forces that baseline. This
confirms a working live GPU composition path on this laptop, not zero-copy at
the camera source or long-duration performance superiority. Compare CPU/GPU
use and visual quality at matched 1080p settings before making broader
performance claims.

**Camera preview QoS accounting (2026-12-30):** live sidecars from the
horizontal-flip camera path reported different QoS counts (0 and 99) while
both completed clips decoded and their encoded-frame counters matched the
requested 15 FPS cadence. A later instrumented run traced bus QoS messages to
`videoconvert0`, a shared camera-source conversion element before the tee, so
the current source-name filter cannot reliably classify those messages as
preview-only or recording loss. The temporary debug logging was removed. QoS
accounting remains an open measurement issue; use encoded-frame counts and
decode checks for these short runs, and do not treat `qos_drops` as a verified
recording-loss counter yet.

**Independent voice archive (2026-12-30):** added a saved audio-only mode
that bypasses GNOME ScreenCast portal creation, camera startup, video capture,
and video encoding. It captures the selected microphone and/or PipeWire
desktop monitor through the existing PulseAudio compatibility source, mixes
at 48 kHz float, applies per-microphone WebRTC noise suppression, adaptive
digital gain and its peak limiter (with echo cancellation explicitly disabled
because there is no playback-reference branch), converts to the Opus encoder's S16LE input, and writes
64 kbps voice Opus in Matroska (mono for microphone-only, stereo when desktop
audio is included). Input and encoded-packet queues are bounded;
pause, mute, stop, disk checks, diagnostics, and recovery review share the
existing app lifecycle. Synthetic Opus/Matroska output decoded successfully.
The Windows microphone path is the parity reference: smoothed level targeting,
bounded gain and soft peak limiting. Fedora uses installed GStreamer's WebRTC
DSP, with low noise suppression and its adaptive digital gain/limiter. Live
microphone quality, DSP listening comparisons, multi-hour continuity, and
raw-track retention remain unvalidated; synthetic graph tests verify the
configured properties only.

**Per-fragment session commits (2026-12-30):** the app now handles
`splitmuxsink-fragment-closed` messages, validates a closed fragment as a
non-empty regular file, and renames that fragment independently. It writes a
0600 session manifest through an exclusive temporary file, `fsync`, atomic
rename, and directory `fsync`; the manifest records already-closed fragments
while the current segment keeps its `.partial` name. Segment discovery rejects
symlinks and final-name collisions, and startup checks both partial and
finalized names. Synthetic tests verify closed-fragment messages, individual
commit and manifest updates. Hard-kill/power-loss recovery and file-system
durability still need hardware validation.

**RTMPS packet integrity audit (2026-12-30):** the publisher now parses each
sample's live caps and terminates cloud output explicitly if H.264/AAC format
changes after configuration. It tracks per-track decode-timestamp gaps and
GStreamer `DISCONT` flags across leaky cloud queue/appsink boundaries, records
discontinuity and estimated missing-duration counters, drops video until a
keyframe, and schedules an upstream force-key-unit request when the active
encoder can handle it. New unit tests cover format-change abort and timestamp
gap recovery. No real RTMPS receiver or live hardware encoder interruption
test has been run for this change.

**Loopback RTMP sink roundtrip (2026-12-30):**
`tests/integration/run_local_rtmp_roundtrip.sh` starts a loopback-only MediaMTX
receiver, generates paced synthetic H.264/AAC, feeds demuxed packets through
the production portable `FfmpegFlvSink`, and verifies the receiver's recorded
fMP4 with `ffprobe` and a full FFmpeg decode. GCC and Clang runs each muxed 90
video frames and 142 audio packets; receiver files contained 89 H.264 frames
and 140-141 AAC packets over 2.967-2.987 seconds, with no decode errors. This
validates local RTMP packet delivery and clean finalization, not app capture,
RTMPS/TLS, reconnection, local-branch isolation, or YouTube.

**Audio queue continuity telemetry (2026-12-30):** microphone, system-audio,
and Opus packet queues now collect lightweight overrun-event counters even
when verbose pipeline queue logging is off. The counters are written with the
queue levels into the recording diagnostics sidecar and are covered by a
synthetic leaky-audio-queue test. An overrun event identifies saturation; it
does not count exact dropped audio samples or prove the duration of any gap.
Live microphone/system-audio continuity and device-reconnect behavior remain
unvalidated.

**Combined screen DMA-BUF and VA camera graph (2026-12-30):** when the camera
uses the VA compositor and the selected encoder is hardware-backed, the app
now requests the same tested modifier-aware PipeWire screen caps used by the
screen-only path. The graph imports/converts the screen buffer through VA
before frame pacing, then sends VA NV12 surfaces and the VA-processed camera
to `vacompositor`. A pre-first-encoded-frame failure at the screen VA element
is classified for automatic retry with baseline PipeWire caps. Unit tests
verify graph ordering and fallback classification. The combined hardware path
has not yet been exercised with the portal, camera device, or a real DMA-BUF
screen buffer; the camera's own V4L2 DMA-BUF import is also still unverified.

**H.265 primary recording and Enhanced RTMP (2026-12-30):** Fedora now
prefers hardware `vah265lpenc` for local MP4 and Enhanced RTMP output. H.264
remains a selectable compatibility mode and startup fallback. The H.265
pipeline emits HVC1 access units; cloud output uses GStreamer `eflvmux` with
`rtmp2sink`, while H.264 retains the portable FFmpeg FLV sink. The installed
GStreamer 1.28.10 already provides these elements. The earlier 300-frame
synthetic 1920x1080@30 HEVC MP4 decoded fully. A direct GStreamer Enhanced RTMP
loopback route has also been exercised through the production
`GstEnhancedRtmpSink`: 90 synthetic HEVC packets and 142 AAC packets were
submitted, MediaMTX recorded 89 HEVC frames and 141 AAC packets, and FFmpeg
decoded the receiver file. The portal-to-encoder application graph and remote
RTMPS still need validation. No matched-quality bitrate savings are claimed.
The production `splitmuxsink` route was also exercised with 300 synthetic
1080p30 HEVC frames at 6.4 Mbps: it produced five independently decodable
MP4 segments of 60 frames each, and FFmpeg fully decoded every segment.

**DMA-BUF import fix and validation (2026-12-30):** the caps request now
includes the DRM FourCC/modifier required by PipeWire's GStreamer format
filter. Because `videorate` cannot consume the imported `DMA_DRM` source on
this stack, the no-camera hardware path converts to VA NV12 before cadence
repetition. Startup/pre-first-encoded-frame fallback remains covered by unit
tests. Live tracing confirmed DMA-BUF at PipeWire and VPP input, VA memory from
VPP through encoder input, and the sustained run above fully decoded. The path
is now the default for eligible recordings on this checkout, with an
environment opt-out and automatic ordinary-caps fallback. Internal driver
copies, explicit sync, other modifiers/devices, camera PiP, and multi-hour
reliability remain unverified.

**Trace extraction tests (2026-12-30):** DMA-BUF memory counting, DRM format
decoding, `GstVideoMeta` plane offsets/strides, buffer size, timestamps, and
buffer offsets now run through the same helper used by the app's trace probes.
Tests cover system memory and a `GstDmaBufAllocator`-wrapped file descriptor.
The latter validates GStreamer reporting and modifier parsing only; it is not
a kernel-exported GPU buffer or evidence of device import/zero-copy.

**First trace (2026-12-29):** portal source CAPS were BGRA 1920×1080 at a
variable maximum cadence; source `GstMemory` was `fd`, not `GstDmaBuf`, with no
DRM modifier reported. `vapostproc` output and encoder input both negotiated
NV12 `memory:VAMemory` at 848×480/30. The encoder emitted H.264 and sidecar
selected Intel VA low-power hardware encoding. The allocation query reported
no explicit pool or allocator parameters at the sampled pads. A static desktop
run produced 56 source buffers, 53 encoded frames over 9.07 seconds, and zero
QoS drops; without a moving fixture this is not evidence of a 30-FPS workload
or of lost frames. Next, use a controlled moving window to check cadence, then
profile CPU/GPU and inspect the source `fd` type/import behavior.

**Moving fixture (2026-12-29):** added `scripts/fedora-motion-fixture.py` so a
repeatable 60 Hz changing window can be paired with portal captures. Its
90-second callback run reported 5,221 updates (58.01 Hz observed, 17.33 ms
95th-percentile callback interval). The paired recorder attempt did not start:
GNOME returned `Session creation inhibited`, so that run produced no pipeline
or FPS evidence. A separate Brave-owned portal session was present; its portal
type was not identified and it was left untouched. Retry the recorder pairing
when the desktop portal accepts a new ScreenCast session.

### F3 — Recording profile parity

1. Add user-selectable 360p, 480p, 720p and 1080p profiles alongside 30/60
   FPS, while retaining Battery Saver as an explicit choice.
2. Keep the selected quality visible. Show when battery policy clamps the
   effective mode; never silently change an explicit high-quality selection.
3. Unit-test dimensions, bitrate and cadence policy, including AC, battery,
   High Quality and Battery Saver combinations.
4. Run short real clips for each supported mode. Verify dimensions, average
   frame rate, frame count, bitrate, decode, file size and selected encoder.

**Gate:** each setting produces the documented stream; no preset claims 60 FPS
unless the recorded clip actually sustains it on this workload.

### F4 — Audio, camera and interaction parity

1. Test system audio and microphone independently and together; inspect the
   MP4 stream layout and use a known-timing signal to measure A/V skew.
2. Verify mute inserts silence while timestamps continue and test pause/resume
   without audio gaps or timestamp jumps.
3. Compare Fedora's expander/noise-gate behavior with the Windows gain/soft
   limiter behavior using level/clip measurements. Adopt only a measured,
   controllable improvement; do not copy Windows audio processing blindly.
4. Test camera disabled/enabled, preview enabled/closed and PiP in the same
   controlled desktop fixture. Keep camera work bounded and separate from the
   no-camera video path.
5. Compare the default VA camera-compositor route with
   `SCREEN_RECORDER_DISABLE_VA_CAMERA_COMPOSITOR=1` using matched
   camera-enabled portal recordings. Inspect negotiated memory, queue/QoS
   counters, CPU and GPU engines, output decode and visible PiP quality. The
   first live V4L2 validation passed; matched performance and sustained runs
   remain open.

**Gate:** each source combination produces the expected streams, stable timing,
no unbounded queues and clearly reported source errors.

### F5 — Crash durability and diagnostics

1. **Segmented output is implemented:** screen recordings split at a 10-minute
   target and voice archives at 15 minutes using `splitmuxsink` asynchronous
   finalization. Closed fragments are promoted independently and recorded in
   an atomic session manifest. The active or interrupted fragment keeps its
   `.partial` suffix and is never auto-promoted. Synthetic video/audio segment
   and manifest tests pass. A real portal multi-hour run and process-crash
   test remain open.
2. Add process-crash probes at startup, first encoded frame, active recording,
   stop and finalization. Retain `.partial.mp4` on interrupted runs.
3. Check playback/index integrity with `ffprobe` and a full decode. Keep
   file-system state separate from media validity.
4. Extend diagnostics with stage-specific start/stop times, actual source and
   encoder memory, queue levels, encoder output stalls, audio buffers, QoS,
   disk stop reason and finalization result.
5. Add a portal-authorized global stop shortcut only after the normal Stop
   lifecycle is idempotent. Let GNOME bind the shortcut; do not grab keyboard
   devices directly.

**Gate:** recoverable failures are explicit, partials are preserved, stop is
idempotent, and user-configured shortcut activation uses the same finalization
path as the UI button.

### F6 — Advanced codecs and Linux-specific extensions

- Add HEVC Main/Main10 only after H.264 parity and end-to-end mux/decode tests;
  VA low-power entrypoints exist on this Intel driver but do not prove app
  support or quality.
- Evaluate native libva/oneVPL only against the same capture buffers and
  measured GstVA results. Keep the current path until there is a repeatable
  benefit or missing required control.
- Keep Vulkan to a demonstrated interop/composition need. The selected Intel
  device has no Vulkan Video encode support; do not make it a roadmap gate.

### Parallel YouTube track — prototype prerequisites: in progress

1. Make encoder rate control explicit. Hardware H.264 candidates request CBR;
   OpenH264 requests bitrate mode. Keep the two-second GOP derived from the
   selected frame rate. The GStreamer docs and the Intel-specific installed
   property default differ, so do not depend on either default.
2. Preserve one encoded H.264/AAC output for local and cloud destinations when
   their resolution, frame rate, profile, bitrate and audio format match.
   Give local MP4 and network output independent bounded consumers; a stalled
   network consumer must not block local recording.
3. Compare installed `flvmux ! rtmp2sink` with the Windows
   `EncodedPacketSink`/`FfmpegFlvSink` design. The GStreamer sink advertises
   RTMPS; the C++ FFmpeg sink and its existing unit tests now build and pass on
   Fedora with optional FFmpeg development files. Neither option has yet been
   selected or validated as a live RTMPS branch.
4. Adapt GStreamer H.264 AVCC and AAC raw access units, codec configuration,
   timestamps and keyframe flags to the chosen sink. Reuse the Windows packet
   and workflow contracts if their Linux build proves portable; keep the
   transport worker isolated from UI and capture threads.
5. Implement YouTube Live API create/bind/test/start/stop lifecycle with
   explicit private visibility, system-browser OAuth, loopback redirect and
   Secret Service storage. Never log the ingestion URL or stream key.
6. Start at 720p30, 8 Mbps H.264 CBR, 2-second keyframes and 128-kbps stereo
   AAC. Add a real private test only after local FLV, reconnect and API mock
   tests pass and the user authorizes the account flow.

**Current prerequisite evidence (2026-12-30):** upstream YouTube settings
recommend CBR, a 2-second keyframe interval and 8 Mbps for 720p30 H.264. The
standalone VA VPP/encoder test above met the initial bitrate/FPS/decode gate.
There is no Fedora RTMPS sink adapter, OAuth flow or authorized YouTube test
yet. This track is active alongside F2; the real portal capture remains subject
to the unresolved GNOME `Session creation inhibited` condition recorded above.

AI transcription remains a separate future track; timed captions require
measured word/segment alignment, not synthetic evenly spaced timestamps.

## Performance and quality comparison rules

- Use the same animated test fixture, display resolution, chosen profile,
  interval, audio/camera settings and encode quality on both OSes.
- Compare per-process CPU time/percent, peak RSS, actual FPS, encoded frames,
  queue/QoS drops, GPU Video/VideoEnhance/Render engine samples, output bitrate
  and file size. Keep power/battery observations separate from energy claims.
- Use `pw-top -b -n N` for PipeWire graph counters and
  `sudo -n intel_gpu_top -J -o - -s 500 -n N` for short GPU samples where
  perf-event access requires elevation. Do not install persistent capabilities
  or change perf sysctls just to simplify an experiment.
- Decode every comparison output and record exact source commit, settings,
  package/driver versions and test duration. Use repeated runs before ranking
  optimizations; a single short clip is a functionality check only.
- The owner explicitly said not to block work on temperature readings for this
  project. Temperature is not a roadmap gate here; no fan, power-limit or
  thermal-protection changes are part of performance tuning.

## Architecture references

- [XDG ScreenCast portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html)
- [XDG GlobalShortcuts portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GlobalShortcuts.html)
- [PipeWire DMA-BUF sharing and modifier negotiation](https://docs.pipewire.org/devel/page_dma_buf.html)
- [GStreamer DMA-BUF memory and DRM modifier negotiation](https://gstreamer.freedesktop.org/documentation/additional/design/dmabuf.html)
- [GStreamer `videorate` drop and duplicate behavior](https://gstreamer.freedesktop.org/documentation/videorate/index.html)
- [PipeWire GStreamer source implementation](https://github.com/PipeWire/pipewire/blob/master/src/gst/gstpipewiresrc.c)
- [GStreamer VA library and memory behavior](https://gstreamer.freedesktop.org/documentation/valib/index.html)
- [GStreamer `vah264lpenc`](https://gstreamer.freedesktop.org/documentation/va/vah264lpenc.html)
- [GStreamer `rtmp2sink`](https://gstreamer.freedesktop.org/documentation/rtmp2/rtmp2sink.html)
- [YouTube live encoder settings](https://support.google.com/youtube/answer/2853702)
- [YouTube RTMPS ingestion](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion)
- [YouTube Live broadcast and stream implementation](https://developers.google.com/youtube/data/live/guides/implementation/broadcasts-and-streams)
- [FreeFall Linux client reference](https://github.com/walidboulanouar/freefall/tree/main/clients)
- The actual Windows source modules (`src/capture`, `src/encoder`, `src/audio`,
  `src/controller`, `src/storage`) and project root `README.md` are the product
  baseline. Windows platform APIs remain Windows-only.

### Audio continuity follow-up (2026-12-30)

The recorder now samples PTS/duration continuity at the microphone, system
monitor, voice packet, AAC packet, and enabled original-microphone branch queue
outputs. It records gap duration, `DISCONT` markers, overlaps, and buffers
with valid timestamps in the stop sidecar. Unknown timestamps reset comparison.
This improves diagnosis of queue losses but is not exact sample-loss accounting.
Voice Archive can also preserve a separate original microphone track; live
device recovery remains open.

### Local HEVC rate-control smoke check (2026-12-30)

The installed VA low-power HEVC encoder accepted QVBR and produced a decodable
120-frame synthetic clip at default and explicit `qpi=20` settings. The output
was much smaller than a separate CBR run, but these were not matched frames and
no legibility or quality metric was collected. This is capability smoke
coverage only; no production rate-control change is justified by it.

### V7 Enhanced RTMP reconnection gate (2026-12-30)

The publisher now clears stale cloud packets on a transport error, asks the
application for a fresh video keyframe, and rebases the resumed audio/video
timestamps to that keyframe for the new RTMP muxer clock. Retry attempts use
bounded exponential backoff and cancellation. Reconnect success telemetry is
counted only after outbound transport activity, not when a GStreamer pipeline
merely rebuilds.

A paced 32.73-second H.265/AAC fixture was sent through the full
`GstRtmpPublisher -> GstEnhancedRtmpSink -> MediaMTX` path. The local server was
stopped after 3 seconds and restarted after 2 seconds. MediaMTX created a
2.933-second pre-interruption recording and a 28.383-second resumed recording;
both contained HEVC/AAC and passed complete FFmpeg decode. GCC and Clang builds
and all 120 CTest cases passed.

**Still not established:** real-time PipeWire/portal capture through an outage,
RTMPS/TLS certificate verification, YouTube ingestion, local recording
continuity during live network failure, or multi-hour reconnect behavior. The
next streaming gate must use live application capture and explicitly verify
that local recording and independent microphone archive continue throughout
cloud recovery. No YouTube broadcast was started.

### V7 camera preview route (2026-12-30)

Idle preview now uses the VA-backed MJPEG/DMA-BUF route first, then the YUY2
DMA-BUF route, with the software path retained as a fallback. The saved camera
defaults are preview enabled and horizontal flip enabled so the user's raised
right hand appears on the right side as requested. A real-camera 30-buffer GTK sink pipeline completed, and a
preview-enabled application startup smoke stayed alive without camera
negotiation errors. GCC and Clang each pass 120/120 tests and the full local
verification rebuilt RPM 0.1.5-5. A screenshot-based visual check was not
available, and full session capture/recording plus dynamic modifier negotiation
remain unverified.

### V7 integrated production-graph run (2026-12-30)

The actual GTK application then recorded the built-in display with the
camera-enabled VA composition path, live GTK preview, HEVC video, AAC session
audio, and a separately managed microphone archive. The saved camera
preference is preview enabled and horizontal flip enabled, matching the
requested right-hand-right presentation. A live camera preview screenshot and
a recorded PiP frame were captured; no person/raised-hand gesture was in view,
so the exact mirror behavior was not visually checked.

The 32.60-second HEVC/AAC screen segment and roughly 32.17-second two-track
Opus voice segment both passed complete FFmpeg decoding. The voice diagnostic
sidecar counted 3,216 buffers, zero timestamp gaps, and one `DISCONT` marker.
This is a successful short integrated path check only. It does not prove
sample-perfect audio, survival during injected screen failure, long-duration
stability, or 12-hour operation. After the independent voice backup changes,
GCC and Clang Release builds each passed all 122 CTest cases.
