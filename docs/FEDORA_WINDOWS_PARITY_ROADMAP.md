# Fedora Windows Parity and Linux Performance Roadmap

Updated: 2026-12-29
Baseline: `main` at `f023382`
Scope: Fedora GNOME Wayland recording app in `fedora-linux-app/` compared with
the Windows app and its checked-in implementation/docs.

## Goal

Bring Fedora to the Windows app's dependable local-recording experience, then
use Linux-native capture and media APIs to improve efficiency where measured.
“Parity” means the same user-visible job and trustworthy output, not copying
Direct3D or Media Foundation APIs into Linux. Fedora already offers portal-based
monitor/window selection and Linux-specific preview/portal behavior; keep those
strengths.

Keep the default recording path simple and hardware-first. Prove timing,
buffer ownership, memory type, queue bounds, finalization and actual resource
use before adding another backend or changing a default. The Windows source and
root README remain the baseline for existing behavior; the README's
cloud/transcription work is still a prototype roadmap, not a stable feature
parity requirement.

## Current evidence

- The recorder runs on Fedora 45 GNOME Wayland with active PipeWire and
  WirePlumber. The ScreenCast portal reports v5 and GlobalShortcuts v2.
- A real portal-mediated full-display recording finalized as an H.264 MP4.
  The latest smoke used Intel VA low-power H.264 at 640×360/15 FPS with the
  Battery Saver profile; the diagnostics sidecar reported zero GStreamer QoS
  drops. That short clip does not establish sustained performance.
- The latest capture had camera PiP and system audio enabled. It is not a clean
  no-camera baseline and does not prove the exact CPU/GPU memory route.
- An opt-in trace run on an 848×480/30 AC profile with camera and audio off
  observed portal source BGRA in `fd` memory with no `GstDmaBuf` memories,
  then NV12 `VAMemory` at both VPP output and hardware encoder input. The
  selected encoder was Intel VA low-power H.264. This proves VA-backed memory
  from VPP output to encoder input; it does not prove zero-copy import from
  PipeWire or tell whether the portal `fd` buffer was mapped/copied.
- `fedora-recorder-doctor.sh` and `fedora-recording-smoke.sh` provide repeatable
  inventory and end-to-end checks. `verify-local.sh` passed 28/28 tests, GTK
  smoke, metadata checks and an RPM build after the latest application change.
- The Windows README reports 360p/480p/720p/1080p profiles, 30/60 FPS, WASAPI
  mic/loopback mixing, pause/resume, mute, camera overlay, low-disk handling
  and detailed session diagnostics. Its five-minute 1080p60 test averaged
  about 39.5 encoded FPS, so sustained 60 FPS is not a proven Windows target.

## Feature parity snapshot

| Area | Windows baseline | Fedora status | Work to close the gap |
| --- | --- | --- | --- |
| Screen source | Primary monitor | Portal-selected monitor or window | Keep portal control; test multi-monitor and restore behavior. |
| H.264 / MP4 | Media Foundation, hardware-first, software fallback | GstVA VA low-power / Quick Sync / VA-API, OpenH264 fallback | Trace actual negotiated buffers and validate each fallback. |
| Resolutions | 360p, 480p, 720p, 1080p | 640×360 Battery Saver, 848×480 efficiency, 1920×1080 high quality | Add selectable 360/480/720/1080 profiles with explicit labels and tested rates. |
| Frame rate | 30/60 FPS | 30/60 FPS; battery policy clamps efficiency mode to 15 FPS | Show effective profile and prove cadence/duplicates/drops per mode. |
| Audio | WASAPI mic + loopback, timestamp-aligned mix, gain/limiting | PipeWire system audio + optional mic, AAC; different processing | Verify sync, track contents, mute semantics and speech quality; document intentional Linux differences. |
| Pause / resume / mute | Implemented | UI actions exist | Test short repeated pauses, stop while paused, and audio continuity in saved files. |
| Camera | Optional webcam overlay, high-quality profile | Optional PiP plus independent preview | Test on/off combinations and quantify its extra CPU/GPU work. |
| Disk / recovery | Low-space stop; partials stay unverified, no rename-only recovery | Low-space stop; partials are kept by default and deletion is confirmed | Safety parity is in place; media repair/validation remains future work. |
| Diagnostics | Per-session counters, progress and encoder-stall monitoring | Sidecar counters/profile/encoder plus opt-in pipeline and queue traces | Add a structured summary for memory path, stalls, timing and fault stage. |
| Global stop key | No comparable stable feature documented | Helper can activate Stop through AT-SPI; app has no portal shortcut | Add user-bound XDG GlobalShortcuts stop action as a Linux-native improvement. |
| Streaming / AI | In-progress Windows prototype docs, not stable production parity | Not implemented | Defer until local recording correctness and performance gates pass. |

