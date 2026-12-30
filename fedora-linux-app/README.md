# Fedora Screen Recorder

A native C++23 Fedora GNOME/Wayland application. It uses the desktop portal to let the user select a screen or a window, receives the permitted video through PipeWire, and writes H.265/AAC MP4s by default with GStreamer. H.264 remains the startup compatibility fallback. There is no scripting runtime in the recording path.

## Native stack

- C++23 + CMake/Ninja
- GTK4/libadwaita UI and `xdg-desktop-portal`/libportal source selection
- Portal-authorized PipeWire capture and GStreamer muxing, with negotiated
  memory-path tracing (the current portal source is not proven zero-copy)
- Intel Iris Xe `vah265lpenc` low-power H.265 first; VA low-power H.264, Quick Sync H.264, VA H.264, then OpenH264 compatibility fallbacks
- H.265 cloud output uses GStreamer `eflvmux` Enhanced RTMP V2 with `rtmp2sink`; H.264 uses the portable FFmpeg FLV sink
- V4L2 camera and PipeWire Pulse monitor audio, both opt-in

## Power and quality policy

The Fedora version intentionally mirrors the Windows project’s laptop policy.

| Mode | Resolution | FPS | H.265 target bitrate | Power behavior |
|---|---:|---:|---:|---|
| Efficiency on AC | 848×480 | 30 / 60 | 4 / 6 Mbps | Default; hardware-first |
| Efficiency on battery | 848×480 | 15 | 1.5 Mbps | Automatically clamped |
| Battery Saver | 640×360 | 15 | 1 Mbps | Explicit low-cost mode; HQ takes precedence |
| High quality | 1920×1080 | 30 / 60 | 8 / 10 Mbps | Explicit opt-in; unchanged on battery |

The camera PiP is off by default. The app discovers V4L2 camera paths and persists the selected device. When enabled it uses a bounded two-frame path at 320×180/10 FPS in efficiency mode, 160×90/5 FPS in Battery Saver, or a 1280×720/30 FPS HQ profile. Supported VA encoders use GPU-side camera composition by default with a software fallback. The Camera settings include **Show right hand on right**, which horizontally flips the camera image in both preview and recorded PiP; VA recording uses `vapostproc`'s GPU video-direction transform. **Live camera preview** is separate from PiP and is enabled by default when a camera is available: it opens a movable GTK window at launch and stays visible while recording. When PiP is enabled, the recording pipeline tees one camera capture to the MP4 compositor and the preview, so it never competes for the camera device. The preview always targets 1280×720 at 30 FPS, independent of the active power profile; Battery Saver still applies to recording, encoding, and the recorded camera PiP. Its one-buffer leaky queues always favor the newest frame. Closing the window turns the preview off persistently. QoS messages remain diagnostic only because the common camera converter can post events caused by either branch.

Recording settings also include **Voice archive (audio only)**. This mode does not request a ScreenCast portal session or build a video/camera pipeline. It writes the selected microphone and/or desktop monitor source to a 48 kHz Opus voice track in Matroska (`.mka`) at 64 kbps. Microphone-only archives use mono; adding desktop audio uses stereo. Input and encoded-packet queues are bounded. Pause, mute, stop, disk-space checks, diagnostics, and unfinished-file review use the shared recorder lifecycle. The first version uses a light microphone expander and soft-knee compressor; noise suppression and preserving a separate raw microphone track remain future audio-quality work.

When camera PiP is enabled with a VA low-power or standard VA encoder, the app
uses VA post-processing and `vacompositor` for GPU-side scaling, color
conversion, and composition. If setup or an early VA-composition error occurs
before the first encoded frame, it retries with the software compositor. Set
`SCREEN_RECORDER_DISABLE_VA_CAMERA_COMPOSITOR=1` to force software composition
for comparison or troubleshooting. A live camera recording on this laptop
confirmed VA memory at the camera post-process output, compositor output, and
encoder input; the MP4 decoded fully and visibly contained the webcam inset.
The camera source boundary itself is not proven zero-copy.

