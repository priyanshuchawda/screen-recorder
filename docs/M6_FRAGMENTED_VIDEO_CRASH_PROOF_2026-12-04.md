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

This describes the M6.3.2 pre-encoded probe; it did not establish live memory
bounds. The separate M6.4 incremental probe and results are documented below.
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



## M6.4 live incremental fragmented MP4 results — 2026-12-04

The Release probe streams Quick Sync H.264 outputs as they emerge and creates
10 ms PCM blocks against the same media timeline. It does not retain the full
encoded sequence. A bounded reorder buffer feeds a separate MTA writer thread;
producer and writer queues each enforce sample-count, 8 MiB payload, and 1.25 s
media-span bounds. The probe uses encoder-provided SPS/PPS and the existing two
fragmented sink streams. The production muxer is unchanged.

Probe executable SHA-256:
`005dc57088505f40a8a95bfffe139fd8fd66956fd97cdac180404b7ffbf76094`.
FFmpeg/FFprobe: 9.1-full_build-www.gyan.dev.
Raw outputs, crash files, verification copies, marker reports and supervisor
JSON are preserved locally under `_diagnostics/M6-fragmented-live-20261204`. The
probe-side stdout/stderr and supervisor JSON carry each trial ID and termination
reason; `orderly-marker-analysis.json` and `steady-crash-marker-analysis.json`
contain the decoded-content marker results. `live-box-summary.json` contains the
read-only top-level box inventories.

| Trial | Outcome | Media and container | Verification |
| --- | --- | --- | --- |
| Orderly 12 s | Normal Finalize/Shutdown succeeded | 708 H.264 packets, 563 AAC packets, 38 complete `moof`/`mdat` pairs; 7,059,705 bytes | Full decode; strictly increasing packet timestamps; 5/5 decoded markers; max content offset 16 ms |
| Early crash, after first video WriteSample | Supervisor terminated child before Finalize; audio count 0 | Child byte-stream length 0; post-kill file 83 bytes with only `ftyp`, `uuid`, `pdin`; no `moov` or `moof` | Not playable; no recoverable sample |
| Steady crash, 660 video samples | Supervisor terminated child before Finalize; 1,118 PCM samples accepted | 646 H.264 packets (10.955 s), 513 AAC packets (10.944 s), 34 complete `moof`/`mdat` pairs; 6,408,755 bytes | Full decode; strictly increasing packet timestamps; 5/5 markers; max content offset 16 ms; five seek/decode checks passed |

For the steady crash, the submitted video timeline reached 11.193 s. The
observed missing tail was approximately 238 ms video and 249 ms audio. This is
one observation and not a guaranteed bound. Decoded marker onsets were video
2.006/4.000/6.003/8.000/10.003 s and audio 1.990/3.990/5.990/7.990/9.990 s.
The marker analyser reports audio-minus-video offsets of -16/-10/-13/-10/-13
ms. Its uncertainty estimate is about 18.5 ms because video is frame-quantized
and the tone detector uses a 10 ms hop; offsets are synthetic content checks,
not physical playback latency.

The orderly trial reported 1,200 PCM blocks queued, but the AAC sink emitted
563 AAC packets after encoder packetization. Writer queue high-water was 6
packets / 82,199 bytes / 33 ms of media span; reorder-buffer high-water was 8
packets / 86,039 bytes / 50 ms. Process CPU time was 4,969 ms for the orderly
run and 4,344 ms for the crash trial. Sampled peaks were 126,660,608 and
125,763,584 private bytes, and 124,600,320 and 123,146,240 working-set bytes,
respectively. The supervisor samples resources every 50 ms, so brief peaks may
be missed. These measurements characterize only this probe.

The early trial is a concrete start-up recovery gap: before the first complete
fragment and initialization metadata are flushed, abrupt process termination
can leave no playable prefix. The steady-state trial proves one live incremental
crash prefix survives with bounded queues and A/V marker alignment under 40 ms.
It does not establish process-crash recovery for arbitrary timing, power-loss
safety, a maximum lost-tail guarantee, pause/resume behavior, or production
`MuxWriter` integration. Keep conventional MP4 in production pending separate
integration and crash-injection validation. Local Debug and Release suites
passed 480/480 each after the probe changes.