## Milestones

### F0 — Baseline and repeatable checks: complete

- Keep `scripts/fedora-recorder-doctor.sh` as the read-only environment report.
- Keep `scripts/fedora-recording-smoke.sh` as the short portal-to-finalized-MP4
  integration check.
- Run `fedora-linux-app/verify-local.sh` for application changes and run a
  real capture smoke for portal/pipeline changes.
- Keep the synthetic moving GTK window and recorded clips as test fixtures;
  clips contain the full selected display and remain in the user's output
  folder for inspection.

### F1 — Recovery correctness and lifecycle parity: partial recovery safety complete

1. Remove rename-only promotion of orphan `.partial.mp4` files. A partial MP4
   may lack its final index/metadata even when it is nonempty.
2. Match the Windows safety behavior: detect and report an orphan, keep it
   untouched by default, and only offer deletion after explicit confirmation.
3. If recovery is later added, inspect/decode the media and write a separate
   recovered output; never replace the original until validation succeeds.
4. Add tests for partial preservation, finalized-file collision, diagnostic
   sidecar handling, deletion confirmation and finalization success/failure.
5. Exercise Pause → Resume → Stop, repeated short pauses, Stop while paused,
   disk-low stop and portal cancellation through the live UI smoke suite.

**Gate:** no unfinalized file is labeled as a successful MP4; every normal stop
produces a finalized/decodeable file; all failure outcomes preserve evidence.

**Evidence (2026-12-29):** the Fedora UI now keeps interrupted files by default,
explains that they may not play, and requires a second destructive confirmation
before deleting a selected partial and its diagnostics. It rejects symlinks and
does not touch finalized MP4s. Five recovery tests pass; the live GTK review,
Keep, and two-step Delete paths were exercised against a synthetic dummy file.
Media validation/repair is still not implemented, so Keep remains the default.
Pause/resume, disk-low, portal cancellation and finalization lifecycle cases
remain open; only the partial-file safety portion of F1 is complete.

### F2 — Prove and optimize the capture-to-encoder path: in progress

1. Run a no-camera, no-microphone full-display baseline with
   `SCREEN_RECORDER_TRACE_MEMORY=1`; repeat with camera PiP enabled.
2. Record actual caps, allocation query, `GstMemory` types, DMA-BUF counts,
   DRM FourCC/modifier, plane layout and timestamps at PipeWire source, VPP
   input/output and encoder input.
3. Confirm the chosen encoder and video-engine activity with sidecar output and
   `intel_gpu_top`; inspect PipeWire scheduling/errors with `pw-top`.
4. If the source delivers SHM/system memory, measure conversion/copy costs and
   test explicit GstVA import only where supported. Do not infer zero-copy from
   VAMemory pad templates or a hardware encoder name.
5. Keep bounded queues and preserve frame freshness. Change queue sizes or
   leaky behavior only after a controlled slow-encoder/writer test and output
   decode/timestamp checks.

**Gate:** a short plus sustained representative capture reports the actual
buffer route, hardware encoder, effective FPS, queue/QoS counts, valid MP4 and
independently decoded video. Compare enabled/disabled trace overhead.

**First trace (2026-12-29):** portal source CAPS were BGRA 1920×1080 at a
variable maximum cadence; source `GstMemory` was `fd`, not `GstDmaBuf`, with no
DRM modifier reported. `vapostproc` output and encoder input both negotiated
NV12 `memory:VAMemory` at 848×480/30. The encoder emitted H.264 and sidecar
selected Intel VA low-power hardware encoding. The allocation query reported
no explicit pool or allocator parameters at the sampled pads. A static desktop
run produced 56 source buffers, 53 encoded frames over 9.07 seconds, and zero
QoS drops; without a moving fixture this is not evidence of a 30-FPS workload
or of lost frames. Next, use a controlled moving window to check cadence, then
profile CPU/GPU and inspect the source `fd` type/import behavior.

**Moving fixture (2026-12-29):** added `scripts/fedora-motion-fixture.py` so a
repeatable 60 Hz changing window can be paired with portal captures. Its
90-second callback run reported 5,221 updates (58.01 Hz observed, 17.33 ms
95th-percentile callback interval). The paired recorder attempt did not start:
GNOME returned `Session creation inhibited`, so that run produced no pipeline
or FPS evidence. A separate Brave-owned portal session was present; its portal
type was not identified and it was left untouched. Retry the recorder pairing
when the desktop portal accepts a new ScreenCast session.

### F3 — Recording profile parity

1. Add user-selectable 360p, 480p, 720p and 1080p profiles alongside 30/60
   FPS, while retaining Battery Saver as an explicit choice.