The preview is an independent movable and resizable window with a compact 304×192 default and explicit minimize, maximize/restore, and close controls. It fills its user-selected shape rather than showing letterbox bands. It also watches its own GStreamer errors: if a V4L2 device is disconnected or the preview ends, the app closes the preview cleanly and tells you how to reopen it after reconnecting the device.

UPower is checked every ten seconds during a recording. A transition to battery immediately lowers the mutable encoder bitrate in efficiency mode; the next recording also receives the full 15 FPS battery profile. The active stream is not renegotiated in place, avoiding MP4 timestamp/resolution discontinuities.

## Install and run

### Install from a release RPM (recommended)

Download the RPM matching your Fedora machine architecture from the repository
release, then install it with DNF. DNF resolves the supported runtime
dependencies automatically and registers the app, launcher, and scalable icon
system-wide:

```bash
cd ~/Downloads
sudo dnf install ./fedora-screen-recorder-*.rpm
```

After installation, press the Super key, search for **Fedora Screen Recorder**,
and open it. While it is running, right-click its taskbar icon and choose **Pin
to Dash** to keep it on the taskbar. The installed desktop ID can also be
launched from a terminal:

```bash
gtk-launch io.github.screenrecorder.Fedora
```

If the RPM was built from this checkout, the helper finds it automatically; a
downloaded RPM can be passed explicitly:

```bash
cd fedora-linux-app
./install-rpm.sh
./install-rpm.sh ~/Downloads/fedora-screen-recorder-*.rpm
```

### Install from source for the current user

This development route needs the build dependencies listed below, but does not
need root access. It installs the same app-grid launcher and icon to
`~/.local/share`:

```bash
cd fedora-linux-app
./install.sh
gtk-launch io.github.screenrecorder.Fedora
```

Or build and run it directly during development:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
./build/fedora-screen-recorder
```

The launcher is also installed as **Fedora Screen Recorder** in the GNOME app grid.

### Build a native RPM

The repository includes a reproducible Fedora RPM recipe. On a Fedora build
machine with the dependencies below, run:

```bash
cd fedora-linux-app
sudo dnf install rpm-build
./packaging/build-rpm.sh
sudo dnf install packaging/rpmbuild/RPMS/$(uname -m)/fedora-screen-recorder-*.rpm
```

This packages the executable, GNOME desktop entry, AppStream metadata, and
scalable icon. Install the resulting RPM with `./install-rpm.sh` or `sudo dnf
install ./…rpm`. The generated RPMs are intentionally ignored by Git.

## Fedora dependencies

The app checks these at recording time and gives a precise error if one is unavailable:

```bash
sudo dnf install gcc-c++ cmake ninja-build pkgconf-pkg-config \
  gtk4-devel libadwaita-devel libportal-devel libportal-gtk4-devel \
  gstreamer1-devel gstreamer1-plugins-base-devel pipewire-devel \
  gstreamer1-plugins-good gstreamer1-plugin-gtk4 gstreamer1-plugins-bad-free \
  gstreamer1-plugin-openh264 gstreamer1-plugin-libav pipewire libva-utils \
  xdg-desktop-portal xdg-desktop-portal-gnome