## M6.4.1 integration-readiness addendum — 2026-12-04

The live probe now routes encoded media through the production
`AsyncMediaWriter` and `BoundedMediaQueue` templates. It accounts for both
payload length and allocated media-buffer capacity, reports accepted/written/
failed/rejected/discarded counts, and snapshots queue statistics after the
producer/worker synchronization boundary. Reorder sorting uses a strict
ordering for equal PTS values. A sample remains charged against queue capacity
until the writer callback releases its sample reference. The production
`MuxWriter` and default conventional MP4 path remain unchanged.

The updated Release probe SHA-256 is
`77063d7a5df65847c3444de8c2e165290fc32c0407a7e016687e49da2e364e57`.
Synthetic checks used the production 48 kHz stereo float32 PCM subtype, dense
and sparse adaptive-like frame schedules, five decoded visual/audio markers,
and a 1.2-second wall-time pause at five seconds on the media timeline. The
pause did not create a 1.2-second media timestamp gap. The orderly float32
control fully decoded and reported 708 H.264 packets and 563 AAC packets. The
pause/sparse output also fully decoded; its five marker onsets were present and
the largest measured audio-minus-video offset was 16 ms. Since sparse video
frame quantization makes the marker detector's uncertainty exceed 40 ms in
that trial, treat this as feasibility evidence, not a formal 40 ms acceptance
measurement.

Sparse adaptive-like output had keyframes at approximately 0, 4.867, and
8.765 seconds, giving observed gaps of 4.867 and 3.898 seconds. Thus the
current frame-count GOP does not ensure short media-time keyframe spacing when
few video samples are submitted. This remains a seekability/recovery concern;
no keyframe policy was changed in this experiment.

The read-only recovery-copy tool validates the initialization boxes and each
fragment's `moof` track/run sample ranges against the following `mdat`, then
copies only the contiguous complete prefix to a new path. It never modifies
the partial source and refuses to overwrite an existing output. The 660-frame
crash artifact retained all 34 complete fragments; the copied prefix contained
1,159 packets and passed monotonic packet timestamp checks and full software
decode (exit 0). The source SHA-256 before/after was
`bc9c072a54b8690913352962e8af1de50a25037588ee3cf10209be2ac04b21b9`.
Three parser regression tests cover in-range sample references, out-of-range
references, and stopping at an incomplete trailing top-level box.

Startup checkpoints with the same probe showed that 15 submitted video frames
still left only an 83-byte non-playable prefix without `moov`, while at 60
frames a 65,557-byte prefix already contained initialization metadata and 38
decodable H.264 packets plus 30 AAC packets. The first recoverable point is
therefore only bracketed between these checkpoints for this run; it is not a
general startup guarantee. Full decode passed at frame 60.

The updated probes, parser and tests do not enable fragmented MP4 in the
desktop application. Raw recordings and JSON reports remain outside Git in
`_diagnostics/M6-integration-readiness-20261204`. Production integration,
arbitrary-time process-crash recovery, and power-loss durability remain
unproven. The prior 480/480 full test result predates the latest probe refactor;
the final local rerun passed 480/480 in both Debug and Release on 2026-12-04.
The three recovery-parser unit tests also pass. Whole-project Release and Debug
builds succeeded; the new probe target built in both configurations. MSVC
reported existing C4324 alignment-padding warnings from `bounded_queue.h`.
The Release desktop executable built from source checkpoint
`6b8628e497a0231c9cb84e265ed6c94c2bcec4b6` has SHA-256
`171ee3796a7955acfbf253c3ca652027170c3214891190fd5b6b145b5c8b012b`.
The existing Desktop shortcut was verified against this executable; this
build/shortcut step does not install the application or enable fragmented
production muxing.
