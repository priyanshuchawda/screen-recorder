# Windows C++23 and Toolchain Modernization

**Research and validation date:** 2026-12-06
**Scope:** Windows native recorder only
**Baseline:** `origin/main` at `aac16b486ebae4fa9a4270183dcc4596a486d8d5`
**Branch:** `feat/cpp23-toolchain-modernization`

## Decision

Move the Windows target to stable C++23 with a pinned, supported MSVC toolset. Keep the recording pipeline and Windows APIs intact. Adopt C++23 `std::expected` at the filesystem configuration boundary, where it carries useful error details without putting work in frame, audio, GPU or encoder hot paths.

This work makes no claim of improved recording speed, battery life or GPU utilization. The C++23 mode, compiler and test framework are build-quality changes; the only application behavior change reports an output-directory error and retains the previously active directory.

This document records the Windows-only migration completed on 2026-12-06. The
separate Fedora implementation was C++20 at that time; it has since moved to
C++23 in its own platform-specific work. Current parity and validation status
is tracked in `FEDORA_WINDOWS_PARITY_ROADMAP.md`.

## Repository audit summary

The root CMake project builds the Windows C++ recorder, tests and Windows probes. The Fedora app has its own CMake project, dependencies and release process. The website/package metadata are separate from the Windows C++ runtime. The application links Windows SDK APIs and the dynamically linked Microsoft v14 C/C++ runtime; it does not link a third-party C++ framework. GoogleTest is fetched only for test targets.

Recording-critical code reviewed as protected scope includes Windows Graphics Capture, D3D11 conversion and NV12 surfaces, Media Foundation/Quick Sync encoding and muxing, WASAPI, the bounded queues, scheduling, audio mixing, pause/resume, storage finalization and camera lifecycle. No format, codec, queue capacity, thread priority, optimization flag or recording default was changed.

| Classification | Decision |
| --- | --- |
| Required | Stable C++23 language mode on Windows; compiler/toolset guard; exact build preset; verify both configurations and all registered tests. |
| High value | Typed filesystem failure with regression coverage; pin test framework; record C++ standard in build provenance; least-privilege Windows CI workflow. |
| Optional | Consider additional C++23 APIs only when a concrete call site benefits and tests show unchanged behavior. |
| Experimental | C++23 adoption on Fedora, Direct2D UI work, and compiler optimization experiments remain separate efforts. |
| Not recommended now | Modules, broad coroutine conversion, `std::move_only_function` substitution without a move-only ownership need, changing D3D11/Media Foundation, blanket ranges rewrites, `/GL`/`/LTCG`, forced AVX2, or unsafe floating-point flags. |

## Research and selected versions

Research used official Microsoft, Kitware, GitHub and GoogleTest documentation and release pages. Microsoft states that MSVC Build Tools 14.52 is stable/LTS and that `/std:c++23` is production-ready. CMake added the Visual Studio 18 2026 generator in 4.2. GoogleTest 1.18.0 is the latest tagged stable release checked for this migration and requires C++17 or later.

| Component | Before | Selected/validated | Reason and limits |
| --- | --- | --- | --- |
| Windows language mode | C++20 | C++23 (`/std:c++23`; generated project property `stdcpp23`) | Supported by stable MSVC 14.52; CMake requires the standard and disables extensions. No `latest`/preview mode. |
| MSVC | Existing VS 2026 installation | Toolset directory 14.52.37025; compiler 19.52.37029.0 | Stable 14.52 LTS. Preset pins toolset version. |
| Visual Studio generator | VS 18 / 2026 | `Visual Studio 18 2026`, x64 | Generator verified locally with pinned toolset. |
| Windows SDK | Existing SDK | 10.0.26100.0 | Present and used locally. |
| CMake | Installed versions varied | 4.5.1 required by project, preset, and CI | CI downloads 4.5.1 and verifies the official archive SHA-256; the local wrapper prefers the standard per-user 4.5.1 install and selects the matching CTest. |
| GoogleTest | v1.15.2 | v1.18.0, commit `063de7e9578f82b369302001269680b4b1553359` | Test-only dependency, pinned immutably. License remains BSD-3-Clause; no runtime dependency added. |
| GitHub checkout action | v4 tag | v7.0.1, commit `3d3c42e5aac5ba805825da76410c181273ba90b1` | Current stable action pinned to a commit. Workflow grants only `contents: read`. |
| Runtime APIs | Win32, WGC, D3D11/DXGI, Media Foundation, WASAPI, COM/WRL, AVRT | Retained | Native interfaces are already appropriate for this Windows-only recorder; no replacement was justified. |

