# Fedora YouTube Streaming and Hybrid Recording Plan

Updated: 2026-12-30
Status: Fedora now prefers Intel low-power H.265 for local MP4 recording and
routes H.265/AAC cloud output through GStreamer 1.28 Enhanced RTMP V2
(`eflvmux` + `rtmp2sink`). H.264 remains the startup compatibility fallback
and uses the portable FFmpeg FLV worker. Packet timestamp discontinuities and
caps changes trigger explicit cloud recovery/failure behavior, and closed
local segments are committed independently with an atomic session manifest.
Both transport paths have passing loopback MediaMTX roundtrips. The H.265
`GstEnhancedRtmpSink` test submitted 90 HEVC frames and 142 AAC packets; the
receiver recorded 89 HEVC frames and 141 AAC packets in 2.986 seconds, and
FFmpeg decoded the result. It uses synthetic encoded input, so the complete
GTK/portal capture-to-encoder-to-network graph is still unverified. OAuth and
an authorized YouTube broadcast are not implemented.

## Goal

Add local, cloud, and hybrid recording to Fedora without allowing a slow or
failed network to block local capture. Reuse portable packet and lifecycle
contracts from Windows where they fit. Keep screen authorization, PipeWire,
VA processing, GNOME credential storage, and Fedora UI integration native.

## Existing evidence and project assets

- Fedora uses GStreamer 1.28.10, the current stable release on 2026-12-30.
  Installed `eflvmux`, `rtmp2sink`, and Intel `vah265lpenc` support the selected
  H.265 Enhanced RTMP route. No stack upgrade was needed for this feature.
- Fedora's active low-power VA encoder and standard VA encoder expose CBR on
  this iHD device. Quick Sync exposes CBR but defaults to VBR. The current
  GStreamer documentation describes CQP as the generic `vah264lpenc`
  `rate-control` default, so the app now sets the mode explicitly.
- A 20-second synthetic moving encode used 1920×1080 BGRA input, VA VPP
  conversion/scaling to 1280×720 NV12, and `vah264lpenc rate-control=cbr
  bitrate=8000 key-int-max=60`. The MP4 contained 600 H.264 frames at 30 FPS,
  measured 7.60 Mbps, and passed a full FFmpeg decode. This is a VA encoder/VPP
  result, not an end-to-end PipeWire or live YouTube result.
- Windows already has `EncodedPacket`, `EncodedPacketSink`,
  `FfmpegFlvSink`, `EncodedSinkSnapshot`, and `workflow_state.h`. The sink
  source has no Windows API calls and implements bounded packet/byte queues,
  network deadlines, cancellation, reconnect accounting, and keyframe restart.
  Its Linux portability is not yet built or tested.
- The matching RPM Fusion `ffmpeg-devel` 9.0.3 package is installed in the
  current development environment. The Windows sink source compiles with GCC
  16.2.1 and Clang 23.1.8 against Fedora's FFmpeg 9.0.3 headers, and its nine
  existing unit tests pass with both compilers. It is wired into the Fedora
  test build as an optional target; no runtime dependency has been added to
  the recorder. The app now links it when FFmpeg development files are
  available; this establishes build/test wiring, not RTMPS operation.
- The installed GStreamer RTMPS path avoids an FFmpeg build dependency but
  still needs reconnection and branch-isolation tests.
- A Fedora GStreamer packet adapter now translates fixed `h264parse` AVC and
  `aacparse` raw caps plus `codec_data` into the Windows `EncodedTrackFormat`
  and copies encoded access units into `EncodedPacket`. It maps buffer PTS/DTS
  through each `GstSample` TIME segment before converting nanoseconds to the
  shared 100-ns clock. This matters on the installed VA encoder: a synthetic
  run emitted its first H.264 PTS/DTS at 3,600,000,000,000,000 ns with a
  matching segment start, so the packet must begin at running time zero.
  Eight adapter tests cover video/audio caps, packet metadata, timestamp
  offset, keyframe flags, malformed framing and missing timestamps; a short
  synthetic VA H.264 plus FFmpeg AAC probe passed through the adapter. The
  adapter is connected to an asynchronous publisher. The publisher has an
  independent bounded packet queue and worker. A separately repeatable
  `tests/integration/run_local_rtmp_roundtrip.sh` test now publishes paced
  synthetic H.264/AAC through the portable sink to a loopback MediaMTX RTMP
  receiver. GCC and Clang runs each muxed 90 H.264 frames and 142 AAC packets;
  receiver files contained 89 H.264 frames and 140-141 AAC packets over
  2.967-2.987 seconds. Both outputs passed a full FFmpeg decode. This covers
  initial RTMP connect, packet delivery and clean finalization, not RTMPS/TLS
  or the GTK/portal app graph.
