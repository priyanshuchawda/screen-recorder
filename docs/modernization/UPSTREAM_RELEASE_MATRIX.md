# Upstream release matrix

**Reviewed:** 2026-12-30

| Area | Host/repo version | Upstream/Fedora check | Decision |
| --- | --- | --- | --- |
| GStreamer | 1.28.10 | Official release page lists 1.28.10 as current stable and 1.29.2 as development | Keep stable 1.28.10; do not move production to unstable 1.29 |
| PipeWire / WirePlumber | 1.6.12 / 0.5.19 | Fedora host packages; no DNF upgrades found | Keep |
| libva / iHD | 2.24.1 / 26.3.5 | Fedora host packages; local capture and encode paths already use them | Keep; verify every profile at runtime |
| Mesa | 26.3.3 | Already installed; no DNF upgrade found | Keep |
| Intel VPL dispatcher | 2.18.0 | Installed from Fedora; hardware runtime reports API 2.17 | Keep; API 2.18 feature claims need a runtime implementing API 2.18 |
| Intel VPL GPU runtime | 26.3.4 | `vpl-inspect` selects `mfx-gen`, API 2.17, VAAPI | Keep; query exact capability and execute before adoption |
| FFmpeg | 9.0.3 | Official upstream lists 9.1 Gauss (2026-11-20); DNF has no update | Keep Fedora package for production; isolated 9.1 comparison only |
| GTK4 / libadwaita | 4.24.2 / 1.10.0 | Fedora stable packages; sink caps confirm the relevant local GTK path | Keep |
| gst-plugin-gtk4 | 0.15.2-RELEASE | Local build advertises direct DMABuf caps; plugin documentation says this depends on its `dmabuf` build feature and GTK >=4.14 | Keep; local caps show feature enabled, test actual preview path |
| Opus | 1.6 | Fedora package installed; user report notes 1.6.1 as upstream candidate | Keep current package; recheck Fedora package updates and compare voice quality |
| GCC / Clang | 16.2.1 / 23.1.8 | Both installed and build the C++23 project | Keep; correctness builds first, performance claims require real workload profiles |
| CMake | selected 4.5.1; Fedora RPM 4.3.0; side-by-side user-local 4.5.2 | Official CMake download lists 4.5.2 stable; upstream archive SHA-256 verified | 4.5.2 clean GCC Release build and 105/105 tests passed; shell PATH still selects 4.5.1, RPM CMake left unchanged |
| CMake SBOM support | not used | CMake 4.5 adds `install(SBOM)` / `export(SBOM)` using SPDX 3 JSON-LD | Evaluate packaging metadata; current application has no installed export set, so this is not turnkey |
| Vulkan | Mesa Vulkan 26.3.3, loader/tools 1.4.363 | Device lists external-memory fd/DMABuf, DRM modifier, external semaphore fd, sync2, timeline semaphore; no `VK_KHR_video_*` extension found | Interop/compute experiments only; no Vulkan Video encoder path |

The exact live release references checked for this matrix are linked below.
The local RPM query is authoritative for installed versions; upstream release
pages do not indicate what Fedora has packaged.

- [GStreamer releases](https://gstreamer.freedesktop.org/releases/)
- [FFmpeg downloads/releases](https://ffmpeg.org/download.html)
- [Intel libvpl releases](https://github.com/intel/libvpl/releases)
- [GTK4 paintable sink](https://gstreamer.freedesktop.org/documentation/gtk4/)
- [CMake 4.5 release notes](https://cmake.org/cmake/help/latest/release/4.5.html)
- [CMake downloads](https://cmake.org/download/)
- [PipeWire DMA-BUF and explicit sync](https://docs.pipewire.org/devel/page_dma_buf.html)
