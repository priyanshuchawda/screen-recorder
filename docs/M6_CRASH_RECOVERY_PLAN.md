# M6 Crash Recovery and Recording Durability Plan

Status: M6.1 orphan handling is implemented and locally validated. M6.2 direct
Sink Writer and production Quick Sync plus MuxWriter conventional MP4 crash
baselines are established. The isolated native fragmented sink has since
produced fully decodable H.264/AAC crash prefixes at four synthetic checkpoints,
with five decoded A/V marker pairs under 40 ms in a separate marker-prefix run.
This remains experimental and does not exercise production `MuxWriter` live
incremental output. Normal/CFR remains the default and adaptive recording
remains opt-in.

## Goal

Preserve as much playable media as safely possible when the recorder process,
encoder, storage device, or operating system fails during recording. Recovery
must never label an unverified or structurally incomplete file as a successfully
finalized recording. Keep the original artifact until a recovered output has
been validated.

## Existing implementation and immediate risk

- `MuxWriter` writes to a `.partial.mp4` path and renames it to `.mp4` only
  after accepted samples drain and `IMFSinkWriter::Finalize` succeeds
  (`src/storage/mux_writer.cpp`). This correctly distinguishes a normal
  finalized file from a partial artifact.
- At application startup, `StorageManager::findOrphanedFiles()` discovers
  `.partial.mp4` files (`src/storage/storage_manager.h`). The UI now offers
  Keep, Delete, or defer. Keep leaves the file untouched and reports only its
  filesystem size; it does not claim media validation. Delete requires a
  second confirmation and an exclusive, non-reparse-point file handle.
- `recover_orphan_partial()` no longer renames files. It returns
  `ERROR_NOT_SUPPORTED` until real media validation/repair exists. This avoids
  false recovery claims and protects existing finalized recordings.
- `inspect_orphan_partial()` checks only the filename suffix, filesystem
  attributes, and size. A nonzero size does not imply a valid MP4.
- The writer queue is bounded, but a 15-second drain deadline cannot cancel a
  synchronous vendor `WriteSample` or `Finalize` call. The worker may still
  delay teardown after that deadline (`src/storage/async_media_writer.h`,
  `src/storage/mux_writer.cpp`). Do not terminate the COM worker thread to
  simulate cancellation.

## Failure model

Treat these as separate cases and report the evidence each can establish:

1. **Application-level exception or orderly forced exit:** process stops while
   the OS and filesystem remain active. Tests can terminate an isolated probe
   process at controlled points.
2. **Encoder/device failure:** input stops or the MFT/device is removed while
   the process is still alive. Preserve already encoded packets, record the
   failure cause, then attempt bounded orderly finalization.
3. **Storage failure:** disk full, access loss, or write failure. Stop admitting
   media, retain the partial file, and report the last confirmed writer state.
4. **OS crash, power loss, or filesystem failure:** stronger durability claim.
   Process-kill tests do not establish this; any claim requires a separately
   controlled durability experiment and appropriate filesystem flush behavior.

## Candidate approaches to evaluate

### A. Validate the current MP4 before offering recovery

Probe orphaned files read-only. Determine whether the file has a valid
container/index and decodable streams. Offer distinct outcomes such as
“Playable partial found,” “Attempt repair on a copy,” and “Keep/delete”; never
rename an unvalidated file and call it recovered. Preserve the original and
write recovered output to a new path. Record tool/version, input hash, output
hash, probe/decode result, recovered duration, and known truncation.

### B. Fragmented MP4 feasibility

Evaluate a fragmented MP4 path as a way to make completed media fragments
independently discoverable before normal finalization. Microsoft documents
`MFCreateFMPEG4MediaSink` as a sink for authoring fragmented MP4; its byte stream
must be writable and support seeking. This is a distinct media-sink API, not a
drop-in toggle proven compatible with the current `IMFSinkWriter` path. Assess
encoder output, audio/video interleaving, pause/resume, timestamps, seekability,
compatibility, and per-fragment overhead in an isolated probe before proposing
production integration.

