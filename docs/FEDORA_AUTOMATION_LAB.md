# Fedora automation and capture lab

This is the repeatable local workflow for exercising the recorder on the real
GNOME Wayland desktop. These scripts use the existing user session and portal;
they do not disable Wayland protections or change system configuration.

## Routine checks

```bash
scripts/fedora-recorder-doctor.sh
scripts/fedora-recording-smoke.sh 5
```

The doctor is read-only. It inventories the session, portal interfaces,
PipeWire services and nodes, Intel VA-API profiles, GStreamer version, and the
capture, VA-processing, composition, encoder, and optional DMA-BUF helper
elements.
The smoke test invokes the portal-mediated full-display helper, records for the
requested interval, waits for MP4 finalization, then verifies H.264 video and
dimensions with `ffprobe`. It leaves the clip and diagnostics in the recorder's
configured output folder.

For manual timing or interactive tests, use the two commands separately:

```bash
scripts/fedora-display-record.py start
scripts/fedora-display-record.py stop
```

GNOME's screen-sharing dialog remains visible and controls the authorized
source. The helper chooses the built-in display and activates Share through
AT-SPI. Dogtail and PyGObject must be available to `/usr/bin/python3`.

For a controlled moving workload, start the GTK fixture in another terminal
before starting the recorder:

```bash
scripts/fedora-motion-fixture.py --duration 45 --rate 60 \
  --metrics /tmp/fedora-motion-fixture.json
scripts/fedora-display-record.py start
# Wait for the fixture to finish, then:
scripts/fedora-display-record.py stop
```

The fixture draws large moving bands and reports its GLib update callback rate
and 95th percentile callback interval. Those numbers describe the fixture
window only; they do not prove recorded FPS or distinct encoded frames. Check
the MP4 with `ffprobe` and compare it with the app's captured/encoded counters.

## Useful Linux probes

Run these alongside a recording to inspect live load:

```bash
pw-top -b -n 8
sudo -n intel_gpu_top -J -o - -s 500 -n 12
```

`pw-top` reports PipeWire node scheduling, format, and xrun/error counters.
`intel_gpu_top` reports Intel engine utilization and power samples. On this
machine, unprivileged GPU sampling fails because perf events are restricted;
the `sudo -n` command collects a short read-only sample without changing
capabilities or sysctls. `intel_gpu_top -L` only lists the GPU and does not
need elevated access.

For CPU attribution, `perf stat -p <recorder-pid> -e task-clock,cycles,context-switches`
can be attached during a controlled recording. Kernel perf policy may require
elevated access. Compare the same duration, resolution, FPS, codec, and audio
settings between Windows and Fedora; otherwise the measurements are not
comparable.

## FreeFall ideas to carry into this recorder

FreeFall's Linux client is a useful reference for working within desktop
boundaries and validating real Linux backends. Its client notes and source are
at [FreeFall clients](https://github.com/walidboulanouar/freefall/tree/main/clients).

- **Portal-managed stop shortcut.** FreeFall uses the XDG GlobalShortcuts
  portal for a configurable global stop key, rather than polling key devices.
  This session reports GlobalShortcuts v2, and installed libportal 0.11 exposes
  its API. The next app feature could bind a user-approved stop shortcut and
  stop/finalize the active recording even when the recorder window is covered.
- **Trust only the stream returned by ScreenCast.** The recorder already gets
  the PipeWire node ID from the portal session. Keep any future node or
  stream-serial diagnostics tied to that session; do not guess by selecting an
  unrelated desktop node from `pw-dump`.
- **Treat memory layouts as negotiated facts.** FreeFall branches on the actual
  PipeWire format and DMA-BUF modifier. For recording, preserve the VA-API
  zero/low-copy encode path and use the existing memory trace to prove what
  buffers reach the encoder. CPU readback is useful for image-analysis tools,
  but would be an unnecessary copy in this recorder.
- **Exercise the real UI plus deterministic fakes.** The AT-SPI helper tests
  portal and recorder integration on this desktop. Keep unit tests for policy,
  failures, token storage, and queue behavior independent of desktop access;
  use the short real capture as the integration check.

The current laptop check found GNOME Wayland, ScreenCast v5, GlobalShortcuts
v2, active PipeWire and WirePlumber, Intel iHD driver 26.3.5, and low-power
H.264 and HEVC encode profiles. The doctor script reads these values live so
the report stays current after driver or OS updates.