- The screen recorder offers an optional session-only RTMP(S) URL field.
  Supplying a URL adds bounded encoded tee branches while preserving the local
  MP4 branch. H.265 selects `eflvmux` Enhanced RTMP V2; H.264 selects the
  portable FFmpeg FLV sink. The URL is cleared from the UI on Record and is not
  persisted. This is a manual-key prototype; OAuth, broadcast creation,
  cloud-only mode, and validated reconnect behavior remain open.
- The app and publisher build, and all 97 registered Fedora tests pass with
  both GCC and Clang. Regression coverage includes caps-change abort,
  timestamp-gap/keyframe recovery, local RTMP startup deadlines, and
  individually finalized MP4/Matroska fragments with atomic manifest updates.
  This does not validate the real portal-to-network graph, remote reconnect,
  local branch isolation under a live network failure, or a YouTube broadcast.
- Audio-only microphone/system-input queues and the Opus packet queue now
  collect low-overhead queue-overrun event counters even when verbose queue
  tracing is disabled. This reports saturation events, not an exact dropped
  sample count or missing audio duration; actual microphone continuity and
  device recovery still require live-device testing.
- H.265 is now the default hardware codec preference. The candidate order is
  Intel VA low-power H.265, VA low-power H.264, Quick Sync H.264, VA H.264,
  then OpenH264. H.265 uses HVC1 access units for MP4 and Enhanced RTMP; H.264
  remains selectable and is also retried automatically if H.265 startup fails.
  The existing synthetic HEVC MP4 decode passed, and the direct GStreamer
  Enhanced RTMP path was separately exercised against local MediaMTX. A fresh
  `tests/integration/run_enhanced_rtmp_roundtrip.sh` exercises the new sink
  class against loopback MediaMTX and decodes the receiver output. The
  application’s portal graph, remote RTMPS and matched-quality text fidelity
  still need validation; bitrate savings have not been benchmarked.
- Local video now uses ten-minute MP4 segments and voice archives use
  fifteen-minute Matroska segments through `splitmuxsink` asynchronous
  finalization. The app handles each `splitmuxsink-fragment-closed` message,
  verifies and fsyncs that regular non-empty fragment, atomically promotes it
  without overwriting an existing name, and updates a 0600 session manifest.
  Clean stop promotes any remaining partial segments; interrupted or failed
  finalization keeps them marked `.partial` for review. Synthetic MP4 and
  Matroska lifecycle tests pass; hard-kill and power-loss recovery are not
  validated.

## Target data flow

```text
ScreenCast portal -> PipeWire -> GstVA VPP -> H.264 CBR encoder
                                             |-> local MP4 mux -> file
                                             `-> bounded cloud sink -> FLV/RTMPS

PipeWire audio -> AAC-LC encoder              |-> local MP4 mux
                                             `-> bounded cloud sink
```

Use one video/audio encode for hybrid mode when both outputs share codec,
resolution, frame rate, bitrate, profile and audio format. If the user selects
different settings, make the cost of a second encode explicit rather than
silently changing local quality. Compressed packet fanout must not copy raw
frames or introduce a second encoder session when formats match.

The local MP4 branch remains authoritative for local recording. Network errors,
TLS setup, reconnect waits, or cloud cancellation must not stop or delay its
mux/finalization path. Queue bounds and worker ownership should follow the
Windows `EncodedPacketSink` contract, but the Fedora integration must be tested
with GStreamer and this machine's installed driver.

## Initial stream profile

| Setting | Initial value |
| --- | --- |
| Resolution / cadence | 1280×720 at 30 FPS |
| Video | H.264, NV12, explicit CBR, 8 Mbps target |
| Keyframes | Maximum interval of 2 seconds |
| Audio | AAC-LC stereo, 128 kbps; use the YouTube-recommended stereo sample rate for cloud-only, and share it in hybrid mode where compatible |
| Transport | RTMPS over TLS with certificate verification and SNI |
| Broadcast visibility | Private unless the user explicitly chooses another option |
| Credentials | OAuth through the system browser; refresh token and ingestion secret in GNOME Secret Service |

YouTube's live encoder guide currently recommends CBR, H.264, a 2-second
keyframe interval and 8 Mbps for 720p30 H.264. RTMPS uses port 443 and the
YouTube ingestion hostname must be provided as TLS SNI. The authorized stream
URL/key must never appear in logs, diagnostics, shell history, or crash text.

## Implementation stages

### S0 — Encoder contract: complete for the current VA path

- Explicit CBR for VA low-power, regular VA, and Quick Sync candidates; explicit
  bitrate mode for OpenH264.
- Two-second keyframe maximum from `fps * 2`.
- Unit tests cover each backend's GStreamer property fragment.
- Synthetic VA VPP-to-encoder output is decoded and its measured bitrate is
  checked against the target. Repeat on another driver/backend before claiming
  cross-backend parity.

### S1 — Portable packet bridge and sink decision

