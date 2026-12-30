# Modernization experiment results

**Date:** 2026-12-30
**Repo base:** `8d45037` plus this camera-route review
**No real YouTube broadcast was started.**

## C++23 compiler builds

Configured and built `fedora-linux-app` in Release mode with `BUILD_TESTING=ON`
in separate `/tmp` trees. Both builds used the project-required C++23 mode.

| Compiler | Build | CTest |
| --- | --- | --- |
| GCC 16.2.1 | Passed (56 Ninja build steps) | 105/105 passed, 7.00 s |
| Clang 23.1.8 | Passed (56 Ninja build steps) | 105/105 passed, 8.57 s |
| GCC 16.2.1 + CMake 4.5.2 | Passed (56 Ninja build steps) | 105/105 passed, 5.37 s on final tree |

These are correctness checks, not compiler or runtime performance comparisons.
The test durations are not a toolchain speed ranking because the runs were not
controlled or isolated for benchmarking.

## HEVC and VPL

- GStreamer `vah265lpenc` Main/NV12 synthetic encode completed.
- GStreamer `vah265lpenc` Main444/VUYA synthetic encode completed. FFprobe:
  HEVC, `Rext`, `yuv444p`, 640x360. FFmpeg decoded all frames without error.
- GStreamer SCC attempts for NV12/Main, P010/Main10, VUYA/Main444, and
  Y410/Main444-10 failed at VA encoder configuration creation with an
  invalid/unsupported value.
- Fedora `libvpl-tools` 1.7.0 `vpl-inspect` found Intel `mfx-gen` hardware,
  VAAPI, runtime API 2.17. Its encode capability report lists HEVC SCC and
  system/VA surface formats including NV12, P010, AYUV, and Y410.
- `sample_encode h265` with profile value `9` (HEVC SCC) failed before frame 1
  with `MFX_ERR_UNSUPPORTED` during encoder frame allocation/query.
- The same VPL tool, 640x360 NV12 input, and settings with profile value `1`
  (HEVC Main) encoded 30 frames; FFprobe reported Main/yuv420p and FFmpeg
  decoded it successfully. The printed 938 FPS is a tiny synthetic tool run,
  not a performance result.

## Camera DMA-BUF

`v4l2src device=/dev/video0 io-mode=dmabuf`, YUY2 640x480@30, 12 buffers to
Appsink. A local C++23 probe checked every `GstMemory`: **12 buffers, 12
DMA-BUF buffers, 12 DMA-BUF memories**. It wrote no media file. This proves
export for this selected webcam format and mode. The probe is preserved as
[`tools/experimental/v4l2_dmabuf_probe.cpp`](../../tools/experimental/v4l2_dmabuf_probe.cpp)
and is available as an `EXCLUDE_FROM_ALL` CMake target:

```sh
cmake -S fedora-linux-app -B build -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build --target fedora-camera-dmabuf-probe
build/fedora-camera-dmabuf-probe /dev/video0
```

It compiled with GCC 16.2.1 and Clang 23.1.8. GCC execution returned
`buffers=12 dmabuf_buffers=12 dmabuf_memories=12`.

The follow-up sequential route checks in
[`tools/experimental/verify_camera_va_routes.sh`](../../tools/experimental/verify_camera_va_routes.sh)
also passed:

- 30 live YUY2 640x480@30 camera frames with `io-mode=dmabuf` entered
  `vapostproc` and negotiated NV12 `VAMemory` output.
- 30 live MJPEG 1280x720@30 frames with `io-mode=mmap` passed through
  `jpegparse ! vajpegdec ! vapostproc` and negotiated NV12 `VAMemory` output.
- 60 live YUY2 DMA-BUF camera frames were combined with a synthetic 848x480
  screen in `vacompositor`, encoded by `vah265lpenc`, written to a temporary
  HEVC elementary stream, decoded by FFmpeg, then removed. This was a bounded
  functional check, not a quality or sustained-FPS benchmark.