The built Release executable imports `MSVCP140.dll`, `MSVCP140_ATOMIC_WAIT.dll`, `VCRUNTIME140.dll` and `VCRUNTIME140_1.dll`. The current CPack rules include the application executable, README and license, but do not bundle the Microsoft runtime. The portable ZIP therefore requires the latest x64 Visual C++ v14 Redistributable if an equal-or-newer runtime is not already installed. This prerequisite is now stated in the README and links to Microsoft's official current x64 download.

Official references:

- [MSVC Build Tools 14.52 and C++23 mode](https://learn.microsoft.com/en-us/cpp/overview/what-s-new-for-msvc?view=msvc-180)
- [Visual Studio 2026 release notes](https://learn.microsoft.com/en-us/visualstudio/releases/2026/release-notes)
- [CMake Visual Studio 18 2026 generator](https://cmake.org/cmake/help/v4.5/generator/Visual%20Studio%2018%202026.html)
- [CMake CXX_STANDARD property](https://cmake.org/cmake/help/latest/prop_tgt/CXX_STANDARD.html)
- [CMake 4.5.1 release](https://github.com/Kitware/CMake/releases/tag/v4.5.1)
- [GoogleTest 1.18.0 release notes](https://github.com/google/googletest/releases/tag/v1.18.0)
- [Latest supported Visual C++ Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/)
- [GitHub runner image labels and deprecation notices](https://github.com/actions/runner-images)

### Build runner migration risk

GitHub announced that Visual Studio 2027 images are available and Visual Studio 2026 runner labels begin deprecation in December 2026. The workflow therefore pins `windows-2025-vs2026` while this branch targets the VS 2026 generator and 14.52 LTS. Move to the VS 2027 generator/toolset only after CMake supports that generator and a local toolset build passes. The repository's Windows workflow is manually disabled in GitHub, so no hosted run is claimed by this report; the YAML is prepared for the pinned image but requires repository workflow re-enablement by an owner.

## Implemented changes

| File | Change |
| --- | --- |
| `CMakeLists.txt` | Require the validated CMake 4.5.1 toolchain; set required C++23 with extensions off; reject MSVC older than 19.52; include the C++ standard in build provenance. |
| `CMakePresets.json` | Add Windows x64 configure/build/test presets pinning VS 2026 v145 toolset 14.52.37025. |
| `build.bat` | Route configure/build/test through presets and stop deleting the entire generated `build` directory during ordinary configuration. |
| `.github/workflows/windows-ci.yml` | Pin Windows runner family, CMake 4.5.1 with SHA-256 verification, checkout action by commit, read-only permissions and shared presets. |
| `tests/CMakeLists.txt` | Pin GoogleTest 1.18.0 to its exact commit. |
| `src/storage/storage_manager.h` | Return `std::expected<void, std::error_code>`; reject empty paths and preserve the previous active path when filesystem creation fails. |
| `src/app/main.cpp` | Report startup/settings folder errors and retain the active folder instead of silently ignoring a failed selection. |
| `tests/unit/test_storage_manager.cpp` | Add a failure-path test verifying preserved filesystem error and unchanged active folder; assert success in existing storage tests. |
| `tests/unit/test_fault_tolerance.cpp` | Assert test directory setup succeeded before evaluating orphan results. |
| `README.md`, `BUILD_NOTES.md`, website development page | At the time of this Windows migration, document separate Windows C++23 and Fedora C++20 status, supported toolchain, presets, output paths and the executable's Visual C++ runtime prerequisite. Fedora later moved to C++23 in its independent update. |
| `docs/CPP23_WINDOWS_TOOLCHAIN_MODERNIZATION.md` | Record scope, research, decisions, results and remaining limits. |

The new storage test was run first against the old boolean interface and failed to compile when it tried to inspect `.error()`. After converting the API and call sites to `std::expected`, that test passed. This verifies the test was exercising the new error contract rather than only duplicating a success case.

## Baseline and validation

Baseline source: `aac16b486ebae4fa9a4270183dcc4596a486d8d5`, built before source changes with the installed VS 2026/MSVC 14.52/CMake 4.5.1 toolchain. The existing suite passed 509/509 in Debug and Release. A separate C++23-only checkpoint also passed 509/509 before adding the storage error regression.

Final clean validation was performed after switching to GoogleTest 1.18.0. Build objects were cleaned first to avoid stale objects from the prior GoogleTest headers. The clean builds and CTest runs completed:

| Configuration | Build | Tests | CTest duration |
| --- | --- | ---: | ---: |
| Debug | Passed | 510/510 | 53.57 s |
| Release | Passed | 510/510 | 44.85 s |

The generated projects were inspected and show `<LanguageStandard>stdcpp23</LanguageStandard>`. The CMake pin probe selected `C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.52.37025/.../cl.exe`, version 19.52.37029.0. The Windows SDK selected was 10.0.26100.0.

The clean C++23 Debug and Release builds each reported 45 existing warning lines: 42 C4324 alignment-padding warnings from bounded queues plus C4189 and C4244 warnings in tests. These warning counts match the earlier C++23 checkpoint; no new warnings appeared from the migration changes. The queue padding is intentional for cache-line alignment; the test warnings are pre-existing and remain visible rather than suppressed.

After the storage API change, the checked-in presets were rebuilt and retested: Debug passed 510/510 (65.96 s) and Release passed 510/510 (49.88 s). A Release build with MSVC `/analyze` completed successfully and found large stack frames (up to 117,168 bytes in `SessionController`, 85,788 bytes in `adaptive_session_loop`, and about 53 KiB in bounded incident-history snapshots); ignored API return values including `CoInitializeEx`; a constant-expression condition in `pipeline_wake_signal.h`; and a `wWinMain` SAL annotation mismatch. The same analysis identified C6385 at the 1D camera buffer copy. That path has since been moved to a bounds-checked helper that validates all rows before writing and preserves the previous frame on invalid input; the partial-copy success path is removed. The 2D path now validates pitch arithmetic and calls `Unlock2D` after every successful `Lock2D`, as required by the [Media Foundation buffer contract](https://learn.microsoft.com/windows/win32/api/mfobjects/nf-mfobjects-imf2dbuffer-lock2d). Four focused helper tests cover padded rows, bottom-up input, truncated input and too-small stride. The changed camera source was rebuilt with `/analyze`; the C6385 warning did not recur. Remaining analyzer findings are recorded for separately scoped work and are not hidden or suppressed.

The camera-buffer correction was then validated with full builds and full CTest runs: Debug passed 514/514 in 57.13 s and Release passed 514/514 in 45.13 s. The four additional tests are the new camera-buffer helper cases. The Release executable sizes measured in the external build directories were 803,840 bytes for the C++20 baseline and 804,352 bytes for the C++23 build. This 512-byte difference is not treated as a language-mode effect: the builds came from different commits and embed build provenance. No CPU/GPU/power benchmark was run because recording hot paths were otherwise not changed. Physical webcam, audio, and long-duration validation remain separate acceptance work.

### Follow-up: bounded audio-policy storage and diagnostic stack use

After the camera correction, a further review of the `/analyze` findings found that each `AudioMixerLossPolicy` contained 5,001 64-bit millisecond buckets even though each bucket only needs to count up to the 48,000-frame stop threshold. Buckets now use a saturating `uint16_t` count while the rolling aggregate remains 64-bit and exact. This reduces one policy object from 40,040 bytes to below 16 KiB; a regression test enforces that bound and existing threshold/window behavior tests remain enabled.

The same review removed large value copies of the 256-entry controller incident history from recording threads. `snapshot_into()` fills caller-owned storage, first-incident access returns a reference under the existing producer-quiescence contract, and stop-time export allocates its snapshot outside the thread stack. This preserves the chronological snapshot and incident accounting. An additional equivalence test checks caller-owned and value-returned snapshots.

At that checkpoint, the complete checked-in Debug and Release presets each passed 516/516 tests (Debug 66.07 s, Release 50.27 s). The dedicated MSVC `/analyze` Release build completed. It no longer reported the previous 53 KiB history-copy warnings or the 117,168-byte stop-export frame. At that stage C6262 still reported 25,788 bytes in `encode_adaptive_loop` and 24,332 bytes in `encode_loop`; these findings were subsequently removed by moving the policy state into the controller. The build also reported C4324 for intentionally cache-line-aligned bounded queues and other pre-existing findings. Full build output is preserved at `C:\Users\Admin\AppData\Local\ScreenRecorderBuilds\cpp23-msvc-analyze-stackfix2.log`.

At that checkpoint the test count was 516/516 in both configurations. The work did not establish hardware recording performance or battery improvements; the microphone/camera hardware acceptance and controlled power-transition benchmarks remain pending.

### Follow-up: startup and analyzer warning corrections

The GUI entry point now checks `CoInitializeEx` and reports its HRESULT before exiting if COM initialization fails, rather than continuing without a required apartment. The `wWinMain` definition now matches the Windows SDK SAL annotations. The timer-arm test hook is compiled into the `SetWaitableTimerEx` expression only in test-hook builds, avoiding a constant-expression analyzer warning in production while retaining the injected failure behavior in tests. The encoder diagnostic path now checks `StringFromGUID2` and leaves the initialized empty fallback string on conversion failure.

At that checkpoint, full checked-in preset builds and CTest runs passed Debug 516/516 (55.74 s) and Release 516/516 (45.07 s). A production-target MSVC `/analyze` Release rebuild completed without the prior `CoInitializeEx`, `wWinMain` SAL, timer C6239, or encoder `StringFromGUID2` findings. It still reported the two worker stack frames, which are removed in the follow-up below. The complete production analyzer log is `C:\Users\Admin\AppData\Local\ScreenRecorderBuilds\cpp23-msvc-analyze-final3.log`. Analyzer findings in test-only helpers and third-party GoogleTest code are outside this production-target pass and remain separate cleanup items.

The recovery-test temporary-directory helper now checks `GetTempPathW`, `CoCreateGuid`, and `StringFromGUID2` and throws a clear setup error if any fails. Its focused tests pass 9/9 in both Debug and Release. This removes silent invalid-path setup behavior; it does not change the recovery implementation.

The Release CPack ZIP was generated and inspected. It contains only `ScreenRecorder.exe`, `README.md`, and `LICENSE`, matching the existing portable package rules; the ZIP was removed from the worktree after inspection. The Microsoft v14 Redistributable remains an explicit external prerequisite and is not bundled.

### Follow-up: remove audio-loss policy worker stack frames

The two remaining C6262 encode-loop warnings came from the microphone and loopback `AudioMixerLossPolicy` objects. Their bounded 5-second rings now live in `SessionController` storage, are reset at the start of each encode-thread run, and are reused by CFR or adaptive encoding. This avoids a per-recording heap allocation and removes the policy arrays from both worker stack frames without changing the loss threshold or rolling-window semantics. A regression test verifies that reset clears a latched policy and starts a fresh window.

After this change, full C++23 preset builds and CTest passed Debug 517/517 (60.04 s) and Release 517/517 (45.13 s). The production-target MSVC `/analyze` Release build completed with no C6262 findings in either encode loop. Intentional bounded-queue alignment C4324 warnings remain. Analyzer output is preserved at `C:\Users\Admin\AppData\Local\ScreenRecorderBuilds\cpp23-msvc-analyze-policyheap.log`.

### Follow-up: enforce the validated local CMake version

A fresh shell resolved CMake 4.4.4 from PATH even though the validated 4.5.1 installation and generated build cache were present. CI already downloads CMake 4.5.1 and verifies its SHA-256; the local preset and top-level minimum previously allowed the older executable to be selected. The preset and project now require 4.5.1, and `build.bat` prefers the standard per-user 4.5.1 CMake/CTest pair. README requirements and this file's source inventory now match the enforced version. Configure and test presets reject older CMake/CTest versions instead of silently using a different toolchain.

The local wrapper selected CMake 4.5.1 and CTest 4.5.1, and configure completed with Visual Studio 2026, MSVC 14.52 and Windows SDK 10.0.26100.0. Full preset builds and CTest passed Debug 517/517 (156.13 s) and Release 517/517 (52.40 s). The separate build/analyzer warnings remain the intentional bounded-queue alignment C4324 diagnostics; no C6262 encode-loop warning is present.

Build/test logs are stored outside the repository under:
`C:\Users\Admin\AppData\Local\ScreenRecorderBuilds\cpp23-postreview-logs`; analyzer build output is under `C:\Users\Admin\AppData\Local\ScreenRecorderBuilds\cpp23-msvc-analyze.log`.

## C++23 adoption decisions

- **Adopted:** `std::expected<void, std::error_code>` for storage directory configuration. It carries the native filesystem error through the return contract and is used only during setup/settings changes.
- **Retained:** existing HRESULT/COM return conventions at Windows API boundaries; they remain the correct native contract.
- **Not adopted:** `std::move_only_function` because the reviewed callbacks do not demonstrate a needed move-only callable ownership contract. Replacing `std::function` mechanically would increase review surface without improving hot-path performance.
- **Not adopted:** modules, `mdspan`, ranges rewrites, `std::print`, stacktraces, coroutine conversions, and C++26/latest modes. No demonstrated local need compensates for compatibility and maintenance cost.
- **Not changed:** compiler optimization flags. The project retains `/W4`, `/utf-8`, `/permissive-`, `/Zc:__cplusplus`, `/EHsc` and existing per-configuration optimization behavior. No LTCG, forced ISA or unsafe floating point options were added.

## Rollback and next steps

The standard/toolchain and typed-error changes are in separate logical commits. Revert the relevant migration commits to restore the C++20 Windows baseline; the independent Fedora project was not changed. Keep this branch unmerged until it is reviewed. Re-enable hosted CI separately if desired, then validate the pinned Windows image. Next, migrate the CI runner and generator when CMake supports Visual Studio 2027, and evaluate further C++23 APIs only at concrete non-hot-path sites with focused tests. Hardware performance measurements are still required before making any efficiency claim.
