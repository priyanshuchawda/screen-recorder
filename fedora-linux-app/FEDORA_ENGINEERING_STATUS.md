# Historical Fedora Engineering Status Snapshot

> Archived snapshot from branch `feat/fedora-pipeline-memory-trace` at base
> `8295664`; this is not the current `main` status. It predates the later
> hardware-encode smoke, portal automation and toolbox merges. Use the
> [current Fedora/Windows parity roadmap](../docs/FEDORA_WINDOWS_PARITY_ROADMAP.md)
> as the source of truth for current evidence and next milestones.

Updated: 2026-12-29

Branch: `feat/fedora-pipeline-memory-trace`

Base: `main` at `8295664`

## Current milestone

F0 baseline and setup inventory are complete. F1 opt-in first-buffer memory/caps/allocation instrumentation is implemented and the portable formatter tests pass. A portal-consented app run is now recorded, but it did not use the intended hardware encoder path: the source exported BGRx in `fd` memory (not GstDmaBuf), and the final active encoder was OpenH264 software. The standalone synthetic VA encode passes, so this is an app/portal negotiation problem to diagnose. Per the owner's 2026-12-29 direction, the unusual Fedora SSD sensor values are non-blocking; no thermal mitigation or platform changes are in scope.

## Checkout and setup

- Fedora 45 Workstation, GNOME Wayland target; repository tree was clean before this branch was created.
- Fedora application source is in `fedora-linux-app/`; current app version is 0.1.5 and the existing build directory contains a configured CMake/Ninja tree and executable.
- Core toolchain already installed: GCC 16.2.1, CMake 4.5.1, Ninja 1.13.2, GTK 4.24.2, libadwaita 1.10.0, libportal 0.11.0, PipeWire 1.6.12, GStreamer 1.28.10, GoogleTest 1.17.0, and RPM build tools.
- Intel media driver 26.3.5, libva 2.24.1, VA utilities, GStreamer `va` plugin, `vapostproc`, and `vah264lpenc` are installed. FFmpeg/ffprobe 9.0.3 is already available; no extra system package was installed.
- No system update, driver change, permission change, or power-profile change was made. The current TuneD profile is `coding-ac`; `tuned` and `thermald` are active.

## Windows/Fedora source map

The Fedora application remains a separate native implementation from Windows. Its current high-level ownership is concentrated in `src/main.cpp`:

1. GTK4/libadwaita UI and persisted user preferences.
2. GNOME ScreenCast portal session creation and user-approved source selection.
3. PipeWire capture through the portal-provided remote FD and stream node.
4. GStreamer pipeline assembly, profile selection, encoder fallback, audio/camera branches, bus errors, and EOS/finalization.
5. Diagnostics sidecar and app-local settings/output paths.

Small policy headers under `src/` cover encoder choice, profile selection, capture/recording clock policy, telemetry, fault classification, recovery actions, camera selection and camera preview. Eight unit-test targets were present at baseline; F1 adds a ninth diagnostics formatter target. Packaging is split between user-local install helpers and an RPM recipe. `verify-local.sh` builds/tests, runs a GTK runtime smoke, validates desktop/AppStream metadata and builds an RPM; `verify-intel-va.sh` performs a bounded 60-frame CBR hardware encode.

## Current production video path

The screen source is selected by the portal, then the app launches `pipewiresrc` against the returned remote FD and stream node. The current no-camera hardware candidate is:

`pipewiresrc -> bounded leaky queue -> videorate (drop-only) -> vapostproc -> NV12 VAMemory caps -> selected hardware encoder -> h264parse -> bounded leaky queue -> mp4mux`

Encoder preference is Intel VA low-power H.264, Quick Sync H.264, regular VA-API H.264, then OpenH264 software. The no-camera hardware branch is designed for GPU processing. Camera PiP currently takes a distinct conversion/compositor path. Audio uses PipeWire Pulse sources and GStreamer AAC; local MP4 goes to a `.partial.mp4` and is renamed only after successful EOS handling.

Opt-in trace support now records actual negotiated raw caps and first-buffer `GstMemory` type at available source/VPP/encoder pads, along with allocation query summaries, DMA-BUF counts, DRM format/modifier when represented in caps, plane layout when `GstVideoMeta` exists, and PTS/duration/source buffer offsets when supplied. Installed element pad templates include VAMemory and DMA-BUF cases, but template caps do not prove the active portal stream negotiated or retained DMA-BUF. The bounded synthetic VA encode passed, but the portal application's end-to-end memory path remains unverified.

## Thermal and storage gate

Read-only NVMe SMART and sensor snapshots at 2026-12-29 12:26 IST:

- Composite temperature: 78°C; device warning threshold: 83°C.
- Sensor 1: 96–97°C; Sensor 2: 78°C.
- Critical warning: 0; media/data integrity errors: 0; percentage used: 42%.
- `sensors` also showed CPU package at 80°C during the snapshot.
- `/home` has 147 GiB available on the Samsung NVMe-backed Btrfs filesystem.

These are the values reported by Fedora sensors; the owner reports Windows readings are much lower and directs that these readings not block this engineering work. No thermal mitigation or platform setting was changed. Keep workloads bounded and record actual outcomes.