Microsoft also documents that `IMFSinkWriter::Finalize` completes writing and
that failing to finalize can leave required file headers missing. Therefore,
the current conventional MP4 path should be assumed potentially incomplete
after abrupt termination until a tested recovery method proves otherwise.

### C. Minimal session journal

If needed, add an atomically replaced sidecar recording session identity,
format/build provenance, intended media path, start time, and finalization
state. A journal can improve orphan discovery and distinguish app-owned files;
it cannot make unfinalized MP4 samples playable by itself. Avoid per-frame
journal writes and avoid storing private screen/audio content.

## Feasibility sequence

1. **Inventory and baseline:** map writer creation, `WriteSample`, drain,
   `Finalize`, rename, orphan discovery, and recovery UI. Record current sample
   counts and exact output behavior for orderly stop.
2. **Recovery safety:** create deterministic fixture files for finalized MP4,
   process-killed `.partial.mp4`, truncated/corrupt MP4, and zero-byte output.
   Verify discovery never modifies input and the UI distinguishes validated
   playability from a plain rename.
3. **Production-path process-termination probe:** completed for an orderly
   synthetic control and one supervised steady-state process kill using the
   existing Intel Quick Sync `VideoEncoder` and `MuxWriter`. The partial file
   was not playable before `Finalize`; details are below. A synchronized kill
   inside `Finalize` remains pending.
4. **Fragmented MP4 probe:** actual Quick Sync sequence headers were found in
   the first encoded sample and used to finalize a video-only fragmented file.
   The current Sink Writer composition produces an extra empty video track,
   and availability of initialization/fragments before Finalize is unresolved.
   Correct stream wiring and pre-finalize persistence are required before a
   crash test can establish recovery.
5. **Compare costs and limits:** measure startup, steady-state CPU, memory,
   output size, fragment duration, recovery time, and maximum media lost at
   termination. Distinguish process-kill evidence from power-loss durability.
6. **Production gate:** adopt a design only if it preserves normal playback and
   synchronization, accurately marks incomplete output, bounds memory, and
   recovers more media than the current path without claiming untested
   durability. Add explicit regression tests before any UI or writer change.

### M6.2 isolated crash-baseline probe — initial result

- `crash_recovery_baseline_probe` is an `EXCLUDE_FROM_ALL` local target. It
  writes deterministic synthetic 720p RGB32 video and 48 kHz stereo PCM through
  a direct Media Foundation Sink Writer using H.264 Main at 5 Mbps and AAC.
  `Invoke-CrashRecoveryBaseline.ps1` launches and terminates the whole child
  process at named checkpoints, keeps original artifacts, hashes the probe,
  writes a JSON report, and probes/fully decodes a separate copy when FFmpeg is
  available. No desktop content or installed application is involved.
- **Scope limitation:** this first probe uses Sink Writer's RGB32-to-H.264/AAC
  transform path. It does not exercise the production Quick Sync `VideoEncoder`
  plus `MuxWriter` composition, so it is a conventional MP4 container baseline,
  not an end-to-end production pipeline result.
- Evidence is stored outside Git at
  `C:\Users\Admin\Videos\Recordings\_diagnostics\M6-crash-probe-20261204`.
  The Release probe SHA-256 was
  `d4a63537d39e6b4ac7f2194ee539d9687dac1b356e25a34769ef3a6e578b3844`.

| Checkpoint | Submitted video/audio | Partial size | Container/decode result |
| --- | ---: | ---: | --- |
| Orderly finalize control | 120 / 201 | 675,075 B | ffprobe and full FFmpeg decode passed; 1.999983 s video, 2.026646 s audio |
| Before first sample | 0 / 0 | 0 B | Empty; no media to recover |
| After initial samples | 30 / 51 | 14,786 B | ffprobe failed; full decode rejected invalid data |
| Steady-state checkpoint | 60 / 101 | 42,982 B | ffprobe failed; full decode rejected invalid data |
| Finalize checkpoint | 120 / 201 | 675,075 B | Finalize returned `S_OK`; ffprobe and full decode passed |

