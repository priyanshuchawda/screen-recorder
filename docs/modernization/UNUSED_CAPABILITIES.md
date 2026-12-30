# Available capabilities not yet used or not yet proven

This list separates an API or caps advertisement from an application path and
from measured benefit.

| Capability | Current project behavior | Evidence / risk | Next gate |
| --- | --- | --- | --- |
| GTK `gtk4paintablesink` DMA-BUF input | Both standalone and in-recording previews force `format=BGRA` after `videoconvert`/`videoscale` | Sink caps include DMABuf; actual webcam exported 12/12 YUYV buffers as GstDmaBuf. Caps matching alone does not prove GTK import | Prototype `v4l2src io-mode=dmabuf` to GTK sink and measure conversion count, frame age, CPU, dropped frames, and recording isolation |
| GdkDmabufTextureBuilder | Not used by app | GTK API exists; GStreamer sink already provides a higher-level GTK paintable route | Prefer testing sink first; direct builder only if it improves lifecycle/control |
| HEVC SCC | Not enabled as product mode | VA and VPL advertise it; GstVA and VPL sample actual encode attempts fail | Keep blocked; isolate driver/runtime bug and retest after relevant update |
| HEVC 4:4:4 / 10-bit | No user-facing mode | Main444 VUYA short encode/decode passed; Y410/Main444-10 not tested | Build fixed-content comparison at equal perceptual text quality, bitrate/file size, GPU cost and decode compatibility |
| VPL preprocessing and video-memory bitstream APIs | No app integration | Installed VPL dispatcher is 2.18, but hardware runtime reports API 2.17. `vpl-inspect` lists surface handle types; no project benchmark proves benefit | Check API/extension version and test an isolated VPL adapter; compare with current GstVA end-to-end |
| Dynamic DRM modifier selection | Project pins one working Intel Y-tiled AR24 modifier | Broad negotiation risks choosing caps that PipeWire advertises but VA cannot import | Query and intersect both sides, then run capture, encode, decode and fallback matrix before replacing fixed policy |
| PipeWire explicit sync | Not observed/negotiated by app | Protocol requires both producer and consumer support and timeline metadata | Native SPA experiment; check DRM syncobj/timeline capabilities and metadata at buffer delivery |
| PipeWire `target-object` | App currently uses deprecated `path` property with portal node identifier | Installed `pipewiresrc` marks `path` deprecated; `target-object` takes a source name/serial. Identifier semantics need a portal-backed compatibility test | Test node-ID-to-target-object mapping against a real portal session before migration |
| GStreamer shared task pool | No global shared pool forced | Plugin APIs exist but elements in this graph have not been shown to request/accept a shared task-pool context | Count threads/tasks first; adopt only for cooperating elements and show lower CPU/latency without starvation |
| VPL SCC | No app integration | Runtime inspection says advertised; native sample encode fails with `MFX_ERR_UNSUPPORTED` | Do not proceed until exact runtime/driver capability mismatch is fixed |
| FFmpeg 9.1 | App links Fedora FFmpeg 9.0.3 | Upstream 9.1 exists; replacing distro libs risks ABI and dependency mismatch | Isolated prefix/container build and packet/RTMPS regressions before packaging |
| CMake SPDX SBOM | No SBOM in current install | CMake 4.5 supports SBOM for export sets; current app has no export set | Decide whether to add an export/packaging artifact or use Fedora/RPM tooling for package SBOM |
| Packet-buffer zero-copy | Adapter maps GstBuffer and copies into a vector; Enhanced RTMP sink allocates/fills a new GstBuffer from packet bytes | Compressed-packet copies, not raw-frame copies. Lifetime and accounting are currently simple and tested | Benchmark allocation count/CPU/latency; replace only with lifetime-safe shared GstBuffer/ref-counted FFmpeg packet and a measurable gain |
| PGO / LTO / ThinLTO | No project-specific representative PGO result | Compiler optimization flags alone do not show recorder improvement | Establish GCC/Clang build/cadence baseline, then profile the same audio-only, screen, camera, hybrid sessions |
| C++26 SIMD/contracts/reflection | Not adopted | User selected C++23 for production and experiments | Out of scope; use portable C++23 and compiler intrinsics only if a measured hot path warrants them |