2. Keep the selected quality visible. Show when battery policy clamps the
   effective mode; never silently change an explicit high-quality selection.
3. Unit-test dimensions, bitrate and cadence policy, including AC, battery,
   High Quality and Battery Saver combinations.
4. Run short real clips for each supported mode. Verify dimensions, average
   frame rate, frame count, bitrate, decode, file size and selected encoder.

**Gate:** each setting produces the documented stream; no preset claims 60 FPS
unless the recorded clip actually sustains it on this workload.

### F4 — Audio, camera and interaction parity

1. Test system audio and microphone independently and together; inspect the
   MP4 stream layout and use a known-timing signal to measure A/V skew.
2. Verify mute inserts silence while timestamps continue and test pause/resume
   without audio gaps or timestamp jumps.
3. Compare Fedora's expander/noise-gate behavior with the Windows gain/soft
   limiter behavior using level/clip measurements. Adopt only a measured,
   controllable improvement; do not copy Windows audio processing blindly.
4. Test camera disabled/enabled, preview enabled/closed and PiP in the same
   controlled desktop fixture. Keep camera work bounded and separate from the
   no-camera video path.

**Gate:** each source combination produces the expected streams, stable timing,
no unbounded queues and clearly reported source errors.

### F5 — Crash durability and diagnostics

1. Add process-crash probes at startup, first encoded frame, active recording,
   stop and finalization. Retain `.partial.mp4` on interrupted runs.
2. Check playback/index integrity with `ffprobe` and a full decode. Keep
   file-system state separate from media validity.
3. Extend diagnostics with stage-specific start/stop times, actual source and
   encoder memory, queue levels, encoder output stalls, audio buffers, QoS,
   disk stop reason and finalization result.
4. Add a portal-authorized global stop shortcut only after the normal Stop
   lifecycle is idempotent. Let GNOME bind the shortcut; do not grab keyboard
   devices directly.

**Gate:** recoverable failures are explicit, partials are preserved, stop is
idempotent, and user-configured shortcut activation uses the same finalization
path as the UI button.

### F6 — Advanced codecs and Linux-specific extensions

- Add HEVC Main/Main10 only after H.264 parity and end-to-end mux/decode tests;
  VA low-power entrypoints exist on this Intel driver but do not prove app
  support or quality.
- Evaluate native libva/oneVPL only against the same capture buffers and
  measured GstVA results. Keep the current path until there is a repeatable
  benefit or missing required control.
- Keep Vulkan to a demonstrated interop/composition need. The selected Intel
  device has no Vulkan Video encode support; do not make it a roadmap gate.

### F7 — Cloud, hybrid and transcription: separate product work

The Windows YouTube/ASR plan still has unverified production packet fanout,
OAuth, live publishing and caption timing. Do not call it parity or port it as
one large milestone. First prove local H.264/AAC packets, bounded fanout and
timestamps on Windows; then design Linux sinks independently. Any real YouTube
test requires an authorized private/unlisted account path. Timed captions need
measured word/segment alignment, not synthetic evenly spaced timestamps.

## Performance and quality comparison rules

- Use the same animated test fixture, display resolution, chosen profile,
  interval, audio/camera settings and encode quality on both OSes.
- Compare per-process CPU time/percent, peak RSS, actual FPS, encoded frames,
  queue/QoS drops, GPU Video/VideoEnhance/Render engine samples, output bitrate
  and file size. Keep power/battery observations separate from energy claims.
- Use `pw-top -b -n N` for PipeWire graph counters and
  `sudo -n intel_gpu_top -J -o - -s 500 -n N` for short GPU samples where
  perf-event access requires elevation. Do not install persistent capabilities
  or change perf sysctls just to simplify an experiment.
- Decode every comparison output and record exact source commit, settings,
  package/driver versions and test duration. Use repeated runs before ranking
  optimizations; a single short clip is a functionality check only.
- The owner explicitly said not to block work on temperature readings for this
  project. Temperature is not a roadmap gate here; no fan, power-limit or
  thermal-protection changes are part of performance tuning.

## Architecture references

- [XDG ScreenCast portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html)
- [XDG GlobalShortcuts portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GlobalShortcuts.html)
- [PipeWire DMA-BUF sharing and modifier negotiation](https://docs.pipewire.org/devel/page_dma_buf.html)
- [GStreamer VA library and memory behavior](https://gstreamer.freedesktop.org/documentation/valib/index.html)
- [FreeFall Linux client reference](https://github.com/walidboulanouar/freefall/tree/main/clients)
- The actual Windows source modules (`src/capture`, `src/encoder`, `src/audio`,
  `src/controller`, `src/storage`) and project root `README.md` are the product
  baseline. Windows platform APIs remain Windows-only.
