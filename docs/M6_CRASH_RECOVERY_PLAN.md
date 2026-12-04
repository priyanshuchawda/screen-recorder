# M6 Crash Recovery and Recording Durability Plan

Status: M6.1 orphan handling is implemented and locally validated. An excluded
M6.2 conventional MP4 probe and supervisor are implemented and exercised. They
show that the tested direct Sink Writer output is not recoverable by renaming
after abrupt termination before finalization. Production-path crash behavior,
media repair, fragmented MP4, and crash survival remain unproven. Normal/CFR
remains the default and adaptive recording remains opt-in.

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
3. **Production-path process-termination probe:** extend the current isolated
   baseline to exercise the production encoder and `MuxWriter`, then terminate
   at controlled points including a positively synchronized Finalize call.
   Keep each original file and logs. Do not use the installed application or a
   real user recording.
4. **Fragmented MP4 probe:** test whether completed fragments survive those
   same process-termination points, and verify full decode, stream timing,
   audio/video continuity up to the last complete fragment, seeking, and
   playback in the intended players.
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

This makes orphan handling safe, not crash recovery complete. The initial
isolated M6.2 probe has been built and run; production-path and fragmented MP4
recovery remain future work.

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

- [`MFCreateFMPEG4MediaSink`](https://learn.microsoft.com/en-us/windows/win32/api/mfidl/nf-mfidl-mfcreatefmpeg4mediasink): creates a fragmented MP4 media sink; the provided byte stream must support writing and seeking.
- [`IMFSinkWriter::Finalize`](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-finalize): completes Sink Writer operations; without finalization, required file headers may be missing.
- [`MFCreateSinkWriterFromURL`](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-mfcreatesinkwriterfromurl): documents file URL and byte-stream creation behavior for the existing writer family.
