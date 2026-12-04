# M6.5 experimental fragmented MP4 integration — 2026-12-04

## Decision

The existing `MuxWriter` now has an internal `FragmentedMp4Experimental`
container policy selected only when the recorder process starts with
`SR_EXPERIMENTAL_FRAGMENTED_MP4=1`. Conventional MP4 remains the default. The
experimental mode requires the asynchronous hardware H.264 MFT and is not a
stable user feature or a power-loss durability guarantee.

The integration reuses `AsyncMediaWriter`, `BoundedMediaQueue`, sample
ownership, writer throttling, diagnostics, the production `VideoEncoder`, and
the normal session controller. It does not add an FFmpeg runtime dependency or
change production GOP behavior. Startup audio is held in the same bounded
queue until the first video sample initializes the sink; its queue capacity and
media-span accounting remain active during that wait.

The native sink uses the negotiated encoder sequence header when available,
otherwise SPS/PPS are extracted from the first actual encoded access unit. No
codec headers are hardcoded. The sink is created on the writer worker from a
read/write `IMFByteStream`; on shutdown the Sink Writer is finalized/released
before the media sink is shut down and the byte stream released.

## Focused validation

The excluded `vfr_live_interleave_probe` exercises the production Quick Sync
`VideoEncoder` and `MuxWriter`, with synthetic NV12 frames and the production
48 kHz stereo float32 PCM format. A 500 ms opening-frame hold deliberately lets
audio arrive before video.

| Debug orderly result | Conventional MP4 | Fragmented MP4 |
| --- | ---: | ---: |
| Video samples written | 2 | 2 |
| Audio samples written | 200 | 200 |
| Audio samples written before first video | 56 | 0 |
| Queue high-water | 3 packets / 11,520 B | 55 packets / 211,200 B |
| Output bytes | 51,142 | 53,365 |
| H.264 / AAC duration | 2.000 / 2.005 s | 2.000 / 2.005 s |
| FFmpeg full decode | Pass | Pass |

Both runs selected Intel Quick Sync H.264 on Iris Xe. The fragmented run
reported an actual 48-byte H.264 sequence header and finalized through the
existing writer. The fragmented output contained `ftyp`, `moov`, seven
`moof`/`mdat` pairs and `mfra`. These are short synthetic component tests, not
performance or desktop-session measurements.

A separate Release fragmented run also finalized and fully decoded with 2
video samples, all 200 float32 PCM samples accepted/written, zero writer losses,
and a 57-packet (218,880 B) queue high-water mark. Its output was 53,365 B.

## Controlled process termination

The Release probe was held after its bounded writer reported all **202/202**
samples written and before `MuxWriter::finalize()`. A supervising PowerShell
process terminated only this isolated child. The 10,677-byte partial contained
one complete fragment. A recovery copy preserved the source SHA-256 and passed
the bounded fragment parser and full FFmpeg decode, but it contained only 2
video packets (2.000 s) and 15 AAC packets (0.320 s), although the writer had
submitted 200 PCM samples across the 2-second timeline.

This is important counter-evidence: `WriteSample` returning and the writer
worker completing do not mean the Sink Writer's internal AAC/container buffers
have reached a recoverable fragment. The copy is structurally and decoder
valid, but has a substantial missing audio tail. The one short sparse trial
does not establish how long continuous CFR output takes to persist later audio
or how the loss varies across crash times.

Raw media, status marker, hashes, and recovery report are local-only under
`artifacts/m6_5_integration/`; the media files are ignored by Git. The original
partial was not modified by recovery.

## Implementation safeguards

- Container selection defaults to conventional MP4 and is opt-in through the
  process environment variable; adaptive cadence and keyframe policy are
  unchanged.
- Early audio remains subject to existing packet, payload-byte, allocated
  capacity, and per-stream-duration limits. Audio is not silently dropped to
  initialize video.
- A session ending before any video sample cannot be promoted to a finalized
  recording because no video initialization metadata is available.
- Final promotion uses no-replace `MoveFileW`; a destination collision keeps
  the `.partial.mp4` source and leaves the existing destination untouched.
- Recovery remains copy-only. An unvalidated partial is never promoted or
  overwritten.

## Remaining gates

This integration is **not ready for normal use or release**. Still required:

1. A continuous synthetic CFR run through the same writer with early and
   steady-state supervised kills, measuring recoverable audio/video tails.
2. An actual SessionController/app run with the environment opt-in, including
   audio-first startup, Stop, pause/resume and failure teardown.
3. Adaptive and sparse-media validation, including media-time random access,
   without changing the production keyframe policy yet.
4. Decoded-content A/V markers, seeks, and Windows-native playback checks.
5. Bounded queue, memory, CPU, startup latency, finalization, and sample
   ownership checks under delayed sink consumption.

Process termination while Windows remains running does not prove survival of
OS crash, power loss, or storage-device failure. No energy benefit was measured.