1. **Portability check complete:** the existing Windows `EncodedPacket` and
   `FfmpegFlvSink` source and nine tests build/pass on Fedora against FFmpeg
   9.0.3 with GCC and Clang. Do not change the Windows implementation merely
   to make the first Fedora port fit. The portable sink now passes a paced
   loopback MediaMTX roundtrip and receiver-side FFmpeg decode. Remote RTMPS
   validation remains open.
2. **First adapter pass complete:** GStreamer AVC and AAC raw caps, codec
   configuration, access-unit payload, PTS/DTS/duration and keyframe metadata
   are converted to the shared packet contract; synthetic installed-encoder
   samples passed. Next validate both tracks from the app's actual recording
   graph, including pause/resume and A/V running-time alignment.
3. Compare two options with identical H.264/AAC input:
   - independent GStreamer `flvmux ! rtmp2sink` branch;
   - GStreamer appsink packet adapter feeding the existing bounded FFmpeg sink.
4. Test TLS verification/SNI, startup timeout, bounded queue behavior,
   disconnect, reconnect-at-keyframe, cancellation and local-file continuity.
   The loopback runner covers initial RTMP connection, delivery and receiver
   decode only.
5. Choose the smallest path that provides correct RTMPS security and the
   required recovery behavior. Record packet copies, CPU time, memory bounds,
   queue high-water marks and reconnect results.

### S2 — GStreamer pipeline modularization and fanout

- Move pipeline construction and bus handling out of `main.cpp` into a native
  recorder pipeline component with separate capture, audio, encoder, local
  mux, and streaming interfaces.
- Keep the current local MP4 pipeline as the first sink and add cloud as an
  optional independent consumer.
- Bound every queue. Avoid dropping arbitrary H.264 packets; after reconnect,
  discard until an IDR/keyframe and provide codec configuration again.
- Give each sink explicit start, stop, finalize, cancel, snapshot and failure
  results. Keep the GTK layer responsible for user choices and status only.

### S3 — YouTube API and local test service

- Implement desktop OAuth with an unpredictable state value, loopback redirect,
  system browser and the narrowest YouTube scope that supports broadcast and
  stream management. Use libsecret/Secret Service, never a plaintext token
  file. Redact stream IDs and ingestion secrets from logs.
- Create and bind broadcast/stream resources through the YouTube Live API;
  explicitly set privacy and do not silently transition to public live state.
- Add mock API tests for creation, bind, readiness, stop, cancellation,
  quota/API failures and token refresh before asking for a real account flow.
- Test RTMP/RTMPS transport against a local controlled endpoint and inject
  disconnects before authorizing a YouTube stream.

### S4 — Authorized private broadcast

- Ask for account authorization only after S1-S3 pass and show the exact
  selected channel, title, privacy, resolution and bitrate before creation.
- Keep the first API-created broadcast private and require a deliberate Start
  action. Show stream health and incoming bitrate; Stop must finalize local
  recording and terminate cloud transmission independently.
- Validate YouTube's received stream and recording. Do not infer success from
  an RTMPS socket opening or from local encoder counters alone.

## Decisions still open

- Whether to build and package the portable FFmpeg sink or keep the first
  prototype entirely in GStreamer with `rtmp2sink`.
- Whether a network branch should reconnect inside GStreamer or use the
  existing Windows packet worker after a Linux build proves it portable.
- Whether hybrid mode should use the same AAC sample rate as local recording
  or a shared cloud-compatible rate when YouTube constraints differ.
- Whether OAuth and YouTube API orchestration live in C++/libsecret or reuse a
  protocol-only Python worker with tokens still held by a Secret Service-backed
  credential adapter.

No real broadcast, account credentials, API client secret, or stream key has
been created or used for this plan.

## References

- [GStreamer `vah264lpenc`](https://gstreamer.freedesktop.org/documentation/va/vah264lpenc.html)
- [GStreamer `vah265lpenc`](https://gstreamer.freedesktop.org/documentation/va/vah265lpenc.html)
- [GStreamer `flvmux`](https://gstreamer.freedesktop.org/documentation/flv/flvmux.html)
- [GStreamer `rtmp2sink`](https://gstreamer.freedesktop.org/documentation/rtmp2/rtmp2sink.html)
- [YouTube live encoder settings](https://support.google.com/youtube/answer/2853702)
- [YouTube RTMPS ingestion](https://developers.google.com/youtube/data/live/guides/rtmps-ingestion)
- [YouTube broadcast and stream implementation](https://developers.google.com/youtube/data/live/guides/implementation/broadcasts-and-streams)
- [YouTube Live broadcast lifecycle](https://developers.google.com/youtube/data/live/life-of-a-broadcast)
- [Google OAuth for installed applications](https://developers.google.com/identity/protocols/oauth2/native-app)
- Windows packet/sink sources: `src/streaming/encoded_packet.h`,
  `src/streaming/ffmpeg_flv_sink.h`, `src/streaming/ffmpeg_flv_sink.cpp`, and
  `src/streaming/workflow_state.h`.