- A short visible Wayland preview accepted NV12 tiled DMA-BUF caps from
  `vapostproc` directly in `gtk4paintablesink`. This confirms negotiation and
  display on the standalone route; it does not measure hidden copies or frame
  latency, and the production app preview still uses its BGRA conversion path.

All route checks must run sequentially because concurrent probes contend for
the single webcam. A prior parallel invocation produced a misleading V4L2
`Device or resource busy` failure; the isolated rerun passed.

## Package/build audit

- `rpmspec -P` succeeds after adding explicit `gstreamer-app-1.0` and FFmpeg
  `libavformat`, `libavcodec`, and `libavutil` BuildRequires. Fedora's
  `ffmpeg-devel` provides those pkg-config modules.
- Before this change, those FFmpeg development packages were absent from the
  RPM BuildRequires even though CMake conditionally compiles the production
  FFmpeg streaming worker when the libraries are found. A clean package build
  could therefore silently omit the worker. The spec now makes the feature
  deterministic.
- A local `rpmbuild -ba` using a full repository source archive completed
  successfully. Its build log enabled `SR_HAVE_FFMPEG_STREAMING=1`; the
  generated RPM requirements include the FFmpeg codec, format, and utility
  shared libraries. The source archive must include the repository-level
  `src/streaming` tree as well as `fedora-linux-app`; the spec now builds from
  the latter directory inside the complete archive.
- This was a local host build, not an isolated Mock/chroot build. The RPM was
  not installed as part of this check.
- A clean Mock/chroot RPM build has not yet been run.

## Not measured in this cycle

No 1080p matched-quality comparison, OCR score, audio enhancement comparison,
12-hour run, dynamic modifier negotiation, explicit PipeWire sync, direct GTK
preview copy-count/latency or app integration, FFmpeg 9.1 build, PGO/LTO speed
comparison, VPL vs GstVA performance comparison, or live streaming was run.
Those remain explicit experiments rather than project capabilities.

## Deep review source checks

Several findings in the supplied architecture review are already addressed in
the source and should not be reimplemented:

- `splitmuxsink-fragment-closed` messages trigger per-fragment finalization and
  a session-manifest update in `fedora-linux-app/src/main.cpp`.
- `GstRtmpPublisher::submit_sample()` parses changed sample caps and rejects a
  changed track format after configuration instead of blindly using cached
  metadata.

Source-level follow-ups and their current disposition:

- Live microphone and system-audio input queues are downstream-leaky in both
  `audio_pipeline_builder.h` and the screen-recording graph. Existing queue
  overrun telemetry detects queue saturation; it does not establish that every
  captured audio sample is preserved.
- Segment `fsync`, rename and manifest work now runs on a bounded serial worker,
  with fragment ordering and session completion results. GCC and Clang tests
  cover fragment commit and finish ordering. A crash during an individual
  commit and multi-hour app-level recovery still need hardware validation.
- `GstEnhancedRtmpSink` now polls its bus from the publisher worker and reads
  `rtmp2sink` outgoing byte/acknowledgement counters for stop diagnostics. The
  RTMP timeout is set explicitly where supported; GStreamer error text is
  redacted to prevent credential-bearing URL leakage. This does not prove real
  RTMPS or YouTube ingest.
- V8 later measured the faststart temporary-file behavior and removed the
  option from local segmented MP4; see the V8 results below. The comparison
  used tmpfs, so physical SSD write counts remain unmeasured.

## Current YouTube constraints

The current YouTube encoder guide lists H.265/HEVC for RTMP/RTMPS, CBR, up to
60 fps, and a recommended two-second keyframe interval. Its current HEVC
1080p60 recommended bitrate is 12 Mbps. YouTube says streams under 12 hours
can be auto-archived and streams over 12 hours may not be captured at all; a
local durable archive remains necessary. These documents do not establish that
this app's Enhanced RTMP packets are accepted. The YouTube Live API health
configuration issue documentation still describes `videoCodec` as requiring
H.264, which conflicts with the encoder guide; API health feedback for HEVC
must therefore be verified during an authorized test rather than assumed.

