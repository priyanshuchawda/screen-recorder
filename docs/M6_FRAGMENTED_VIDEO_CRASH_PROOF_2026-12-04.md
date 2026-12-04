# M6 Fragmented MP4 Synthetic Crash Proof — 2026-12-04

## Result

The isolated native Windows fragmented MP4 experiment now demonstrates a
playable prefix after controlled termination before `Finalize`, using synthetic
Quick Sync H.264 and AAC. This is feasibility evidence, not production crash
recovery: it used a standalone probe and Sink Writer, not the production
`MuxWriter` or live desktop capture. Original files, logs, verification copies,
and box inventories are preserved outside Git under
`C:\Users\Admin\Videos\Recordings\_diagnostics\M6-fragmented-followup-20261204`.

## Track mapping and pre-finalize writes

The previous probe initialized a video stream in `MFCreateFMPEG4MediaSink`
and then called `IMFSinkWriter::AddStream`. The sink stream count increased
from one to two; the finalized file therefore had an empty H.264 track and a
second populated H.264 track. A test-only `--fragmented-existing-track` path
uses Sink Writer stream 0 without `AddStream`; the sink stays at one stream and
the output has exactly one video track.

With the existing sink stream, `IMFByteStream::GetLength` and a separate
read-only Win32 file handle both reported zero through frame 300, then exposed
written data by frame 360 (about 6.1 seconds). This records when data first
became observable; it does not claim a fixed fragment interval or power-loss
durability.

## Orderly controls

Using the existing Quick Sync encoder and the encoder-provided SPS/PPS extracted
from its first Annex-B output sample:

| Control | Result |
| --- | --- |
| Video-only fragmented MP4 | One H.264 track; 708 packets; 12.000 s; full decode exit 0 |
| H.264/AAC fragmented MP4 | One H.264 track (708 packets, 12.000 s) and one AAC track (563 packets, 12.010667 s); full decode exit 0 |
| Packet PTS/DTS | Strictly increasing for both streams in both controls |
| Container | `ftyp`, `moov`, 38 `moof`/`mdat` pairs, and `mfra` on the orderly H.264/AAC control |

FFmpeg's `-f null` decode returned exit code 0 but printed warnings about
non-monotonic decoded video DTS at two timestamps in the orderly control. The
demuxed packet PTS/DTS are strictly increasing; the warning's cause remains
unresolved and should not be hidden. The crash copy produced one such null-output
warning while its packet and decoded-frame timestamps remained monotonic.

## Controlled pre-Finalize termination

A separate PowerShell supervisor launched the synthetic probe as a child,
waited for an explicit checkpoint after 420 video `WriteSample` calls, then
terminated that child process. The probe was sleeping at the checkpoint; it
had not called `Finalize`. No COM worker thread was independently terminated.
The original partial remains unchanged; FFprobe and FFmpeg ran against a
separate verification copy.

| Measurement | H.264/AAC crash copy |
| --- | ---: |
| Video `WriteSample` calls accepted by Sink Writer | 420 |
| Mixed PCM input blocks submitted | 711 |
| File bytes after process termination | 3,969,519 |
| Complete `moof`/`mdat` pairs | 21 |
| Initialization `moov` present | Yes |
| Top-level boxes complete | Yes |
| Recovered H.264 packets / duration | 399 / 6.768 s |
| Recovered AAC packets / duration | 317 / 6.762667 s |
| Non-increasing packet PTS or DTS | 0 for both streams |
| FFprobe exit / full software decode exit | 0 / 0 |

At the checkpoint, 420 video samples and 711 PCM blocks had been submitted,
but the terminated process left fewer encoded packets in the file. In this run,
the recovered A/V prefix ended around 6.76 seconds, roughly 0.34 seconds before
the submitted video timeline reached the checkpoint. This is a single synthetic
run and not a guaranteed maximum tail loss. Encoder, AAC transform, and sink
buffering account for work accepted upstream but not yet present in completed
fragments when termination occurs.

The local supervisor record is
`fragmented-av-crash-c659e1d3e7474f18980ce4e4c361af80.supervisor.json`; its
verification copy and FFprobe/FFmpeg outputs are under the local
`verification-copies` directory. The 21-fragment crash copy has `ftyp`, `moov`,
two initialized tracks, only complete top-level boxes, and balanced fragment
track metadata. It provides 399 decoded video frames and 317 AAC packets after
termination.

The Release probe used the Intel Quick Sync H.264 transform and requested 60
frame GOP spacing. The process probe SHA-256 and supervisor report are in the
local raw evidence directory. The rebuilt probe was a local Release executable
from this feature branch and included experimental-only changes; it is not the
installed recorder.

## Interpretation and next gate

The experiment crosses the first meaningful recovery gate: this native
fragmented sink can expose initialization metadata and multiple complete,
independently readable fragments before normal finalization, and a controlled
process kill left a fully decodable H.264/AAC prefix. It does not establish
crash safety for production `MuxWriter`, arbitrary kill timing, power loss,
storage-cache durability, playback in every Windows player, or recovery UI.

Before any production integration, reproduce the A/V crash result, investigate
the FFmpeg null-output timestamp warnings, verify A/V continuity and keyframe
seekability across fragment boundaries, measure tail-loss distribution at
several controlled checkpoints, and compare against the conventional writer.
Keep the conventional production writer unchanged until those gates pass.