The finalization checkpoint reached the post-Finalize status before process
termination. It therefore does **not** establish termination during an active
Finalize call. The initial/steady abrupt-kill files were not recoverable by a
simple rename in this experiment. These outcomes establish only behavior of
this probe on this machine; they do not establish production MuxWriter behavior,
fragmented MP4 recovery, or power-loss durability. Raw artifacts remain local
and uncommitted.

Next probe refinement should feed encoded H.264/AAC through the production
`MuxWriter` composition, add a deterministic gate that proves the child is
inside a Finalize call before supervisor termination, and record the encoder's
actual hardware/software selection. Keep it excluded and isolated.

### M6.3 feasibility results — 2026-12-04

**Production encoder and writer baseline.** The excluded `vfr_feasibility_probe`
uses the project `EncoderProbe`, `VideoEncoder`, and `MuxWriter` with deterministic
synthetic content; it does not capture the desktop or launch the installed app.
Release selected `Intel® Quick Sync Video H.264 Encoder MFT` on `Intel(R) Iris(R)
Xe Graphics` (CLSID `{4BE8D3C0-0515-4A37-AD55-E4BAE19AF471}`). At 1280x720, 5 Mbps,
17 ms synthetic refresh, its orderly 12-second run encoded/wrote 708/708 video
samples and enqueued/wrote 1,200 PCM blocks with zero writer losses. FFprobe
reported H.264 video 12.000 s and AAC audio 12.010646 s; full FFmpeg decode exited
0. Packet PTS/DTS were monotonic in the read-only audit (708 video packets and
563 AAC packets). The AAC packet count differs from PCM block count because the
Sink Writer encodes/groups samples.

A separate supervisor terminated the whole probe process after the production
writer reported 129 video and 218 audio `WriteSample` completions, with zero
reported writer failures. The `.partial.mp4` was 608,127 bytes. `bytes_written`
in the in-process writer snapshot was 1,137,117 at the checkpoint. This
counts input sample payload bytes after successful `WriteSample` calls, including
uncompressed PCM; it is neither MP4 file size nor a physical-disk write count. The partial contained top-level `ftyp` and `mdat` but no `moov`; FFprobe
and full decode rejected it. This confirms the conventional-MP4 pre-finalization
limitation in the production encoder/writer composition for this one synthetic
process-kill trial. It does not test power loss or active Finalize interruption.

The build was Release from source checkpoint `a60dce5` with local experimental
tool changes, probe SHA-256
`f165defeae5628c1390a3d30a639ae8368bc97407531659e04a59f74b31105ae`. Raw files
and JSON reports remain outside Git under
`C:\Users\Admin\Videos\Recordings\_diagnostics\M6-production-path-20261204`.
The orderly MP4 and the killed partial are both preserved.

**Native fragmented sink attempt.** A separate branch in
`crash_recovery_baseline_probe` created a seekable read/write byte stream, called
`MFCreateFMPEG4MediaSink`, attached a Sink Writer with
`MFCreateSinkWriterFromMediaSink`, and submitted synthetic RGB32 video/PCM audio.
The sink wrote three complete top-level `moof`/`mdat` pairs, but the file had no
initialization `moov`; FFprobe reported an unknown track ID and full decode
failed. Finalize returned `0xC00D4A45` (`MF_E_SINK_HEADERS_NOT_FOUND`). The
fragment box inventory is complete at the byte-boundary level only; it does not
mean the fragments are independently playable. A follow-up query through
`IMFSinkWriter::GetServiceForStream` found no `MF_MT_MPEG_SEQUENCE_HEADER` on the
exposed output media type (`0xC00D36E6`, attribute not found). This narrows the
problem to missing H.264 SPS/PPS in this Sink Writer configuration, rather than
showing that the Windows fragmented sink cannot work with the recorder's
encoded stream.

The read-only bounded box tool is `tools/experimental/inspect_mp4_boxes.py`.
It reports complete/incomplete top-level and nested boxes with byte offsets and
limits on depth and count. Raw direct-sink experiments are preserved under
`C:\Users\Admin\Videos\Recordings\_diagnostics\M6-fragmented-feasibility-20261204`.

