# GStreamer 1.28 capabilities in Fedora Screen Recorder

**Reviewed:** 2026-12-30  
**Local runtime checked:** GStreamer 1.28.10

This note separates API availability from project adoption and runtime evidence. GStreamer 1.28 adds useful observability and integration options, but it does not make every pipeline element support every feature automatically.

## Appsink queue bounds and counters

The cloud publisher branches use named Appsinks with explicit buffer and byte bounds; the audio Appsink also has a time bound. Where enabled, they use `leaky-type=downstream`. The older `drop=true` property is deprecated in 1.28. The adjacent `queue` elements retain their own `leaky=downstream` setting; that property is still the queue element's API.

Current limits are deliberately bounded:

| Branch | Queue caps (buffers / bytes / time) | Appsink caps (buffers / bytes / time) |
| --- | --- | --- |
| Cloud video | 8 / 8 MiB / disabled | 8 / 8 MiB / disabled |
| Cloud audio | 24 / 256 KiB / disabled | 24 / 256 KiB / 1 s |

The application reads Appsink `in`, `out`, `dropped`, and current queue levels for buffers, bytes, and time. Stop diagnostics record every value; the UI shows exact Appsink drops and currently queued buffer counts. When the Appsink drop counter advances, the publisher receives an upstream-discontinuity indication. For video, it drops dependent delta frames and asks the encoder for a fresh keyframe before resuming.

These exact counters apply to the Appsink's internal queue only. `GstQueue` does not expose equivalent `in/out/dropped` properties in the installed 1.28.10 build. Its existing overrun diagnostics and downstream timestamp/`DISCONT` checks remain necessary. A leaky queue can therefore discard data before Appsink without that event appearing in Appsink's `dropped` count; the project must not describe the combined paths as exact per-boundary accounting yet.

The current limits are policy choices, not benchmark-optimized values. A single large HEVC keyframe may exceed a byte cap. The synthetic H.264 `splitmuxsink` integration test does not reach EOS when either video time cap is enabled on the tee queue or Appsink; it passes when both are disabled. Video queue duration remains visible in telemetry, while buffer and byte limits bound memory. Audio keeps buffer and byte limits on the tee queue and a one-second duration cap on Appsink. The publisher's keyframe recovery is responsible for restoring a decodable stream after drops. Validate these values with the actual encoder, resolution, bitrate, and receiver before treating them as final.

## Appsink callback path

The RTMP Appsinks now use `gst_app_sink_set_callbacks()` instead of the `new-sample` GObject signal. This avoids signal dispatch for every compressed sample. The callback still only pulls/submits the encoded sample to the publisher; network I/O remains on the publisher worker. `emit-signals` is therefore not enabled.

GStreamer 1.28 also provides `GstAppSinkSimpleCallbacks`. The classic `GstAppSinkCallbacks` API is the direct native C interface needed here and avoids adding a second callback path. No claim is made that callback replacement materially changes end-to-end CPU until measured under equivalent recording and streaming loads.

## Shared task-pool contexts

`GstSharedTaskPool` and `gst.task.pool` context APIs are available, but this does not mean the current VA, PipeWire, queue, compositor, and muxer elements accept a shared pool. The shared pool defaults to one worker, and GStreamer documents deadlock risk when dependent pad tasks share a pool. The 1.28 release notes identify integration in GES, not a general opt-in for this application's pipeline.

Do not force one pool globally. A future experiment should first record per-element task/thread counts, identify elements that issue `GST_MESSAGE_NEED_CONTEXT` for `gst.task.pool`, and compare CPU scheduling and latency with independent pools. Keep unrelated/blocking source, sink, and mux tasks isolated. Until a supported element requests or documents this context, the status is **researched, not adopted**.

## Asynchronous device monitoring

The application now starts a `GstDeviceMonitor` for `Video/Source` and `Audio/Source`. Its bus is watched by the GLib main context and handles asynchronous monitor-started and device-added/removed messages. Camera additions/removals refresh the existing `/dev/video*` dropdown, keep a still-present selection, and stop/reopen preview when needed. Audio changes are surfaced in status text; microphone capture still uses the PipeWire/PulseAudio default-source path, so this is notification and default-source handling rather than a new microphone picker or a proven in-flight source-recovery mechanism.

The monitor bus callback does not call `gst_device_monitor_get_devices()`. This avoids blocking GTK while providers start; in 1.28.3 and later that API can wait for asynchronous startup. The existing `/dev/video*` scan remains the camera identity source because it matches the application's V4L2 pipeline device path.

## Tracing and quality measurement