## Web research checked

- GStreamer upstream identifies 1.28.10 (2026-12-10) as the latest stable 1.28 bug-fix release. Keep the installed version.
- XDG ScreenCast portal requires a session, source selection, user-mediated start, and opening the PipeWire remote; the portal returns stream metadata and a PipeWire FD.
- PipeWire documents DMA-BUF negotiation as modifier-aware allocator negotiation, with SHM fallback, and explicit sync as an optional negotiated metadata path. Extension/capability presence alone does not establish negotiated sync.
- GStreamer documents `vah264lpenc` as a VA-API low-power H.264 encoder, but accepts multiple input-memory forms. Runtime negotiation is still the evidence gate.

## Next work

F1 instrumentation samples each available source/VPP/encoder pad once and records CAPS, allocation, memory type, DMA-BUF counts, DRM format/modifier, plane layout and timestamps without mapping pixels. Three portal-authorized synthetic-window clips have been captured. The observed app path fell back to OpenH264 after PipeWire negotiation errors; the intended VA/VPP path has not passed. Two earlier clips were independently decoded. The user deferred further portal tests until their later manual run, so the recent retry-FD and variable-cadence changes have build-only evidence.

## Evidence limits

The documented `verify-local.sh` gate completed before the latest F2 source changes: app build, 21/21 CTest cases, GTK runtime smoke, desktop/AppStream metadata, and native RPM build. No Fedora system packages were added or upgraded. A tiny synthetic VA hardware encode passed. Three portal-selected test clips finalized; the first two were independently decoded. The latest full diagnostic trace captured source caps as 1920x1080 BGRx, `memory_types=fd`, `dmabuf_memories=0`, and encoder input as system-memory I420. All hardware candidates failed with `stream error: no more input formats`; OpenH264 was selected. The active application path had no VPP stage and was not GPU-resident. Its sidecar counted 1,404 captured and 1,732 encoded frames over 57.73 seconds; software `videorate` can duplicate frames to meet fixed 30 FPS, so that count difference alone does not establish unexplained loss. No queue overrun report appeared. The latest post-change builds passed, but the full test suite was not rerun after F2 edits. PipeWire SPA sync timeline metadata remains unobserved.

## F2 source audit notes and diagnostics

- The current screen source sets `do-timestamp=true`. GStreamer defines this as timestamping outgoing buffers from pipeline running time. Preserve or change it only after observing whether the portal/PipeWire source already supplies capture timestamps and checking A/V alignment.
- The raw screen queue is bounded to three buffers and two seconds, with downstream leaking enabled. GStreamer queues stop at the first configured size boundary, including the default 10 MiB byte limit when `max-size-bytes` is not overridden. At target resolutions, the byte limit may be the active bound before three frames; this must be measured with actual negotiated buffers.
- The encoded H.264 queue is also downstream-leaky. If it ever fills, it can drop encoded access units. Do not treat the existing queue configuration as lossless; F2 should measure queue occupancy/drops and verify resulting timestamps and decode behavior under a controlled slow-writer fault before changing policy.
- The optional audio input queues are downstream-leaky and the post-AAC queue is non-leaky with GStreamer defaults. A/V behavior when either path applies backpressure needs separate counters and known-timing evidence.
- Local `gst-inspect-1.0` confirms PipeWire 1.6.12 `pipewiresrc` exposes `use-bufferpool`, `fd`, `target-object`, and generic `ANY` source caps; this describes available controls/templates only. Its installed strings include DMA-BUF support strings, but no `SyncTimeline` text was found. Neither observation proves how the portal stream negotiates or synchronizes buffers.

The first F2 diagnostics code now names the main video/audio queues and supports throttled saturation reports with their current buffer, byte, and time levels through `SCREEN_RECORDER_TRACE_QUEUES=1`; the portal clip did not trigger an overrun. Startup warnings now capture candidate errors. The latest run shows every hardware candidate failing during PipeWire negotiation with `stream error: no more input formats`, then OpenH264 starting. This points to no common format between the portal stream and the hardware branch; it is not evidence that the Intel encoder itself is broken (the independent VA synthetic gate passes).

Source review found a retry-lifecycle bug: PipeWire 1.6.12's GStreamer core duplicates the caller-provided remote FD with `F_DUPFD_CLOEXEC` before connecting, but the app closed the original remote FD whenever a candidate pipeline was cleaned up. Candidate retries now keep the original remote FD until the final failure or normal session cleanup. The latest trace showed the source's input format as variable cadence (0/1 with max-framerate about 60 FPS), while the successful software branch contains `videorate` and the failing VA branch did not. The hardware branch now places `videorate drop-only=true` before `vapostproc` to let PipeWire negotiate variable capture cadence and apply frame-rate reduction without frame duplication. Stop diagnostics also record the relevant videorate in/out/drop/duplicate counters. These are evidence-based changes, not verified fixes. The owner deferred further interactive portal tests to manual testing later, so the FD lifecycle fix and the new hardware-branch rate stage are build-verified only. Keep the manual test as the next gate and check for VAMemory/DMA-BUF at the VPP and encoder, hardware encoder selection, and output cadence. Do not change queue policy.