**M6.3.1 encoder-header follow-up.** The production Quick Sync transform's
`GetOutputCurrentType` succeeded after drain, but
`MF_MT_MPEG_SEQUENCE_HEADER` returned `0xC00D36E6` (attribute not found). The
first encoded H.264 sample was Annex-B and contained SPS (NAL type 7) and PPS
(NAL type 8) preceded by four-byte start codes. The extracted, encoder-provided
48-byte header was copied to a cloned output media type; no unrelated or
hardcoded codec headers were used.

With that media type, `MFCreateFMPEG4MediaSink` plus
`MFCreateSinkWriterFromMediaSink` accepted all 708 already-encoded Quick Sync
samples and finalized a 6,760,962-byte fragmented MP4. The bounded box inspector
found a complete `ftyp`, `moov`, 38 `moof`/`mdat` pairs, and `mfra`. FFprobe
reported two H.264 video tracks: the first is empty and the second contains all
708 packets over 12 seconds. FFmpeg fully decoded the populated track (exit 0),
but reported duplicate timestamps to its null output muxer at two boundaries;
FFprobe packet PTS/DTS for the populated track were strictly increasing. This
is a partial orderly-format proof, not acceptance: the redundant empty track
must be removed, and the timestamp warnings need interpretation before claiming
clean output.

Before `Finalize`, `IMFByteStream::GetLength` reported zero after the first,
60th, and subsequent submitted frames. The finalized file then contained the
initialization box and fragments. This observation does not prove whether the
sink buffers samples or whether the byte-stream length query fails to reflect
pending writes; it provides no affirmative evidence that fragments are durable
or readable before finalization. A direct `IMFStreamSink::ProcessSample`
experiment crashed in the isolated child, and attempts to remove the sink's
initial stream either stalled or returned `MF_E_INVALIDSTREAMNUMBER`; these
failed artifacts are preserved locally. Do not use either route for production.

The initial orderly proof is at
`C:\Users\Admin\Videos\Recordings\_diagnostics\M6-fragmented-feasibility-20261204\production-encoded-video-only.mp4`.
A follow-up isolated probe resolved the extra-track issue: the fragmented media
sink already owns its initialized track, so the experimental adapter uses that
stream index rather than calling `AddStream` again. A separate Win32 read handle
confirmed the file becomes nonempty before `Finalize` (around the 360th output
frame in the tested 17 ms capture schedule).

The follow-up then produced orderly single-track H.264 and H.264/AAC fragmented
MP4 files from Quick Sync output and terminated the synthetic child at a
pre-`Finalize` checkpoint. The A/V crash copy contained 21 complete fragment
pairs plus `moov`, had 399 H.264 packets and 317 AAC packets, and fully decoded
from a separate copy. The submitted checkpoint was 420 video samples and 711
PCM blocks, so about 0.34 seconds of the submitted tail was not recovered in
this sample. This is a successful feasibility proof, not a bound or a
production-path guarantee. The FFmpeg null-output DTS warning remains open
despite strictly increasing demuxed packet and decoded-frame timestamps. Full
measurements and limitations are in
[`M6_FRAGMENTED_VIDEO_CRASH_PROOF_2026-12-04.md`](M6_FRAGMENTED_VIDEO_CRASH_PROOF_2026-12-04.md).

**Next implementation experiment:** repeat the process-kill test at more than
one pre-finalize checkpoint, verify A/V continuity and seekability at fragment
boundaries, resolve the null-output timestamp warning, and compare conventional
and fragmented writer cost. Do not change production muxing until recovery
behavior, tail-loss distribution, Windows-player compatibility, and production
ownership integration are established.

## M6.1 implementation status

- The misleading Recover/rename UI action is disabled. Keep is the safe default;
  Delete requires a second explicit confirmation.
- Inspection is read-only and rejects missing, unrelated, directory, and
  reparse-point paths. It reports bytes only and leaves `media_validated=false`.
- The recovery helper never promotes a partial to `.mp4` or replaces a finalized
  file.
- Deletion requires an explicit confirmation argument, a `.partial.mp4` path,
  a regular non-reparse file, and an exclusive handle retained through delete
  disposition. A file held by another writer is preserved.
