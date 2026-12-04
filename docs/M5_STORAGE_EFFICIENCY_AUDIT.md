# M5.7.1 Writer and Storage Efficiency Audit

Status: source audit complete. The existing bounded asynchronous writer is
retained; available evidence does not show that sample enqueueing, Sink Writer
calls, disk polling, or finalization limits recording throughput. No writer
code or settings were changed, and no new recording or synthetic writer
benchmark was justified.

## Findings

| Area | Source behavior | Evidence and assessment |
| --- | --- | --- |
| Producer-side inspection | `MuxWriter::enqueue_sample` reads PTS, sample length, buffer count/capacities, and duration before enqueue (`src/storage/mux_writer.cpp:219-305`). | Necessary for validation and bounded byte/time accounting. No measured CPU cost indicates it is worth weakening these checks. |
| Queue and ownership | A single consumer receives immutable `IMFSample` references through a mutex-protected FIFO. Limits are 1,024 packets, 16 MiB payload, 32 MiB allocated capacity including the active write, and 5 seconds of per-stream media span (`src/storage/mux_writer.h:134-145`, `src/storage/bounded_media_queue.h:30-40,77-136`). Accepted packets are drained or explicitly accounted as discarded; samples are released before active capacity is returned (`src/storage/async_media_writer.h:202-220`). | Preserves bounded memory and backpressure. Do not enlarge queues or replace the queue structure without evidence of contention. |
| Sink Writer | `WriteSample` runs only on the writer worker; default Sink Writer throttling remains enabled (`src/storage/mux_writer.cpp:24-31,308-377`). | Prior live probes reported a maximum call of 3.611 ms and queue high-water of 3 packets in the feasibility pair. These are API call wall times, which may include backpressure; they are not physical disk-write latency. No output loss was reported. |
| Sustained recording | The documented 32m32s 720p30 battery recording had 253,809/253,809 total writer submissions, zero writer rejections, discards, sink failures, or drain timeouts, and complete MP4 decoding (`docs/M5_POWER_AWARE_OPTIMIZATION_PLAN.md`, “2026-12-03 long battery recording: deadline incident”). | This is useful sustained correctness evidence. The session was marked incomplete for seven CFR deadline misses, clustered in one controller scheduling incident; its cause remains unresolved. There was no evidence of writer pressure. The submitted audio count is mixed PCM blocks, not encoded AAC packets. |
| Writer diagnostics | Final diagnostics expose accepted/written counts, queue high-water bytes and packets, rejection/discard/failure counts, `WriteSample` total/max and percentile histogram, queue-drain duration, Sink Writer `Finalize` duration, and output bytes (`src/controller/session_controller.cpp:929-967`). | Good application-level observability. The historical diagnostic review reported a P95 histogram bound of 256 μs, a 2 ms queue drain, and 63 ms finalization for the long recording. These reported values were not re-extracted from raw artifacts in this audit. No reliable OS or physical disk I/O operation/size counters were present. |
| Disk-space monitoring | A dedicated thread calls `GetDiskFreeSpaceExW` at the configured 10-second interval, then waits interruptibly until the steady-clock deadline or Stop (`src/storage/storage_manager.h:108-119,148-239`). | The previous 500 ms stop-check loop could wake twice per second. It is now a condition-variable deadline wait notified by Stop while synchronized with the wait mutex; a worker-publication gate prevents callbacks before its handle/state are published. Concurrent Stop serializes handle ownership and joins outside locks. The immediate first check, configured interval, threshold, callback, restart, and re-entrant stop behavior are preserved. This removes avoidable periodic wakeups by construction, but no CPU or energy savings have been measured. |
| Finalization and timeout | Queue drain is bounded by a 15-second deadline. `WriteSample` is synchronous and not safely cancellable; after timeout, the implementation still waits for the active worker to finish. `Finalize` runs in worker teardown, and `finish()` joins that worker (`src/storage/async_media_writer.h:89-143,202-235`; `src/storage/mux_writer.cpp:204-217,408-439`). | The 15-second value is not a hard upper bound on Stop or teardown: a stuck vendor call or `Finalize` can extend it. Current successful finalization measurements are short. Cancellation, crash-safe recovery, and preserving recoverable partial media belong in M6; do not force-terminate the COM worker here. |

## Interpretation and decision

The writer already has the main efficiency and reliability controls needed for
the current recorder: one worker isolates sink calls from capture/audio
coordination, producer-side queueing is bounded, Sink Writer throttling stays
enabled, and final status reconciles accepted and written samples. Existing
short probes and the long real-world recording show low observed writer latency,
small queue occupancy, complete accounting, and no writer failures. The
available evidence does not justify batching, disabling throttling, changing
queue containers/limits, or adding another sample-copy layer.

These results do not establish physical disk throughput or energy use. The
recordings did not collect ETW disk I/O operation sizes/counts, filesystem
flush behavior, or device-level write latency. `WriteSample` wall time measures
the API call and any synchronous backpressure; output file size and successful
finalization do not reveal how many physical writes occurred.

**Production decision:** retain the current writer, queue limits, throttling,
and disk-space threshold/poll interval. Close M5.7.1 as an audit with no writer
or storage-policy change. The disk monitor now uses an interruptible deadline
wait rather than waking every 500 ms to check Stop; this is a source-level
wakeup reduction, not a measured CPU or energy improvement. Carry the non-hard
drain-timeout limitation and partial-file recovery requirements into M6.

The `StorageManager` concurrent Stop contract protects thread-handle ownership,
but a secondary Stop may return before the joining caller completes. Standalone
callers must serialize restart and destruction until the joining Stop returns.
The production `SessionController` state machine rejects Start while Stopping
and reaches Idle only after the disk-monitor Stop call returns. Destruction
concurrent with an active `StorageManager` operation is unsupported.

## Reproduction and evidence references

- Source review: `src/storage/mux_writer.cpp`, `src/storage/mux_writer.h`,
  `src/storage/async_media_writer.h`, `src/storage/bounded_media_queue.h`,
  `src/storage/storage_manager.h`.
- Sustained recording evidence: “2026-12-03 long battery recording: deadline
  incident” in `docs/M5_POWER_AWARE_OPTIMIZATION_PLAN.md`.
- Existing writer probes and accounting: `docs/M4_2_ADAPTIVE_CAPTURE_PLAN.md`,
  sections “M4.2.2 bounded interleave feasibility baseline” and “M4.2.2
  bounded coordinator and integrated live probe.”
- Waiter regressions in `tests/unit/test_fault_tolerance.cpp` cover configured
  deadlines, Stop during wait entry, prompt interruption of a long interval,
  immediate callback-triggered Stop, concurrent Stop calls, restart, and
  destruction. The complete local Debug and Release CTest suites passed
  473/473 each after the synchronization fix. No hardware recording was run
  for this source-level waiter update.
- No additional benchmark command was run: no candidate writer change had a
  demonstrated bottleneck to target.
