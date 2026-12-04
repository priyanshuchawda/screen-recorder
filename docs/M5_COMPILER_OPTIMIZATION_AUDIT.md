# M5.8.1 — MSVC Release and LTCG audit

Date: 2026-12-04  
Branch: `feat/m4.2-adaptive-capture`  
Purpose: evaluate the existing Release toolchain and an isolated Release-only
interprocedural optimization build. No production build flags were changed.

## Toolchain and effective baseline flags

- CMake 4.4.4, Visual Studio 18 2026 generator, x64, MSVC toolset v145.
- Compiler: MSVC 19.52.37029.0; Windows SDK 10.0.26100.0.
- Project language standard: C++20 (`CMAKE_CXX_STANDARD 20`).
- Release cache flags: `/O2 /Ob2 /DNDEBUG`.
- The generated compiler command also passed `/MD`, `/std:c++20`, `/EHsc`,
  `/W4`, `/utf-8`, `/permissive-`, and `/Zc:__cplusplus`.
- No explicit `/GL`, `/arch:*`, or `/fp:*` appeared in the baseline command.
  Therefore this build does not explicitly require AVX2 and does not request
  fast floating-point semantics.
- The baseline link command included `/INCREMENTAL:NO` and `/MACHINE:X64`,
  with no `/LTCG`.

The audit used the actual verbose MSBuild command and generated `.tlog`
commands, not only the CMake cache. The baseline CMake cache records
`CMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG`.

## Isolated LTCG configuration

The local ignored build directory `build-m58-ltcg` was configured with
`CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE=ON`. Generated Release project and
command logs show whole-program optimization: compiler inputs include `/GL`
and the application link uses `/LTCG:incremental`. The Debug project settings
do not enable whole-program optimization. This used CMake's per-configuration
IPO property initialization; no repository CMake defaults were edited.

Both builds used the same source tree and Visual Studio generator. The clean
Release build of the normal configuration took 293.6 seconds; the clean
Release LTCG build took 206.2 seconds. These are one build per configuration,
run sequentially on one machine, so the difference is an observation rather
than a reliable build-time improvement claim. The LTCG build reported its
expected first-link full code generation because no prior IPDB/IOBJ profile was
available.

| Release executable | Normal | LTCG | Size change |
| --- | ---: | ---: | ---: |
| `ScreenRecorder.exe` | 747,008 B | 722,944 B | -3.22% |
| `unit_tests.exe` | 2,359,296 B | 2,748,928 B | +16.5% |

Normal and LTCG Release regression suites each passed **467/467**. No Debug
flags or production behavior were changed.

## Existing audio-mixer microbenchmark

The existing `audio_mixer_allocation_benchmark` was run three times per
configuration. Each invocation warms the workload and measures seven internal
repetitions over silence, microphone, loopback, simultaneous audio,
overlapping/out-of-order packets, and clipping. The table below reports the
median of the three invocation medians for the current reusable-vector path
including its consumer copy, which approximates the ownership copy performed
by the recorder. Time is microseconds per 10 ms audio block; cycles are thread
cycles per block.

| Workload | Normal wall | LTCG wall | Wall change | Normal cycles | LTCG cycles | Cycle change |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Silence | 0.370 | 0.422 | +14.2% | 969.6 | 1,109.5 | +14.4% |
| Microphone | 2.810 | 2.731 | -2.8% | 7,255.3 | 7,027.6 | -3.1% |
| Loopback | 2.700 | 2.681 | -0.7% | 6,810.2 | 6,961.7 | +2.2% |
| Simultaneous | 8.420 | 8.731 | +3.7% | 21,957.6 | 22,771.3 | +3.7% |
| Overlap/out of order | 15.370 | 17.126 | +11.4% | 40,027.9 | 44,515.1 | +11.2% |
| Clipping/limiter | 14.450 | 16.575 | +14.7% | 37,628.6 | 43,210.3 | +14.8% |

Across these six cases, the median change was +7.6% wall time and +7.5% cycles
(slower with LTCG); individual cases were mixed. Several three-run ranges
overlapped substantially. This small microbenchmark does not represent whole
recorder CPU usage, capture, encoding, energy, or recording quality.

The CSVs and build logs are preserved outside Git at
`%LOCALAPPDATA%\Temp\ScreenRecorder-M58-LTCG-20261204`. The normal and LTCG
application executable SHA-256 values are respectively
`2639469B433BC8F6146B63E4740CA039DB5E7AF082BC9E4C74578470211536A2` and
`F6101DD91F3F0C16EBC7A1FFF2457E9AB096B6CF9CC2ECCE4CEEE41E343AB1E8`.

## Vectorization report

An isolated Release build used `/Qvec-report:2`; it did not change source or
production flags. MSVC reported:

- `audio_engine.cpp:574`, float microphone RMS accumulation: not vectorized,
  reason 1105 (unrecognized reduction).
- `audio_engine.cpp:582`, int16 RMS accumulation: vectorized.
- `audio_mixer.h:462`, per-frame source mixing: not vectorized, reason 1200
  (possible loop-carried data dependency).
- `audio_mixer.h:512`, limiter loop: not vectorized, reason 1102 (non-arithmetic
  or otherwise non-vectorizable operations, including the limiter math).

These are compiler diagnostics and optimization candidates, not measured
hotspots. No intrinsics, `/arch:AVX2`, fast math, or audio algorithm changes
were introduced. Any SIMD experiment must preserve output/timestamp behavior
and have targeted correctness and performance evidence.

## PGO feasibility and decision

The installed MSVC toolset includes `pgomgr.exe` and `pgosweep.exe`, so a PGO
workflow is locally available. No instrumented build, training run, or
profile-optimized binary was produced. Existing unit tests and the isolated
mixer benchmark are insufficient training evidence for the desktop recorder;
future training should cover representative CFR/adaptive, audio, motion, and
lifecycle paths without using diagnostic tracing as the performance baseline.

**Recommendation:** retain the current normal Release configuration. LTCG
builds successfully, passes the Release suite, and reduces the application
binary size in this build, but it did not improve the available mixer benchmark
and increased the test executable size. No whole-recorder runtime or energy
benefit has been established. Keep LTCG as an isolated experiment; do not make
it the production default. Investigate PGO or targeted SIMD only after a
representative, repeatable measurement supports it.
