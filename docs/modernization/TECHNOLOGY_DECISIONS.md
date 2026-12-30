# Technology decisions

**Decision date:** 2026-12-30

## Production baseline

- Keep the application in **C++23**. Both GCC 16.2.1 and Clang 23.1.8 build
  the current Fedora source and pass all 117 registered CTest cases.
- Keep GTK4/libadwaita, portal + PipeWire capture, GstVA and the existing
  hardware HEVC/H.264 paths. Do not replace a working subsystem solely because
  another API or library has a higher version number.
- Keep GStreamer 1.28.10 as production. 1.29.2 is the development line.
- Keep H.264 fallback and HEVC local preference. Do not switch to HEVC SCC,
  HEVC 4:4:4, VP9, native VPL, or Vulkan Video as a product default from
  capability tables alone.
- Keep the tested fixed PipeWire DMA-BUF modifier until a measured dynamic
  negotiation prototype can negotiate, import, encode, and fall back safely.
- Keep FFmpeg 9.0.3 from Fedora for the app. Compare 9.1 in isolation before
  changing linked libraries or RPM dependencies.

## Experimental priorities

1. Camera DMA-BUF preview: the camera exports DMA-BUF in a tested mode and GTK
   sink accepts DMA_DRM, while the app still converts preview to BGRA system
   memory. Prototype a separate branch and measure CPU, latency, visible
   quality, and impact on recording.
2. SCC runtime mismatch: GStreamer and VPL advertise SCC, but both real encode
   paths fail on current installed runtimes. Keep blocked; test updates only
   after recording exact runtime/driver versions and preserving the passing
   HEVC Main baseline.
3. HEVC 4:4:4/Main10: test at matched text quality and playback targets.
4. Dynamic modifier and PipeWire explicit sync: keep isolated from production
   capture until both format negotiation and timeline lifetime are proven.
5. VPL 2.18 dispatcher vs API 2.17 runtime: compare only after API-level and
   runtime feature queries; the SDK version alone does not imply API 2.18
   hardware support.
6. FFmpeg 9.1: isolated build/packet roundtrip/TLS/network fault comparison;
   no system library replacement yet.
7. GCC/Clang LTO, ThinLTO, and PGO: use representative capture and voice
   workloads and compare against the currently passing Release builds.

8. Streaming queue accounting now shares one publisher-level admission budget
   across local pending/in-flight packets and sink-reported queues. Keep the
   limitation explicit: opaque muxer and transport memory cannot be measured
   through the current sink APIs.

## Explicitly not chosen

- **C++26:** not the project language. Do not create a C++26 benchmark target
  or introduce experimental SIMD/contracts/reflection in this modernization
  phase. Keep all project code and probes at C++23.
- Vulkan Video as an encoder on this audited Iris Xe stack: no Vulkan Video
  extension was advertised. External memory and timeline semaphore support do
  not imply video encode support.
- Unmeasured changes to scheduler, thermal controls, filesystem durability,
  or global power settings.