- Nine focused tests cover the no-overwrite regression, empty and corrupt
  content, missing and invalid paths, directory rejection, explicit
  confirmation, deletion isolation, and a file held open by another handle.
- The desktop app and all configured CTest targets built in Debug and Release.
  Both CTest suites passed 479/479. Existing MSVC C4324 alignment-padding
  warnings appeared; no recovery-specific compiler warning was observed.

This makes orphan handling safe, not crash recovery complete. Both conventional
MP4 baselines are now documented; an orderly fragmented output with actual
encoder headers was produced, but its duplicate empty track and unverified
pre-finalize persistence block crash-recovery claims.

## Acceptance requirements

- Never rename an orphan to a normal `.mp4` solely because the file exists.
- Preserve the original partial file during probe, repair, and validation.
- Verify output independently with container probing and full decode; report
  recovered duration and the truncated tail.
- Do not claim that a successfully decoded prefix means the entire recording
  survived.
- Keep timestamp ordering, A/V continuity, keyframes, and stream configuration
  verified for the recovered portion.
- Keep ordinary successful recording behavior unchanged unless a separately
  reviewed production integration is accepted.
- Keep raw crash fixtures and recordings outside Git; commit only source,
  tests, and non-sensitive reports.

## M5.9 handoff

The four AC/Balanced M5.9 comparison recordings are preserved and documented
in `M5_OPTIMIZATION_CLOSURE.md`. They are exploratory; the workload did not
contain the planned decoded A/V markers. The targeted marker check and current
battery/Windows Energy Saver cells remain separate validation work. M6
architecture and isolated feasibility work can proceed without repeating the
four successful performance recordings or waiting for a rare scheduler
incident to recur. No energy saving, GPU utilization, or crash durability has
been established by the M5.9 AC pair.

## Microsoft references

- [`MPEG-4 File Sink`](https://learn.microsoft.com/windows/win32/medfound/mpeg-4-file-sink): H.264 SPS/PPS sequence-header and Annex-B requirements; the sink does not encode.
- [`MFCreateSinkWriterFromMediaSink`](https://learn.microsoft.com/windows/win32/api/mfreadwrite/nf-mfreadwrite-mfcreatesinkwriterfrommediasink): release the Sink Writer before calling media-sink `Shutdown`.
- [`MFCreateFMPEG4MediaSink`](https://learn.microsoft.com/en-us/windows/win32/api/mfidl/nf-mfidl-mfcreatefmpeg4mediasink): creates a fragmented MP4 media sink; the provided byte stream must support writing and seeking.
- [`IMFSinkWriter::Finalize`](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-finalize): completes Sink Writer operations; without finalization, required file headers may be missing.
- [`MFCreateSinkWriterFromURL`](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-mfcreatesinkwriterfromurl): documents file URL and byte-stream creation behavior for the existing writer family.

## M6.3.2 bounded recovery characterization — 2026-12-04

This result supersedes the earlier “no pre-finalize availability” conclusion
for the corrected H.264/AAC probe. The probe uses the fragmented sink's
already-created tracks (without adding a duplicate stream) and the
Quick Sync encoder-provided SPS/PPS. At 120, 330, 420, and 660 submitted video
frames, the supervisor observed the requested checkpoint and terminated the
isolated child before `Finalize`. All four verification copies had `moov`,
6/17/21/34 complete fragment pairs, monotonic packet timestamps, and full-decode
exit 0. At the first 120-frame checkpoint, initialization and decodable media
were already visible. This is specific to this probe configuration; it
supersedes the earlier video-only/incorrect-stream result, not the need to
measure durability, live incremental behavior, or arbitrary crash points.

For per-checkpoint durations, lost-tail calculations, decoded A/V markers,
keyframe/seek results, FFmpeg null-output timestamp conversion analysis, and
the isolated live-incremental design, see
`M6_FRAGMENTED_VIDEO_CRASH_PROOF_2026-12-04.md`. The current probe still
pre-encodes and retains its complete input sequence, so these recovery results
do not establish bounded production memory or real-time backpressure behavior.
