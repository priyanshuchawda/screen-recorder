# Modernization experiment results

**Date:** 2026-12-30
**Repo base:** `75c87fe` plus the current audit changes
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
export for this selected webcam format and mode; direct GTK import remains
untested. The probe is preserved as
[`tools/experimental/v4l2_dmabuf_probe.cpp`](../../tools/experimental/v4l2_dmabuf_probe.cpp)
and is available as an `EXCLUDE_FROM_ALL` CMake target:

```sh
cmake -S fedora-linux-app -B build -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build --target fedora-camera-dmabuf-probe
build/fedora-camera-dmabuf-probe /dev/video0
```

It compiled with GCC 16.2.1 and Clang 23.1.8. GCC execution returned
`buffers=12 dmabuf_buffers=12 dmabuf_memories=12`.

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
DMABUF preview, FFmpeg 9.1 build, PGO/LTO speed comparison, VPL vs GstVA
performance comparison, or live streaming was run. Those remain explicit
experiments rather than project capabilities.