```

For this Intel Iris Xe laptop, the RPM Fusion packages `intel-media-driver` and `gstreamer1-plugins-bad-freeworld` enable the verified H.264 VA low-power encoder. The app refreshes the GStreamer registry at launch, then selects it automatically and falls back safely if unavailable.

Available encoders are tried in a hardware-first order (VA low-power, Quick Sync, then VA-API). Hardware encoders explicitly request CBR, a profile bitrate and a two-second maximum keyframe interval; the OpenH264 fallback explicitly requests bitrate mode. If one fails while the pipeline starts or before its first encoded frame, the app keeps the existing portal session and retries the next candidate, ending with OpenH264 rather than losing the recording attempt. Once a frame is encoded, the partial-file safety model takes precedence and the recording is preserved rather than replaced.

## Behavior and safeguards

- The main window is intentionally a compact recording dashboard. **Recording settings** opens native GNOME preference pages for screen capture, audio, video and power, camera, and storage, so configuration does not obscure recording controls.
- Screen/window selection is always mediated by GNOME. **Remember screen/window selection** is opt-in; when GNOME grants persistence, the app securely stores the portal restore token under the user's state directory so later recordings can reuse that approved source without reopening the picker. The token is stored with owner-only permissions. Turn the option off or choose **Forget** to make the app ask again; revoke the desktop permission in GNOME Settings to remove the portal grant itself.
- The red recording file is written as `*.partial.mp4` and renamed to `.mp4` only after GStreamer sends EOS and the MP4 is finalized.
- System-audio capture uses the PipeWire Pulse monitor (`@DEFAULT_MONITOR@`), not the microphone source.
- The microphone track is optional and passes through a light expander/noise gate before mixing.
- Pause/resume uses a monotonic clock with sub-second accounting, so repeated short pauses do not inflate the displayed recording duration.
- Every recording has a neighboring `.diagnostics.txt` file with selected encoder, power state, profile, audio/camera choices, completion status, PipeWire captured-frame count, encoded-frame count, audio-buffer count, and GStreamer QoS drops.
- The diagnostics sidecar records each active GStreamer queue's configured
  buffer, byte, and time limits at startup, then records final levels and
  overrun totals when queue tracing is enabled. The bounded H.264 packet queue
  blocks instead of dropping compressed access units; backpressure reaches the
  upstream raw-frame queue, where leaky behavior preserves fresh video safely.
  A synthetic delayed-mux test confirms the queue stays bounded and the
  finalized MP4 decodes every access unit that reached the H.264 queue.
- The app checks free storage every 10 seconds and safely stops below 500 MB.
- Recording options and the selected output folder persist in `~/.config/fedora-screen-recorder/settings.ini`.
- The GTK title bar is draggable and includes explicit minimize, maximize/restore, and close controls.
- Existing `.partial.mp4` files are detected at startup and kept unchanged by default. Review offers a second explicit confirmation before deleting selected partial files and their diagnostics. Fedora never promotes an unfinished MP4 by renaming it; the file may still be unplayable until media validation/repair is implemented.
- PipeWire, camera, audio, encoder, and output failures are classified in the UI and recorded as a `FAULT` block in diagnostics. The app never reopens a portal or device automatically; the user explicitly selects **Record** to retry.
- The default destination is `~/Videos/Screen Recordings`.

### Full-display automation

On a running GNOME Wayland session, the repository helper can start and stop a
full-display recording from the terminal. It uses Dogtail/AT-SPI accessibility
actions to activate the recorder and GNOME's ScreenCast dialog; the portal
still displays its consent dialog and remains in control of screen permission.
Install `python3-dogtail` if Dogtail is unavailable, then run:

```bash
../scripts/fedora-display-record.py start
../scripts/fedora-display-record.py stop
```

`start` selects **Built-in display** and activates **Share**. Run `stop` in a
later command after the desired capture interval; it waits for MP4 finalization.

For a repeatable end-to-end check, use the smoke wrapper. It starts the same
portal-mediated display capture, records for the requested number of seconds,
stops cleanly, and verifies the finalized H.264 MP4 with `ffprobe`:

```bash
../scripts/fedora-recording-smoke.sh 5
```

To inspect the current desktop/media stack without recording or changing
settings, run:

```bash
../scripts/fedora-recorder-doctor.sh
```

The doctor reports portal interface versions, PipeWire services/nodes, Intel
VA-API profiles, available GStreamer elements, and local tracing tools.
See the repository's [Fedora automation and capture lab](../docs/FEDORA_AUTOMATION_LAB.md)
for live GPU/PipeWire probes and FreeFall-inspired follow-up ideas.

## Validation

```bash
./verify-local.sh
```

This is the required local gate before merging Fedora app changes: it builds the
app, runs every GoogleTest, verifies the GTK4 preview sink and desktop metadata,
checks the RPM helper syntax, and produces a native RPM. The repository-owned
Fedora and Windows GitHub Actions workflows are intentionally disabled; checks
are performed on the Fedora development laptop instead.

When the optional `ffmpeg-devel` package is installed, CMake also builds and
runs the existing cross-platform FFmpeg FLV/RTMPS sink tests on Fedora. The
recorder itself does not require FFmpeg development headers unless that
experimental sink is integrated into the product.

After a window-shell change, also run this graphical-session smoke test. It
starts the real application for four seconds with preview disabled, and fails
if GTK rejects the window configuration:

```bash
./verify-ui-runtime.sh
```

For an opt-in first-buffer trace of the live video pipeline, launch the local
build with:

```bash
SCREEN_RECORDER_TRACE_MEMORY=1 ./build/fedora-screen-recorder
```

After you approve a screen/window in the GNOME portal, the app logs up to one
CAPS, allocation-query, and buffer-memory observation for each available
capture, VA post-process, and encoder pad. It also appends these observations
to `<recording>.partial.mp4.diagnostics.txt`, so desktop automation that
discards application stderr still retains the trace. The trace reports actual
allocator names, DMA-BUF counts, DRM format/modifier when present in negotiated
caps, plane offsets/strides when `GstVideoMeta` is attached, and PTS/duration.
It never maps raw pixels. PipeWire SPA timeline-sync negotiation is not
inspected by this GStreamer-pad trace.

For no-camera hardware recordings, capture requests the modifier-aware
`video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=AR24:0x0100000000000002`
path from PipeWire. If parsing, startup, or capture/VPP setup fails before the
first encoded frame, the app retries with ordinary PipeWire caps and the same
encoder. Set `SCREEN_RECORDER_DISABLE_PIPEWIRE_DMABUF=1` to force ordinary
negotiation for troubleshooting or comparison. Pair a run with the memory trace
and inspect source, VPP input, VPP output, and encoder input:

```bash
SCREEN_RECORDER_TRACE_MEMORY=1 ./build/fedora-screen-recorder
```

An encoder error does not trigger the capture-caps retry. The diagnostics
sidecar records whether DMA-BUF was attempted, whether normal negotiation was
used as fallback, and any sanitized fallback detail. On this Intel Iris Xe,
the live trace showed `GstDmaBuf` memory at both PipeWire source and VA VPP
input, followed by NV12 `VAMemory` at VPP output and encoder input. That
confirms DMA-BUF reaches VA processing and VA-backed surfaces reach the encoder;
it does not prove the driver performs no internal copy or that explicit
synchronization is active.

A five-minute moving 1920×1080/60 H.264 capture produced 17,745 frames at 60
FPS and decoded fully. Across 300 one-second process samples, CPU averaged
4.81% (maximum 23%); RSS grew by about 1.25 MiB. Across 1,200 quarter-second
Intel GPU samples, Video averaged 8.77% (maximum 42.8%) and VideoEnhance
averaged 1.01% (maximum 5.43%). These are observations from one laptop/run,
including setup/idle samples, not a Windows comparison or a general guarantee.
Raw and encoded queue saturation counters were nonzero; the raw queue is
intentionally leaky to preserve freshness, while the encoded queue applies
blocking backpressure. The complete output decode showed no encoded corruption.

The no-camera hardware pipeline uses `videorate` with its default
`drop-only=false`: it drops excess capture frames and repeats the latest frame
when PipeWire is idle, so the MP4 follows the selected 30/60 FPS profile. This
matches the Windows fixed frame pacer and was validated with static-display
portal recordings. The camera pipeline retains its own cadence policy.

For opt-in queue saturation observations, launch with:

```bash
SCREEN_RECORDER_TRACE_QUEUES=1 ./build/fedora-screen-recorder
```

When a named recording queue reports overrun, the app logs its saturation-event
count and current buffer, byte, and time levels. Reports are throttled to at
most one per second per queue. This measures backpressure signals; it does not
claim an exact count of dropped video frames.

For this Intel Iris Xe Fedora laptop, run the optional hardware-path gate after
the portable check:

```bash
./verify-intel-va.sh
```

It uses the app's private refreshed GStreamer registry, records a two-second
VA low-power H.264 CBR clip with a two-second GOP, and verifies its codec,
848×480 dimensions, 30 FPS, and decoded frames with `ffprobe`. The compositor
case uses a synthetic 30 FPS screen and 10 FPS inset and fully decodes its
output. It is
intentionally Intel-specific and is not required on
systems that use the OpenH264 fallback.