References: [YouTube encoder settings](https://support.google.com/youtube/answer/2853702),
[YouTube archive behavior](https://support.google.com/youtube/answer/6247592),
[LiveStreams health fields](https://developers.google.com/youtube/data/reference/rest/v3/liveStreams),
[health configuration issues](https://developers.google.com/youtube/data/reference/rest/v3/liveStreams/health_status_messages),
[GStreamer rtmp2sink](https://gstreamer.freedesktop.org/documentation/rtmp2/rtmp2sink.html),
[GStreamer MP4 muxer](https://gstreamer.freedesktop.org/documentation/isomp4/mp4mux.html),
and [GTK paintable sink](https://gstreamer.freedesktop.org/documentation/gtk4/).

## 2026-12-30: asynchronous commits and Enhanced RTMP transport health

Implemented in the current source:

- Closed recording fragments and final session completion are serialized by
  `RecordingCommitWorker`; durable fragment sync/rename and atomic manifest
  updates no longer execute on GTK's bus-watch callback. Queue order keeps
  fragment commits ahead of session completion, and controls remain disabled
  until the finish result returns. A full commit queue leaves the partial
  recording in place and reports that condition.
- Enhanced RTMP now configures the `rtmp2sink` timeout when supported, polls
  the GStreamer bus on the publisher worker at 100 ms intervals, reports
  transport failures, and exposes `out-bytes-total` and `out-bytes-acked` in
  stop diagnostics. URL text is redacted from parsed bus errors.
- Added focused tests for ordered background segment commits and the installed
  RTMP sink acknowledgement counters.

Verification: GCC and Clang release builds completed, and all 108 CTest cases
passed with each compiler (CTest `-j2`). These changes do not demonstrate a
successful RTMPS connection or YouTube ingest, and do not change audio queue
behavior. Live audio continuity and real network failure tests remain open.

## 2026-12-30: local Enhanced RTMP HEVC/AAC publish

Added the optional `fedora-enhanced-rtmp-publish-probe` target, excluded from
normal builds. It reads an existing H.265/AAC input file, paces packets by
their media timestamps, and sends GStreamer samples through the production
`GstRtmpPublisher` and `GstEnhancedRtmpSink`. With MediaMTX 1.23.0 on
`127.0.0.1:1935`, the probe submitted 90 HEVC video packets and 141 AAC packets,
reported clean finalization, and observed 455,137 outgoing bytes in the
original direct-sink run. The updated full-publisher run accepted and submitted
all 231 packets, dropped none, and completed cleanly. MediaMTX logged the
stream online with H.265 and MPEG-4 Audio tracks, recording a 3.25-second MP4.
`ffprobe` identified HEVC 640x360 video and AAC stereo audio; FFmpeg decoded
the received output without errors. This tests the publisher adapter, shared
aggregate queue admission, Enhanced RTMP sink, local server, muxed output, and
decode path. The updated probe passed through both GCC and Clang builds. The
GCC-received file was 3.249977 seconds and the Clang-received file was 3.226961
seconds; both decoded without errors. It does not test RTMPS/TLS, reconnect
after network loss, YouTube ingestion, OAuth, or long-duration operation.

Reproduction after starting a local MediaMTX RTMP listener:

```sh
cmake --build build --target fedora-enhanced-rtmp-publish-probe
build/fedora-enhanced-rtmp-publish-probe input-with-hevc-aac.flv \
  rtmp://127.0.0.1:1935/live/recorder-probe
```

The probe requires the optional FFmpeg development libraries already used by
the Fedora build. Input pacing approximates real-time delivery for this
fixture; it is not a live capture run.

Upstream references: [GStreamer 1.28 Enhanced RTMP notes](https://gstreamer.freedesktop.org/releases/1.28/),
[`eflvmux`](https://gstreamer.freedesktop.org/documentation/flv/eflvmux.html),
[`rtmp2sink`](https://gstreamer.freedesktop.org/documentation/rtmp2/rtmp2sink.html),
and [MediaMTX RTMP publishing](https://mediamtx.org/docs/publish/rtmp-clients).

## V6 integration update (2026-12-30)

These results supersede older statements in this file where they describe the
same current code differently. The code and tests were built from the working
tree after the V5 review.

### Publisher packet accounting and cancellation

- Fixed the worker ordering so the 100 ms transport health poll runs before
  taking a packet from the publisher queue.
- Added a delayed fake-sink regression that keeps 31 encoded packets queued
  across multiple health polls. It verifies 31 accepted, 31 submitted, zero
  dropped, zero pending, and monotonic video sequence order.
- Added a sink interface cancellation hook. Enhanced RTMP cancellation flushes
  its bus to wake an in-progress finalization wait; the publisher treats this
  as a normal stop. The fake-sink test verifies cancellation returns promptly
  and does not set failure.

### Enhanced RTMP queue budget

- Audio and video appsrc current bytes, buffer counts and media time are summed
  before accepting a packet. The aggregate queue rejects a packet that would
  exceed any configured bound. Both appsrc elements also have a time bound.
- Publisher diagnostics expose current Enhanced RTMP appsrc queue bytes,
  buffers and time. This is not yet one budget spanning publisher pending
  packets, appsrc, muxer and transport internals.

### Camera integration

- Production camera graph builder now has a 640x480 YUY2 V4L2 DMA-BUF route
  and a 1280x720 MJPEG plus VA JPEG decode route. Both feed VA processing and
  composition. Preview uses VA-produced DMA-BUF NV12 directly with
  `gtk4paintablesink`; the software-compatible route remains available.
- Builder tests verify the selected elements and that the preferred preview
  route has no BGRA conversion. Sequential live hardware probes for both
  camera routes, VA output, composition/HEVC decode and GTK preview had already
  passed in the V5 experiment record. The integrated application camera path
  still needs a manual end-to-end recording check.

### Build and unit-test results

| Compiler | Full app/build | Full CTest |
| --- | --- | --- |
| GCC | Passed | 114/114 passed |
| Clang | Passed | 114/114 passed |

No real YouTube broadcast was started. Real RTMPS/TLS, HEVC reconnection,
actual microphone continuity, device recovery and track quality, local
quality-based HEVC, and long-duration recording remain unverified.

The camera hardware script was rerun sequentially on the current machine after
production graph changes:

```sh
tools/experimental/verify_camera_va_routes.sh
```

All four stages passed: YUY2 DMA-BUF to VA VPP; 720p30 MJPEG through VA JPEG
decode and VPP; live camera plus synthetic screen through VA compositor and
HEVC with FFmpeg decode; and a GTK preview using VA-produced DMA-BUF. The
script removed its temporary HEVC output. This validates the standalone routes,
not the full GTK application's camera session lifecycle.

### Local quality gate and RPM packaging

`fedora-linux-app/verify-local.sh` initially exposed that `build-rpm.sh` flattened
the source archive while the spec and CMakeLists expected the repository layout
(`fedora-linux-app/`, root `src/streaming/`, and two referenced experimental
probe sources). The packaging script now stages that required layout and only
the two probe sources needed by CMake.

After the fix, the complete local quality gate passed: Debug build, compositor
benchmark target, 114/114 CTest cases, UI startup smoke, GTK sink presence,
desktop/AppStream validation, shell syntax checks, and RPM build. The RPM build
compiled with `SR_HAVE_FFMPEG_STREAMING=1`. RPM artifacts were produced under
`fedora-linux-app/packaging/rpmbuild/RPMS/x86_64/`; the RPM was not installed.

### Audio continuity sidecar telemetry

The current source now installs bounded, allocation-light pad probes at the
microphone input, system-audio input, local voice Opus queue, and AAC queue
when those boundaries exist. Stop diagnostics record observed/timestamped
buffer counts, `DISCONT` markers, PTS gaps, total missing timeline duration,
and overlaps. Unknown PTS or duration resets gap comparison so telemetry does
not infer a gap across an unobservable interval. Unit tests cover gap,
discontinuity, unknown timestamp, and overlap handling.

These counters are timestamp evidence at the selected queue boundaries. They
do not prove exact lost PCM sample counts. Device-level continuity, runtime
quality and sample-rate-aware conversion remain open.

### Original microphone archive track

Voice Archive mode now has a persisted **Keep original microphone track**
setting. With it enabled, the microphone is teed before WebRTC processing:
the processed/mixed voice remains the primary Opus track and the unprocessed
microphone is stored in a second mono Opus track at 48 kHz. The original branch
has its own bounded, non-leaky raw queue and its own encoded queue. Disabling
the setting omits that second track. GStreamer graph tests cover both forms.

A synthetic `audiotestsrc` run through the same dual-track structure produced a
Matroska file that `ffprobe` identified as two mono 48 kHz Opus audio streams.
No live microphone recording was made. This validates mux structure, not audio
quality or long-duration capture continuity.

### Local HEVC QVBR encoder smoke check

The installed `vah265lpenc` advertises CBR, VBR, CQP, and QVBR. Short 720p30
VA-backed `videotestsrc pattern=ball` runs encoded and fully decoded 120 frames
for CBR 4000 kbps, QVBR 4000 kbps (default `qpi=26`), and QVBR 4000 kbps with
`qpi=20`. Output sizes were 1,500,869, 12,131, and 19,403 bytes respectively.
These sequential runs are not matched source frames and have no visual/OCR
quality comparison; the large size difference makes file size alone
misleading. Production local and streaming policy remains CBR until a
matched-content quality/legibility comparison is available.

### Publisher aggregate queue budget

The publisher now applies its byte, buffer-count, and media-duration limits
across publisher-owned pending packets, its currently in-flight packet, and
the observable queue reported by its sink. FFmpeg reports its queued plus
in-flight packet count and allocated payload bytes; its duration report sums
queued packet durations and the in-flight packet duration. Enhanced RTMP
reports the combined GStreamer appsrc queue levels. The publisher snapshot
exposes current aggregate levels and byte/packet high-water marks.

An injected-sink regression test verifies that existing sink occupancy is
included in all three admission limits. This budget does not include opaque
FLV muxer, TLS, kernel socket, or remote receiver buffers, so it is an
observable application queue budget rather than a total end-to-end memory
ceiling. GCC and Clang Release builds completed and each CTest suite passed
117/117 after byte, packet-count, and media-duration regressions were split
into independent checks. The local Fedora quality gate also passed, including
UI runtime smoke and RPM packaging. RPM release 0.1.5-4 was built after the
package spec revision.

### Enhanced RTMP restart recovery (2026-12-30)

The V7 reconnect test initially exposed a real failure: after MediaMTX was
restarted, the rebuilt `rtmp2sink` opened a TCP socket but did not resume the
publish before the fixture ended. The new pipeline had a fresh live clock while
the packets retained the old recording timeline. Recovery now discards stale
cloud packets, waits for a fresh video keyframe, and rebases both tracks to a
common timestamp epoch at that keyframe. A reconnect counts as successful only
after outbound transport activity is observed; rebuilding the pipeline alone
is not success.

Test conditions:

- GStreamer 1.28.10, MediaMTX 1.23.0, local RTMP at `127.0.0.1:1935`.
- Input: `/tmp/sr-enhanced-hevc-loop.flv`, a 32.73-second paced H.265/AAC fixture.
- MediaMTX was stopped after 3 seconds of publishing, kept down for 2 seconds,
  then restarted.
- Probe summary: 900 video and 1,410 audio packets read; 2,125 accepted,
  2,096 submitted, 214 dropped, zero sink-queue packets reported discarded,
  four reconnect attempts and one reconnect confirmed by outbound activity.
- MediaMTX recorded the initial 2.933-second file and a resumed 28.383-second
  file. Both contained HEVC video and AAC audio and passed full FFmpeg decode.
- GCC and Clang application builds completed; all 120 CTest cases passed with
  each compiler.

This verifies local RTMP server-restart recovery with a paced prerecorded
fixture. It does not validate live portal capture during a network outage,
RTMPS/TLS, YouTube ingestion, long-duration retries, or local recording branch
isolation. Those remain separate acceptance gates.

### Camera preview production route (2026-12-30)

The idle GTK camera preview now tries the tested VA-backed MJPEG route first,
then a YUY2 DMA-BUF route, and finally the software compatibility graph. A
runtime GStreamer error advances to the next route. The preview preference now
defaults to enabled and horizontal mirroring defaults on, matching the user's
explicit choice that their raised right hand appear on the right side of the
preview. The user's settings file was updated and read back with preview and
horizontal flip enabled.

The exact VA MJPEG -> `vapostproc` -> `gtk4paintablesink` graph was run against
the attached camera for 30 buffers and reached EOS successfully in about 1.32
seconds. The application was also launched with preview explicitly enabled for
a six-second startup smoke; it remained alive and produced no camera
negotiation error. The project UI smoke test intentionally disables preview to
avoid taking the user's camera. These checks establish graph and startup
operation, but no screenshot was captured in this session, so visual hand-side
appearance was not independently inspected. The VA path requests a
modifier-bearing NV12 preview caps feature; dynamic modifier negotiation and
all-camera-mode behavior remain open.

After the camera-route edits, GCC and Clang Release builds each passed all 120
CTest cases. `fedora-linux-app/verify-local.sh` passed its Debug build, 120
tests, UI startup smoke, desktop/AppStream validation and rebuilt RPM
`0.1.5-5.fc45`.

### Full application screen, camera, preview, and independent voice run (2026-12-30)

The production GTK application was exercised on the local Wayland desktop with
the following settings: HEVC local recording, 30 FPS, camera enabled at
`/dev/video0`, live preview enabled, horizontal flip enabled, microphone
enabled, original microphone preservation enabled, and independent voice
backup enabled. The ScreenCast portal was approved for the built-in display.
The run lasted about 32.6 seconds and used the Intel VA-API low-power H.265
encoder and GPU camera-composition status path.

Outputs were written under `/tmp/sr-v7-app-integration`:

- Screen segment: 3,685,816 bytes; FFprobe reports HEVC video and AAC audio,
  32.60 seconds. Full FFmpeg decode completed successfully.
- Separate voice segment: 588,992 bytes; Matroska with processed and original
  Opus microphone tracks, about 32.17 seconds. Full FFmpeg decode completed.
- Voice sidecar recorded a bounded non-leaky input queue, 3,216 observed
  buffers, zero timestamp gaps, and one `DISCONT` marker. These counters do
  not prove exact sample preservation.
- A camera frame was visible in the recorded PiP. The GTK camera preview
  window was captured and showed a live camera image. No raised-hand gesture
  was present, so visual left/right hand orientation was not verified; the
  saved setting and production VA path both request horizontal flip.
- GCC and Clang Release CTest suites each passed 122/122 after this run.

This is a short integrated functionality check, not a multi-hour reliability,
device-removal recovery, or network-failure test. It does not establish that
the microphone backup survives an injected screen-pipeline failure, does not
measure exact lost PCM samples, and does not test RTMPS or YouTube. The
independent backup remains a separate audio pipeline and can continue if the
screen pipeline reports failure, but that failure-isolation behavior still
needs a deterministic fault-injection run.

### Local recording V8: matched-input HEVC and write-path checks (2026-12-30)

The local-only V8 pass adds a repeatable desktop-like HEVC benchmark at
`tools/experimental/benchmark_hevc_desktop_quality.py`. It generates 90
identical 1280x720 frames at 30 FPS (static editor text, scrolling code,
terminal text, and a moving window), encodes each case with the Intel VA
low-power HEVC encoder, and measures decoded frame count, VMAF, SSIM, OCR text
similarity, output bytes, and wall time. Raw reference material is kept in
`/dev/shm` by default. The run used GStreamer 1.28.10, FFmpeg 9.0.3 with
libvmaf, Tesseract 5.5.6, Pillow 12.3.0, and the Noto Sans Mono font resolved
through fontconfig.

| Mode | Bytes | VMAF | SSIM | OCR similarity | Encode wall seconds |
| --- | ---: | ---: | ---: | ---: | ---: |
| CBR 4000 kbps | 1,000,661 | 98.1489 | 0.997495 | 0.9952 | 1.180 |
| VBR 4000 kbps, 80% target | 956,641 | 98.1489 | 0.997495 | 0.9952 | 1.356 |
| QVBR QP 20 | 622,687 | 98.0667 | 0.996536 | 0.9916 | 1.149 |
| QVBR QP 24 | 550,485 | 97.9713 | 0.995733 | 0.9153 | 1.068 |
| QVBR QP 28 | 436,834 | 97.5399 | 0.993652 | 0.9932 | 1.038 |
| CQP QP 20/24/26 | 546,614 | 98.0223 | 0.995779 | 0.9879 | 1.059 |
| CQP QP 24/27/29 | 429,517 | 97.5761 | 0.993627 | 0.9908 | 1.058 |

All modes decoded 90 frames. QVBR QP 20 reduced this fixture by 37.8% versus
CBR with close, but not identical, measured quality. QVBR QP 24's unexpectedly
lower OCR similarity shows why the bitrate/size result alone is insufficient.
This is one short synthetic run on one device; it does not establish motion,
camera-overlay, multi-hour, thermal, or cross-content behavior. The local
recording UI now offers QVBR QP 20 as a selectable quality-based HEVC policy;
its setting defaults on for local HEVC and the encoder remains CBR whenever a
cloud output is requested. H.264 and CBR compatibility paths remain available.

The MP4 muxer experiment used the same 90-frame, 3-second 1280x720 H.264
fixture with outputs and the faststart temporary file on `/dev/shm`. Both
outputs fully decoded. `strace` counted 1,667,179 bytes written to the
faststart temporary file plus final MP4, versus 834,968 bytes to the ordinary
MP4 output. This is a controlled tmpfs syscall comparison, not a physical SSD
measurement, but it demonstrates the extra media-sized temporary write. Local
segmented MP4 recording therefore no longer enables `mp4mux faststart`; the
segment split/finalization lifecycle remains in place. A splitmuxsink segment
decode test passes without faststart. No fsync, rename, manifest, or segment
durability behavior was removed.

The current camera inventory reports 30 FPS for 640x480 YUY2 and 1280x720
MJPEG; the camera also offers 1280x720 YUY2 at 10 FPS. It does not advertise
15 FPS in the enumerated modes, so a 15 FPS native-capture preset was not
added. The production MJPEG graph now bounds and drops old complete compressed
frames before `jpegparse`/VA JPEG decode. GTK preview requests DMA-BUF without
pinning a DRM modifier; the tested local negotiation selected a tiled YU16
modifier for the VA output. This confirms one dynamic preview negotiation,
not universal modifier compatibility or elimination of internal copies. The
screen PipeWire modifier-aware route and camera recording path remain separate
and retain their known working configurations.

PCM continuity telemetry now counts frames in observed PCM buffers at the
instrumented queue boundary, caches negotiated `GstAudioInfo` on CAPS events,
and applies a two-sample timestamp tolerance. Timestamp-derived missing
sample counts are explicitly estimates; they are not an exact count of loss
before or after the probe. Unit tests cover sample counting, rounding
tolerance, gaps, and unknown sample metadata. A current-build voice-only run
was started but could not be cleanly stopped through the UI automation, so its
partial file is not used as a completed runtime result. Exact-source-loss,
device hotplug, injected screen failure, audio quality comparison, and
multi-hour continuity remain open.

After the V8 edits, GCC and Clang Release builds each passed all 124 CTest
cases. The CMake/RPM metadata now includes the GStreamer audio development
dependency required by the PCM format-aware telemetry. No 30-minute,
two-hour, or 12-hour acceptance run was performed in this pass.
