# M6 Fragmented MP4 Synthetic Crash Study — 2026-12-04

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

## M6.3.2 bounded recovery characterization

Four short synthetic H.264/AAC trials used the same pre-encoded Sink Writer
probe build (`c250cca27b6e794a9c6863a0cf48b144a0afd688d0b203e40258171c5436eff0`)
and supervisor revision. Every child reached its requested checkpoint; none
timed out. The 17 ms source schedule has explicit phase boundaries, so the
checkpoint media ends below are calculated from that exact schedule rather than
from `frame_count * 17 ms`.

| Requested video writes | Scheduled input end | Complete `moof`/`mdat` pairs | Recovered H.264 packets / duration | Recovered AAC packets / duration | Input-to-recovered tail | Full decode |
| ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 120 | 2.040 s | 6 | 114 / 1.938 s | 91 / 1.941333 s | 102 ms video; 98.667 ms audio | Pass |
| 330 | 5.595 s | 17 | 323 / 5.476 s | 257 / 5.482667 s | 119 ms video; 112.333 ms audio | Pass |
| 420 | 7.125 s | 21 | 399 / 6.768 s | 317 / 6.762667 s | 357 ms video; 362.333 ms audio | Pass |
| 660 | 11.193 s | 34 | 646 / 10.955 s | 513 / 10.944 s | 238 ms video; 249 ms audio | Pass |

Each recovered file had `ftyp`, initialization `moov`, two streams and complete
top-level boxes. H.264 and AAC packet PTS/DTS and decoded video best-effort PTS
were strictly increasing. These results show startup metadata and complete
fragments were visible by the 120-write checkpoint for this H.264/AAC probe;
they do not define a worst-case tail-loss bound. At the 660-write checkpoint,
the marker was observed at 11:06:31.078Z with 6,408,755 file bytes; the
supervisor sampled the same byte length 10.1 ms later immediately before
termination. The child status sampled a smaller byte-stream length, showing
that its `GetLength` snapshot is not the same as final post-termination file
size. Do not use those snapshots interchangeably or infer power-loss durability.

### Decoded A/V marker and seek check

A separate orderly marker control and one 660-write crash-prefix trial used
five 100 ms full-frame flashes at scheduled video times 2, 4, 6, 8, and 10 s,
paired with 1 kHz AAC tone bursts at those audio PTS. FFprobe supplied decoded
video frame timestamps; decoded luma and PCM were analyzed independently.

| Marker | Expected audio | Decoded audio onset | Decoded visual onset | Signed visual-minus-audio |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 2.000 s | 2.000 s | 2.006 s | +6 ms |
| 2 | 4.000 s | 4.000 s | 4.000 s | 0 ms |
| 3 | 6.000 s | 6.000 s | 6.003 s | +3 ms |
| 4 | 8.000 s | 8.000 s | 8.000 s | 0 ms |
| 5 | 10.000 s | 10.000 s | 10.003 s | +3 ms |

The same five pairs were present in the 660-write recovered prefix; maximum
absolute decoded-content offset was 6 ms, under the existing 40 ms criterion.
This is synthetic media evidence, not a desktop recording or physical audio
latency measurement. FFmpeg's software decode and five seek/decode clips (1.5,
3.5, 5.5, 7.5, 9.5 s) all exited successfully. The encoded stream contains key
frames about every 1.02 s (0, 1.020, 2.040, ..., 10.173 s), while the file has
34 fragments at the crash checkpoint. Thus not every fragment starts at a
keyframe; successful seeking relies on the preceding keyframe and container
indexing, not independent decodability of every fragment.

### FFmpeg null-output DTS warning diagnosis

The source packet time base is 1/60000 and demuxed H.264 packet PTS/DTS are
strictly increasing. Decoded timestamps around two phase joins are 3.995,
4.000, 4.017 s and 8.986, 9.000, 9.017 s: the 17 ms cadence meets a 5 ms and
14 ms phase-boundary interval. FFmpeg's normal null-output transcode selects a
coarser 17/1000 output time base; distinct source frames at 3.995 and 4.000 s
both quantize to output timestamp 235 (and the later boundary similarly
quantizes to 529), producing the reported null-muxer warning. `-fps_mode
passthrough` alone does not fix it. Setting the validation output encoder time
base to `1/60000` (`-enc_time_base 1/60000`) removes both warnings, with full
decode still successful. This localizes the warning to FFmpeg's validation
transcode timestamp conversion for the irregular phase joins, not to the
fragmented file's packet or decoded-frame timeline. The verifier should retain
the original timestamp checks and use the source-compatible time base when
transcoding to the null muxer; do not suppress the warning globally.

### Live incremental probe design

The current feasibility probe still pre-encodes video and builds an in-memory
interleaved event vector. It therefore does not establish live memory bounds.
The next excluded probe should run encoder and mux writer concurrently: send
H.264 outputs incrementally as they emerge, generate PCM blocks on the same
media clock, and interleave them by next PTS through bounded queues (proposed
capacities: 32 encoded-video samples and 64 ten-millisecond audio blocks).
Record queue high-water marks, enqueue-to-write residence, first initialization
metadata, first complete fragment, last complete fragment at termination,
memory, CPU, output bytes and finalization time. Backpressure must block or
reject upstream work explicitly; it must never silently drop or reuse a sample
still owned downstream. Keep this probe isolated from production `MuxWriter`
until orderly, crash-prefix, A/V, seek and ownership checks pass.

Raw checkpoint JSON, byte/box inventories, marker analysis, seek results,
FFmpeg logs, probe output and original media are preserved locally in the
diagnostics directory named above. The 660-frame marker supervisor report's
original `audio_enabled` boolean is incorrectly false because the first runner
revision only reflected `-WithAudio`; `marker_mode` in the invocation is the
actual indication that this run had audio. The runner has been corrected for
future runs. No original partial was modified during verification.

