# Hardware capability and runtime evidence

**Host:** Intel Core i7-1255U / Iris Xe, Intel iHD driver 26.3.5, libva 2.24.1

## Intel media paths

| Capability | Advertisement/API report | Runtime evidence | Status |
| --- | --- | --- | --- |
| HEVC Main VA low-power | `vainfo` reports `EncSliceLP`; `vah265lpenc` caps include Main/NV12 | Synthetic encode succeeds | Verified short path |
| HEVC 4:4:4 VA low-power | Main444/444-10 profiles and VUYA/Y410 caps | VUYA/Main444 generated HEVC Rext `yuv444p`; full FFmpeg decode passed | Verified short path only |
| HEVC SCC via GstVA | `vainfo` + `vah265lpenc` advertise SCC profile/cap pairs | NV12, P010, VUYA and Y410 attempts fail in `vaCreateConfig` | Not usable on this installed path |
| HEVC SCC via VPL | `vpl-inspect` API 2.17 hardware report lists `MFX_PROFILE_HEVC_SCC`, VA surface and system surface formats including NV12, P010, AYUV and Y410 | `sample_encode h265 ... -CodecProfile 9` returns `MFX_ERR_UNSUPPORTED` in frame-allocation/query. Same short Main profile test succeeds and fully decodes. | Advertised by capability query, failed actual SCC encode |
| VPL HEVC Main | Runtime API 2.17 report | 30-frame 640x360 Main encode succeeds; FFprobe reports Main and FFmpeg fully decodes | Verified short path |
| VP9 low-power | VA driver advertises encode; `vavp9lpenc` caps include profiles 0–3, NV12/VUYA/P010/Y410 | Caps only; no file encode/decode in this audit | Candidate only |
| AV1 | VA profile has VLD decode entrypoint only | No hardware encode entrypoint in `vainfo`; current Iris Xe is not an AV1 encoder | Decode only |
| Vulkan Video | External memory and synchronization extensions available | No `VK_KHR_video_*` device extensions found | Not supported in current audited device stack |

SCC's profile/caps advertisement is not proof of executable encoding. The VPL
result is especially useful: oneVPL reports an SCC profile and formats, but
the shipped sample encoder cannot allocate the SCC configuration on this
runtime. A native VPL integration should not begin until this contradiction is
resolved or a driver/runtime update changes the result.

## Camera and preview

| Capability | Evidence | Status |
| --- | --- | --- |
| Camera V4L2 formats | `/dev/video0` advertises MJPEG up to 1280x720@30 and YUYV including 640x480@30 and 1280x720@10 | Enumerated |
| V4L2 DMA-BUF export | Reproducible C++23 `fedora-camera-dmabuf-probe`, `v4l2src io-mode=dmabuf`, YUY2 640x480@30 into Appsink; 12 of 12 buffers held `GstDmaBuf` memory | Verified short capture, no file written |
| GTK preview direct DMA-BUF | Local `gtk4paintablesink` advertises `video/x-raw(memory:DMABuf),format=DMA_DRM` | Sink supports it; app preview currently inserts `videoconvert` and `videoscale`, then forces BGRA system memory, so current application does not exercise the direct path |
| Camera DMA-BUF to GTK preview | No direct camera-to-sink negotiation or visual latency test completed | Follow-up experiment |

The camera probe validates this webcam's exported YUYV route, not every
resolution/format, encoded MJPEG path, compositor input, or GTK import. Keep the
existing preview as fallback while a separate DMA-BUF branch is tested.

## Screen capture and synchronization

- Current PipeWire capture policy pins the successful `AR24:0x0100000000000002`
  DRM modifier. Keep that tested path until an experiment intersects formats
  and modifiers from both producer and VA importer and can preserve fallback.
- PipeWire documents `SPA_META_SyncTimeline` and DRM SyncObj acquire/release
  points, but this app's GStreamer capture path has not shown that metadata at
  runtime. Treat explicit synchronization as unnegotiated/unverified.
- The successful screen DMA-BUF trace proves buffers enter VA processing. It
  does not prove driver-internal copy elimination.
