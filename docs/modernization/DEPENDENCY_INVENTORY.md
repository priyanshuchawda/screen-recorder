# Fedora dependency inventory

**Captured:** 2026-12-30
**Repository:** `main` at the modernization audit working tree based on
`75c87fe`
**Target:** Dell Inspiron 15 3520, Intel Core i7-1255U / Iris Xe, Fedora 45,
GNOME Wayland

Versions below come from the current host unless marked as an upstream or
repository candidate. This is a point-in-time inventory, not a promise about
future Fedora updates.

## Direct application and media dependencies

| Component | Installed/runtime evidence | Project use |
| --- | --- | --- |
| GStreamer core/base/good/bad | 1.28.10 (`gstreamer1`, base, good, bad-free) | Capture graph, encoders, muxing, Appsink and devices |
| Gst GTK4 plugin | 0.15.2-RELEASE; local `gtk4paintablesink` advertises `memory:DMABuf` and `DMA_DRM` | Camera preview; current project converts preview to BGRA system memory first |
| PipeWire | 1.6.12 | Portal capture and audio graph |
| WirePlumber | 0.5.19 | Session and device management |
| libportal / libportal-gtk4 | 0.11.0 | XDG ScreenCast portal integration |
| GTK4 / libadwaita | 4.24.2 / 1.10.0 | Native GNOME UI |
| libva / Intel media driver | 2.24.1 / 26.3.5 | Intel VA processing and encoding |
| Intel VPL dispatcher/devel | 2.18.0 | Installed headers and dispatcher; see runtime API distinction below |
| Intel VPL GPU runtime | 26.3.4 | Runtime selected by VPL on this host |
| Intel GmmLib | 22.10.2 | Intel media runtime dependency |
| FFmpeg / development libraries | 9.0.3; Fedora `ffmpeg-devel` is installed | Shared RTMPS worker, packet muxing and diagnostics |
| Opus | 1.6 | Voice archive |
| GoogleTest | 1.17.0 | C++ tests |

`vpl-inspect` and the VPL sample tools were not present initially. The audit
installed Fedora's `libvpl-tools` 1.7.0-1.fc45 (plus its 68 KiB support
library): 1 MiB downloaded, about 4 MiB installed. It reports one Intel
integrated `mfx-gen` hardware implementation, DeviceID `46a8`, VAAPI
acceleration, and **runtime API 2.17**. The installed dispatcher package
version 2.18.0 must not be confused with the API version implemented by that
hardware runtime.

## Graphics and toolchain

| Component | Installed/effective version |
| --- | --- |
| Mesa DRI, EGL, GBM, Vulkan drivers | 26.3.3 |
| libdrm | 2.4.134 |
| Vulkan loader / tools | 1.4.363 |
| GCC | 16.2.1 |
| Clang | 23.1.8 |
| CMake selected by this shell | 4.5.1 at `/home/priyanshuchawda/.local/opt/cmake/4.5.1/bin/cmake`; upstream 4.5.2 installed alongside at `/home/priyanshuchawda/.local/opt/cmake/4.5.2/bin/cmake` |
| Fedora CMake RPM | 4.3.0-7.fc45; not the selected shell binary |
| Ninja | 1.13.2 |

Both the top-level and Fedora application CMake files require **C++23**.
That is the project standard for production and experiments. C++26 modes and
compiler-preview features are out of scope unless the user explicitly changes
this decision.

Upstream CMake 4.5.2 was downloaded from the official CMake release endpoint,
checked against its published SHA-256 file, and installed side-by-side in the
user-local tool directory. The `cmake` command selected by the existing shell
PATH remains 4.5.1; the absolute 4.5.2 executable was used for a clean build
and test run. Fedora's system CMake RPM was left unchanged.

## Repository update state

`dnf repoquery --upgrades` returned no available package updates using the
configured Fedora repositories and metadata on this capture date. Notable
installed versions already match the user-supplied report for libvpl 2.18.0
and Mesa 26.3.3. FFmpeg is still Fedora 9.0.3; upstream 9.1 exists, but DNF
did not offer it. Do not replace distribution FFmpeg with an unmanaged system
build; evaluate 9.1 in an isolated prefix/container or wait for Fedora's
packaged update.

## Reproducible commands

```sh
git rev-parse HEAD
rpm -q pipewire wireplumber gstreamer1 gstreamer1-plugins-base \
  gstreamer1-plugins-good gstreamer1-plugins-bad-free libva \
  intel-media-driver intel-vpl-gpu-rt libvpl libvpl-devel \
  ffmpeg ffmpeg-devel gtk4 libadwaita libportal opus mesa-dri-drivers \
  mesa-vulkan-drivers gcc clang ninja-build
gst-inspect-1.0 --version
ffmpeg -version
vpl-inspect -b
dnf repoquery --upgrades
```