Core tracing and optional tracer plugins are distinct. The checked machine has core tracers such as `latency`, `leaks`, `log`, `rusage`, and `stats`. The `queue-levels`, `buffer-lateness`, and `pad-push-timings` tracers are supplied by the `rstracers` plugin, which is not installed in this environment. `gst-inspect-1.0 queue-levels` is not the right discovery check because tracers are not normal pipeline elements; inspect the plugin or run the tracer registry/help for the installed build.

Development-only examples (confirm a tracer exists before relying on its output):

```sh
GST_DEBUG='GST_TRACER:7' GST_TRACERS='latency(flags=pipeline+element)' ./fedora-screen-recorder
GST_DEBUG='GST_TRACER:7' GST_TRACERS='leaks' ./fedora-screen-recorder
GST_DEBUG='GST_TRACER:7' GST_TRACERS='rusage' ./fedora-screen-recorder
```

When `rstracers` is installed and visible to the runtime, add targeted runs for `queue-levels`, `buffer-lateness`, and `pad-push-timings`. Keep tracer runs separate from performance measurements because tracing changes overhead. The 1.28 buffer-pool instrumentation can help diagnose pool reuse, but by itself it does not prove DMA-BUF zero-copy or eliminate internal driver copies.

VMAF belongs in offline encoded-quality benchmarks, not the live production pipeline. GStreamer's VMAF element is documented upstream but is not present in the checked local plugin set. FFmpeg with `libvmaf`, `ssim`, and `psnr` filters is available locally for controlled source-versus-encode comparisons. Include text readability and motion cases; a metric alone does not establish acceptable desktop-recording quality.

## Project status

| Capability | Status after this change |
| --- | --- |
| Bounded Appsink queues by buffers/bytes; audio duration cap | Implemented in cloud branches |
| Appsink `leaky-type` instead of deprecated `drop` | Implemented |
| Appsink levels and exact local drop counters | Implemented in telemetry and stop diagnostics |
| Appsink drop triggers video GOP recovery | Implemented with a regression test |
| Native Appsink callback API | Implemented; performance benefit unmeasured |
| Exact counters for `GstQueue` drops | Not available from its installed public properties |
| Shared task-pool context | Researched; no blanket adoption |
| Async device monitor and camera dropdown refresh | Implemented; hardware hotplug not exercised in this run |
| Microphone picker and in-flight source recovery | Follow-up work |
| Optional `rstracers` plugin | Not installed; current core tracing remains available |
| VMAF in production | Not applicable; use offline quality comparison |

## HEVC screen-content and high-chroma formats

The separate [HEVC screen-content research note](HEVC_SCREEN_CONTENT_RESEARCH.md)
records a dated local capability check. The Intel VA driver advertises HEVC SCC
profiles and `vah265lpenc` exposes matching `screen-extended-*` caps, but all
tested SCC profile/input combinations failed at VA encoder config creation.
These caps therefore do not establish a working SCC encode path on this
machine. Ordinary HEVC Main 4:4:4 did pass a short synthetic VUYA encode and
full decode (`yuv444p`); quality, sustained performance, and playback
compatibility remain unmeasured. Keep SCC and 4:4:4 experimental.

The installed `vavp9lpenc` also exposes hardware VP9 encode caps for profiles
0–3, with NV12, VUYA, P010, and Y410 inputs. That is a capability observation,
not an encode/decode result or a reason to change the HEVC product direction.

## Upstream references

- [Appsink element reference](https://gstreamer.freedesktop.org/documentation/app/appsink.html)
- [Appsink application API](https://gstreamer.freedesktop.org/documentation/applib/gstappsink.html)
- [GstTaskPool and shared task pool](https://gstreamer.freedesktop.org/documentation/gstreamer/gsttaskpool.html)
- [GstContext API](https://gstreamer.freedesktop.org/documentation/gstreamer/gstcontext.html)
- [GstDeviceMonitor](https://gstreamer.freedesktop.org/documentation/gstreamer/gstdevicemonitor.html)
- [GstMessage device-monitor messages](https://gstreamer.freedesktop.org/documentation/gstreamer/gstmessage.html)
- [GStreamer tracing design](https://gstreamer.freedesktop.org/documentation/additional/design/tracing.html)
- [Pad push timings tracer](https://gstreamer.freedesktop.org/documentation/rstracers/pad-push-timings.html)
- [Buffer lateness tracer](https://gstreamer.freedesktop.org/documentation/rstracers/buffer-lateness.html)
- [GStreamer VMAF element](https://gstreamer.freedesktop.org/documentation/vmaf/index.html)
- [GStreamer 1.28 release notes](https://gstreamer.freedesktop.org/releases/1.28/)
