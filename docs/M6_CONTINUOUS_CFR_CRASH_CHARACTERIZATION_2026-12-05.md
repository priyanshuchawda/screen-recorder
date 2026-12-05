# M6 continuous CFR fragmented MP4 crash characterization — 2026-12-05

## Scope

This local-only experiment uses the integrated `VideoEncoder` and `MuxWriter` with the Intel Quick Sync H.264 encoder, synthetic 1280x720 30 FPS video, and 48 kHz stereo float32 PCM. The child process is terminated by a separate PowerShell supervisor at explicit progress markers. No worker thread is force-terminated. The conventional MP4 default and production application are unchanged.

The probe and its raw media artifacts are local and excluded from normal builds/source tracking. Source commit at test time was `6679b66cd713ef07e491c36f24be44b9cdcf9c88`; the probe source was an uncommitted local addition, so results have dirty-source provenance. Use the same built executable for all checkpoints.

## Orderly control

- Encoder: Intel Quick Sync Video H.264 MFT on Intel Iris Xe.
- Video: 360/360 requested, encoded, submitted and written frames; 12.000 seconds.
- Audio: 1,200 writer-completed PCM submissions; FFprobe reports 563 AAC packets spanning 12.010667 seconds (AAC packetization/padding).
- Full FFmpeg software decode passed; packet timestamps were monotonic.
- 37 complete fragments were present in the recovery-copy inspection. The original was preserved and its SHA-256 checked after copy validation.
- Writer queue high-water was 14 packets / 46,395 payload bytes / 3,796,080 allocated bytes. Maximum observed WriteSample duration was 831 microseconds. No writer failures.
- Output size: 7,181,653 bytes.

## Abrupt process-termination checkpoints

| Checkpoint | Child progress at marker | File size | Complete fragments | Recovered video | Recovered AAC | Verification |
|---|---:|---:|---:|---:|---:|---|
| Before first media | 0 video / 0 audio enqueued and written | 0 bytes | 0 | None | None | No recovery attempted; expected no media |
| First-fragment window | 31 video / 101 audio enqueued; 30 / 101 written | 30,701 bytes | 3 | 30 packets / 1.000 s | 46 packets / 0.981333 s | Full decode, monotonic packets, original hash preserved |
| Steady state (~6 s) | 180 video / 601 audio enqueued and written | 3,061,163 bytes | 17 | 170 packets / 5.666667 s | 265 packets / 5.653333 s | Full decode, monotonic packets, original hash preserved |
| Later (~10 s) | 301 video / 1,003 audio enqueued; 300 / 1,001 written | 5,879,216 bytes | 30 | 300 packets / 10.000 s | 468 packets / 9.984 s | Full decode, monotonic packets, original hash preserved |

Each process was terminated at its requested marker, not at the supervisor timeout. The supervisor reports exit code -1 for the terminated child. The recovery parser wrote a distinct copy and independently checked that the original source hash remained unchanged.

## Interpretation and limits

These continuous CFR observations do not reproduce the sparse-trial result where only 0.320 seconds of a 2-second submitted audio timeline was recovered. At the first recoverable checkpoint, nearly the full one-second audio prefix was present; at 6 and 10 seconds, audio and video recovered durations differed by about 13–16 ms. This supports further production-path CFR validation.

The checkpoint markers are based on writer progress and do not establish a universal maximum lost tail. Results cover controlled process termination only, not OS failure, storage-device failure, or power loss. The synthetic probe is not a full desktop capture session; its orderly-control resource measurements should not be compared directly with the complete recorder. The before-first checkpoint demonstrates that no media is recoverable before the sink emits its initialization and fragments.

## Validation performed

- Release probe target built with MSVC 19.52.37029.0 and Windows SDK 10.0.26100.0.
- Orderly output and all recovered copies passed full FFmpeg decode.
- `python tools/experimental/test_recover_fragmented_mp4_copy.py`: 3 tests passed.
- No production regression suite was rerun because production source was unchanged; only the excluded probe target, supervisor, CMake registration, and this report were added locally.

## Next step

The native fragmented writer merits a narrowly scoped opt-in integration validation through the actual `SessionController`, followed by short supervised application-process crash checkpoints. Keep conventional MP4 as the default. Do not claim arbitrary process-crash recovery bounds or power-loss durability from this experiment.
