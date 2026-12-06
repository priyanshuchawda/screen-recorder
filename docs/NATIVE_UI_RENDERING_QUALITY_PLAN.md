# Native UI Rendering Quality Plan

- **Status:** DPI implementation and 125% comparison complete; broader display/hardware validation pending
- **Audit date:** 2026-12-06
- **Audited UI source:** `8c8b72d` (`feat/native-ui-modernization`), integrated on the C++23 baseline `43ae668`
- **Scope:** Windows UI sharpness, DPI correctness, text and shape rendering. The recording pipeline is out of scope.

## Executive decision

Keep the existing C++23 Win32 application and recording engine. Fix and verify DPI awareness first. Recheck the UI using GDI after that correction before deciding whether to migrate any drawing. If a visible rendering problem remains on the target display, prototype DirectWrite for text and Direct2D for owner-drawn surfaces in a small, reversible slice.

Do not migrate to WinUI 3, Qt, Skia, Electron, or a browser-based UI as part of this work. Do not assume that Direct2D will make the app sharper or more efficient by itself; compare actual screenshots and resource use before expanding its use.

## 1. Verified repository and executable baseline

The Windows app now builds as C++23 on the merged toolchain baseline. The main window and camera overlay use HWNDs and native window messages. Several controls are owner-drawn. The current drawing implementation uses GDI, including `HDC`, brushes, pens, `DrawTextW`, `RoundRect`, and `CreateFontW`. Fonts include Segoe UI and Cascadia Mono with ClearType quality requested. The settings dialog also uses GDI. The camera preview has its own GDI drawing path.

The app is **not currently using** WinUI/XAML, Qt, Direct2D, DirectWrite, or Skia for its UI. The existing D3D11, DXGI, Media Foundation, and WASAPI libraries belong to capture, encoding, and audio paths; they are not evidence of GPU-rendered UI.

The source already contains `GetDpiForWindow()` calls and `WM_DPICHANGED` handlers in the main window, settings dialog, and camera overlay. Those handlers are useful, but do not by themselves make the process DPI-aware.

Before this change, the Release executable's embedded manifest was extracted with `mt.exe`. It contained an `asInvoker` execution level and **no DPI-awareness entry**. `SetProcessDpiAwarenessContext()` was used in selected test/benchmark tools, but not in the app startup path. A live pre-change `ScreenRecorderUiSmoke.exe` window reported DPI-awareness enum `0` (DPI-unaware) and 96 DPI.

The Windows session is Windows 11 build 26300 at 1920×1080 and 60 Hz. An earlier shell query returned 96 DPI because that PowerShell process was DPI-unaware; the recorder HWND later reported 120 DPI (125%) under Per-Monitor V2. The HWND query is the relevant scale for the app. This does not establish behavior on other monitors or explain every rescaled chat screenshot.

### What the evidence means

Microsoft documents that a DPI-unaware desktop app is treated as 96 DPI and bitmap-stretched on a display above 96 DPI. The pre-change manifest and live smoke-window query confirmed that earlier build was DPI-unaware, so high-DPI bitmap scaling was a concrete compatibility risk.

The provided screenshot may also be softened by capture, upload, or display resizing. A native-pixel PrintWindow capture of the Release smoke app at the actual 120-DPI/125% monitor scale is clear, so there is no remaining measured GDI sharpness problem in this tested case.

GDI with ClearType can render crisp text. Direct2D and DirectWrite provide modern geometry and text APIs, but they do not correct a missing DPI contract by themselves. Direct2D can use hardware acceleration, but actual hardware use and any CPU, GPU, battery, or latency effect must be measured on the target machine.

## 2. UI technology decision

| Layer | Current implementation | Plan |
| --- | --- | --- |
| Application/windowing | C++23, Win32 HWNDs and messages | Keep |
| Controls | Native child HWNDs, several owner-drawn | Keep initially; preserve keyboard and accessibility behavior |
| Main/settings/overlay drawing | GDI and custom draw helpers | Keep as the DPI-corrected comparison baseline |
| Fonts | Segoe UI and Cascadia Mono via `CreateFontW` | GDI is sharp in the current native 125% capture; consider DirectWrite only if a later target case shows a concrete defect |
| Optional 2D rendering | Not currently used by the UI | Small Direct2D pilot for selected owner-drawn surfaces if GDI remains a demonstrated limitation |
| Recording | Existing WGC, D3D11, Quick Sync/Media Foundation, WASAPI | No changes in this plan |

Segoe UI Variable and Segoe Fluent Icons are Windows resources, not reasons to add a UI framework. Check font availability and the app's supported Windows versions before relying on them. Microsoft notes that Segoe Fluent Icons is not included by default on Windows 10; therefore the app must retain a fallback or use embedded/vector-path icons if Windows 10 remains supported. Do not ship a Microsoft font without reviewing its distribution terms.

## 3. Staged work

### UI-R0 — Reproducible visual baseline

Before changing the renderer, capture the same idle and active UI states from the actual Release executable. Save lossless screenshots at native pixel size; do not compare screenshots displayed at different zoom levels. Record Windows build, monitor resolution, display scale, `GetDpiForWindow`, `GetWindowDpiAwarenessContext`, executable hash, and whether the app is on the primary display.

Capture at 100%, 125%, and 150% when those display settings are available. Include text, timer, buttons, path, diagnostics, camera overlay, and settings dialog. Keep these artifacts outside production source and label measured results with the exact executable build.

### UI-R1 — DPI-awareness audit and migration

1. Inventory all top-level windows, child controls, tooltips, fonts, icons, saved window positions, hit tests, minimum sizes, and screen-coordinate API calls.
2. Convert layout constants to a consistent 96-DPI DIP model. Audit calls such as `GetSystemMetrics` and `AdjustWindowRectEx`; use DPI-aware variants where needed.
3. Add an application manifest DPI declaration, with Per-Monitor V2 as the target and an appropriate fallback for supported Windows versions. Prefer the manifest as the process default; do not add a late `SetProcessDpiAwarenessContext()` call alongside it.
4. Revisit the main window, settings dialog, and camera overlay during initial creation and `WM_DPICHANGED`. Recreate DPI-dependent fonts, icon assets, geometry, and cached resources; honor the suggested window rectangle.
5. Test at 100%, 125%, 150%, 175%, and 200%, and move windows between monitors with different scale factors. Check clipping, hit targets, window bounds, drag/resize, and saved/restored geometry.

The source-level layout audit is complete for the main window, settings dialog, and camera overlay. The app now declares Per-Monitor V2 in its embedded manifest, and the smoke driver asserts the actual HWND context. The main window is sized from its own HWND DPI after creation; the camera overlay resize hit area also scales with DPI. Validation passed on this machine's 120-DPI/125% monitor. Other scale factors and mixed-DPI monitor movement remain pending.

### UI-R2 — Corrected GDI comparison

Rebuild and repeat UI-R0 after the DPI migration while retaining the current GDI renderer. This isolates the effect of correct DPI rendering from a graphics-API rewrite. Review font size/weight, ClearType on opaque surfaces, control bounds, and icon dimensions. The current native-pixel capture at 125% is sharp; retain GDI for that surface unless another target display shows a remaining defect.

### UI-R3 — DirectWrite text prototype

If text remains visibly soft or inconsistent in native-resolution captures, build a small A/B prototype for the timer and one metadata line. Compare GDI and DirectWrite using the same content, DIP sizes, weights, and colors. Cache text formats/layouts, choose text antialiasing based on whether the surface is opaque or transparent, and handle DPI changes by rebuilding DPI-dependent text resources.

Do not infer that ClearType color fringes in a scaled screenshot are a rendering defect. Inspect native pixels on the target display and distinguish text antialiasing from resampling by the screenshot path.

### UI-R4 — Direct2D surface prototype

Only if rounded geometry remains a demonstrated quality problem, prototype Direct2D for one owner-drawn area (for example, the status badge or action buttons). Keep the Win32 HWND/control and its command/accessibility behavior. Render in response to invalidation, resize the target on `WM_SIZE`, and recreate device-dependent resources after target/device loss. Keep the UI renderer isolated from the recorder's capture/encoding D3D device unless a measured requirement justifies sharing.

Compare the GDI and Direct2D paths for pixel quality, UI responsiveness, idle CPU, process CPU while recording, private memory, GPU activity, startup time, and failure recovery. Direct2D's hardware acceleration is a capability, not a guaranteed performance result on every driver/session.

### UI-R5 — Adopt only measured improvements

Keep a renderer only when it visibly improves the same target scenario and passes the DPI, interaction, accessibility, and resource checks. Extend a successful prototype incrementally to settings or camera UI. Keep the ordinary recording path event-driven; do not add a continuously rendering UI loop.

## 4. Validation and exit gates

- **DPI correctness:** process and window awareness are queried at runtime; app windows render at their target DPI without Windows bitmap virtualization.
- **Scale coverage:** 100%, 125%, 150%, 175%, and 200% where available; launch at each scale, change scale, and move between mixed-DPI monitors.
- **Layout:** no clipped text/icons, overlapping controls, broken hit targets, or off-screen dialogs; drag, resize, minimize, restore, and saved geometry work.
- **Visual comparison:** same build, content, monitor, scaling, and capture method; 1:1 lossless crops for text, geometry, and icons.
- **UI behavior:** keyboard focus, tooltips, screen-reader names, high contrast, recording state transitions, and camera controls still work.
- **Resource impact:** compare CPU, private memory, GDI object count, UI GPU activity, startup, and idle behavior before/after. Proposed budgets such as +0.5 percentage points CPU and +10 MiB UI-only memory are starting targets, not measured facts or pass criteria until a repeatable baseline and noise range are recorded.
- **Recording regression:** after the UI-only checks pass, run matched short recording checks and compare frame deadlines, encoder/writer results, decode, and A/V behavior. Do not use a UI rendering change to alter recorder scheduling or power policy.

## 5. Current status and remaining acceptance

The app and smoke executable embed the DPI manifest. Debug and Release regression suites passed at 531/531 each; the Release desktop UI smoke passed, verified the main HWND as Per-Monitor V2, and completed two synthetic start/pause/resume/stop sessions. Both generated MP4s passed FFmpeg full decode. The test helper also needs Per-Monitor V2 so its virtual-desktop cover uses physical coordinates.

The available display reports 120 DPI (125%) through the recorder HWND. The implementation and GDI comparison are complete for this display. No further local software-only check can establish rendering at 100%, 150%, 175%, or 200%, or behavior while moving between monitors with different scales. Do not change display settings remotely. On another available scale, capture the same window at native resolution and check layout, hit targets, saved geometry, and rendering. Keep GDI if it remains crisp; prototype DirectWrite or Direct2D only if that comparison reveals a specific defect. No renderer migration or graphics dependency has been added.

## 6. Official references

- [High DPI Desktop Application Development on Windows](https://learn.microsoft.com/en-us/windows/win32/hidpi/high-dpi-desktop-application-development-on-windows) — DPI awareness modes, bitmap virtualization, migration and mixed-DPI testing.
- [SetProcessDpiAwarenessContext](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setprocessdpiawarenesscontext) — Microsoft recommends declaring process-default awareness in the manifest and setting it before DPI-dependent APIs if using the API.
- [WM_DPICHANGED](https://learn.microsoft.com/en-us/windows/win32/hidpi/wm-dpichanged) — DPI change notification and suggested rectangle.
- [Direct2D](https://learn.microsoft.com/en-us/windows/win32/direct2d/direct2d-portal) — 2D geometry, bitmap, and text rendering; GDI and Direct3D interoperability.
- [DirectWrite](https://learn.microsoft.com/en-us/windows/win32/directwrite/direct-write-portal) — text layout, ClearType, Unicode, and Direct2D integration.
- [Typography in Windows](https://learn.microsoft.com/en-us/windows/apps/design/signature-experiences/typography) — Windows typography and Segoe UI Variable guidance.
- [Segoe Fluent Icons](https://learn.microsoft.com/en-us/windows/apps/design/iconography/segoe-fluent-icons-font) — icon font guidance and availability caveats.
- [Modernize existing desktop apps](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/) — Microsoft recommends WinUI 3 for a full UI-layer modernization, while existing Win32 applications can add Windows features incrementally without replacing their UI framework.
- [Choose a Windows App SDK migration path](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/migrate-to-windows-app-sdk/migration-decision-guide) — options for keeping an existing framework, adopting selected SDK features, or migrating UI.
- [Host WinUI controls with XAML Islands](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/host-controls-existing-desktop-apps) — embedding WinUI controls in an existing desktop application.
- [Windows App SDK downloads](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/downloads) — release channel and deployment downloads. Checked 2026-12-06: 2.7.0 is listed as the latest stable version (released 2026-11-17); 2.7.1-experimental is not a production selection.
- [Windows App SDK release channels](https://learn.microsoft.com/en-us/windows/apps/windows-app-sdk/release-channels) — support status and servicing lifecycle.

## Work log

### 2026-12-06 — initial source and binary audit

- Confirmed GDI-based owner drawing and no Direct2D/DirectWrite UI implementation in the audited branch.
- Extracted the Release app manifest; no DPI-awareness declaration was present.
- Queried a live UI smoke window: awareness `DPI_AWARENESS_UNAWARE`, window DPI 96.
- Queried environment from an unaware PowerShell process: Windows 11 build 26300, 1920×1080 at 60 Hz, and virtualized DPI 96. This did not represent the target app's monitor DPI.
- Conclusion at the time: high-DPI environments were at risk of OS bitmap stretching. The app's later per-monitor-aware smoke query measured 120 DPI (125%).
- No production renderer, DPI settings, Windows display settings, or recording code were changed for this audit.

### 2026-12-06 — Per-Monitor V2 DPI implementation and smoke validation

- Added `src/app/app-dpi.manifest` and embedded it into the production app, desktop UI smoke app, performance app, and smoke driver using the MSVC linker manifest-input option.
- Scaled the initial main-window dimensions from `GetDpiForWindow()` after creation; DPI-dependent layout and fonts are refreshed in the existing main, settings, and overlay `WM_DPICHANGED` paths. Small window icons use `GetSystemMetricsForDpi()`.
- The live smoke report returned `window_dpi_awareness=2`, `per_monitor_v2=1`, and `window_dpi=120` for the recorder HWND. The earlier shell's 96-DPI value was virtualized because that querying process was DPI-unaware.
- Debug CTest: 531/531 passed. Release CTest: 531/531 passed.
- Release UI smoke: passed, including synthetic cover, camera and diagnostics controls, and two recording sessions with pause/resume. Camera and audio hardware were disabled in this smoke build.
- Both smoke MP4 files fully decoded with FFmpeg 9.1 (1280x720 H.264 plus AAC, about 3.0s and 5.0s); these are UI smoke artifacts, not camera or hardware acceptance evidence.
- The first 125% smoke exposed that the initial 560x440 physical size was too small; the fix sizes the window to 700x550 physical pixels from the actual 120-DPI HWND. The final smoke verifies both dimensions.
- A native-pixel PrintWindow capture in a Per-Monitor V2 thread at 125% showed clear GDI text and controls. Other display scales and mixed-DPI moves remain untested. No Direct2D/DirectWrite renderer changes were made.
- The smoke's default FFmpeg null-output decode emitted one equal-DTS warning. Source video packet DTS and decoded best-effort PTS were strictly increasing (153 packets/frames); stream-copy to null and `-fps_mode passthrough -f framemd5` completed without warnings. The warning was isolated to FFmpeg's default null-output frame-sync path, not the MP4's packet timeline.

### 2026-12-06 — final Debug/Release verification

- Re-ran Debug and Release CTest on the pushed UI branch tip `af514777cbd8a526fbdead4a26b8a2bc4fd9d397`: 531/531 passed in each configuration.
- The Release UI smoke and both output decodes passed on the same source revision. The smoke build intentionally disabled physical camera and audio capture.
- Updated the existing desktop shortcut to the branch's Release executable. The previous executable was not overwritten and remains available at its original path.
- No Direct2D or DirectWrite code was introduced: the native-pixel GDI capture was sharp at the tested 125% scale, so there was no measured defect to justify adding a second renderer.
- Physical webcam/audio acceptance and the remaining scale/mixed-monitor matrix are still pending; no hardware validation is claimed.

### 2026-12-06 — compact status badge and framework decision refresh

- Latest Microsoft guidance was checked against the live Learn pages. Microsoft recommends WinUI 3 when replacing/fully modernizing the UI layer; it also supports incremental modernization of an existing Win32 application. XAML Islands are an option for selected embedded surfaces, with Windows App SDK/runtime and dispatcher integration to evaluate. The stable download page lists Windows App SDK 2.7.0; no SDK dependency was added.
- Decision: keep the current Win32/GDI UI while the measured 125% native capture remains sharp. Do not add Direct2D/DirectWrite or WinUI 3 solely as a presumed sharpness/performance fix. If the product chooses a full UI-framework migration, prototype WinUI 3 separately and compare deployment/runtime footprint, startup, memory, accessibility, integration, and recording regressions before adopting it.
- Tightened the main status badge to its measured text width (with a minimum and available-width clamp) instead of stretching it across the center column. Added a pure geometry regression test in `tests/unit/test_ui_theme.cpp`.
- Full Debug and Release CTest: 532/532 passed each. Release desktop UI smoke passed at 125% DPI and completed two synthetic start/pause/resume/stop sessions. The two generated MP4 files both passed separate FFmpeg video and audio decode checks. Smoke disables physical camera and audio capture; this is not hardware acceptance.
- One existing MSVC C4324 alignment warning remains in `BoundedQueue` instantiations; this UI change did not introduce it. Other display scales, mixed-DPI movement, physical webcam/audio validation, and the rendering-framework prototype remain pending/conditional.

### 2026-12-06 — WinUI 3 C++ feasibility check

- Rechecked the framework choice against Microsoft's current Windows App SDK 2.7.0 stable release and the Windows App SDK migration guidance. WinUI 3 remains a reasonable option for a full XAML UI redesign, but it introduces Windows App SDK runtime/deployment and C++/WinRT project integration that the existing Win32 application does not have.
- Installed Visual Studio's C++ Windows App SDK support component and Windows App Development CLI 0.8.0, then generated an isolated C++/WinRT WinUI blank-app shell and replaced its sample XAML with the proposed Screen Recorder visual direction. No recording engine source or production project settings were changed.
- The isolated shell did not reach a successful build. Its generated MIDL step could not resolve `Microsoft.UI.Xaml.Window` (`MIDL2011`). Adding the locally cached `Microsoft.WindowsAppSDK.WinUI` 2.7.0 package and hand-authored metadata references did not produce a valid build; subsequent attempts reported unresolved transitive Windows App SDK metadata or `MIDL9008`. The temporary prototype was removed rather than leaving a broken project in the repository.
- This is evidence that the attempted project-generation/build wiring is incomplete, not evidence that WinUI 3 itself is incompatible with C++. Do not adopt the framework or claim visual migration complete until a clean official C++ template build, runtime launch, package/deployment measurement, and recorder integration proof pass.
- The production decision remains unchanged: preserve the validated C++23/Win32/GDI UI and Per-Monitor V2 DPI implementation. A Direct2D/DirectWrite pilot is also still pending; the measured 125% GDI capture is sharp, so there is no demonstrated renderer defect or performance basis for replacing GDI yet. The full visual redesign shown in the mockups is not integrated into the production application.
- Re-ran the existing suite after the isolated experiment: Debug CTest 532/532 passed (62.82 s); Release CTest 532/532 passed (54.24 s). No source or test changes were made by the experiment.

### 2026-12-06 — isolated Direct2D/DirectWrite status-pill comparison

- Added `src/app/d2d_status_pill.{h,cpp}` as an opt-in, local UI smoke pilot. Only `ScreenRecorderUiSmoke` compiles the new renderer and links `d2d1`/`dwrite`; the normal `ScreenRecorder` executable and its GDI status pill are unchanged. The D2D helper falls back to the existing GDI rendering if factory, layout, brush, target, or draw setup fails.
- Built the pilot target in Debug and Release with MSVC 19.52 / Visual Studio 2026 and Windows SDK 10.0.26100.0, using the project-local CMake 4.5.1 installation. The locally installed CMake archive SHA-256 matched Kitware's published release hash; the global CMake installation was not changed.
- The first screenshot attempt used a DPI-unaware PowerShell capture thread and produced a virtualized 560x440 bitmap; it is not valid native-pixel A/B evidence. Repeated the comparison with the capture thread explicitly set to Per-Monitor V2: both lossless `PrintWindow` captures are 700x550 at HWND DPI 120. The D2D pill has a subtly smoother outline and slightly wider geometry; the rest of the UI is unchanged GDI. Whole-window mean absolute pixel difference is 0.144/255 per channel, and the 150x55 pill crop is 6.71/255. This is a limited visual delta, not evidence of a material overall improvement. No CPU, memory, GPU, startup, or battery comparison was performed.
- Native-pixel Release captures: `%TEMP%\\screen-recorder-d2d-status-125.png` and `%TEMP%\\screen-recorder-gdi-status-125.png`. The former virtualized screenshot is retained only as a diagnostic artifact and must not be used as the comparison result. This validates only the isolated smoke surface at 125%, not all app states, other scales, accessibility, camera controls, or recording behavior.
- With the D2D pilot enabled, full CTest passed in Debug (532/532, 59.94 s) and Release (532/532, 49.39 s). The smoke executable built successfully in both configurations. Existing MSVC warning status is unchanged.
- Decision: keep this as an isolated smoke-only comparison and do not adopt Direct2D/DirectWrite in production yet. The measured gain is too small to justify carrying a second rendering path without broader DPI, interaction, accessibility, and resource evidence. The CMake option `SCREEN_RECORDER_ENABLE_D2D_UI_PILOT` defaults OFF; when enabled it adds Direct2D/DirectWrite only to `ScreenRecorderUiSmoke`. The D2D source is excluded from the recursively collected production application source list. The C++23/Win32/GDI production UI and prior Per-Monitor V2 implementation remain the baseline; the full mockup redesign remains future work.
- Fixed the Diagnostics expansion geometry so the output-folder, settings, quality, and Diagnostics controls stay in place while the window grows below them. Added a desktop smoke assertion that the folder path's client-relative Y position is unchanged after expand and collapse. A fresh 700x775 Per-Monitor V2 screenshot shows the cards fit without the previous oversized gap. With the pilot option OFF (the default), Debug and Release CTest passed 532/532 each (52.88 s and 46.81 s). The Release desktop UI smoke passed at 125% DPI, verified the anchored diagnostics grid, completed two synthetic recording sessions, and both MP4s passed separate full video and audio decodes. Hardware camera/audio were disabled in the smoke build.
- Refined the main profile line from heavy 16-DIP Cascadia Mono with raw dimensions to normal 14-DIP Segoe UI, formatted as `720p · 30 fps · 5.0 Mbps · HQ`; diagnostics values remain monospaced. Added a desktop smoke assertion for the compact profile format. Native-pixel 700x550 capture at 120 DPI confirmed alignment and legibility.
- After the typography change, Debug and Release CTest passed 532/532 (73.05 s and 61.07 s). The Release desktop UI smoke verified Per-Monitor V2 at 120 DPI, expected window size, camera control presence, compact profile text, diagnostics layout, and two start/pause/resume/stop sessions; camera/audio capture remain disabled in this smoke executable. Both MP4s fully decoded.
- The plain decode-to-null verification command emitted an equal-DTS warning. Investigation of these exact outputs found strictly increasing video/audio packet DTS and PTS and strictly increasing decoded video `best_effort_timestamp_time` and `pkt_dts_time` (152/236 packets in the first file, 91/141 in the second). FFmpeg's decoded null-output path quantized the post-transition timestamps to a coarse default time base; using `-enc_time_base:v 1:1000000` or the `framemd5` output path completed without that warning. No MP4 timestamp defect was found in these two smoke files.

### 2026-12-06 — resolution selector dropdown

- Replaced the cyclic resolution button with a native Win32 popup menu listing 360p, 480p, 720p, and 1080p at the configured frame rate. The current resolution is checked; selection persists through the existing settings/profile path, and Escape/cancel leaves settings unchanged. Added a chevron, wider hit target, and tooltip while retaining the existing GDI/native control stack.
- Extended the desktop UI smoke driver to open/cancel the menu and select an alternate resolution, verify the button and profile update, then restore the original resolution before recording. The smoke build skips persisting that temporary selection. Release smoke passed at Per-Monitor V2 120 DPI, verified the selector and diagnostics layout, and completed two synthetic recording sessions. Both generated H.264/AAC MP4 files fully decoded (about 5.02 s and 3.00 s).
- Final full CTest after the destination-row change: Debug 532/532 (54.14 s), Release 532/532 (47.05 s). The previously flagged status-pill test passed in both final runs. The isolated Direct2D pilot remains disabled by default.
- Physical camera/audio remain disabled in this UI smoke. No camera hardware acceptance is claimed. No production rendering framework migration was made.
- Added a muted `Save recordings to` caption above the existing clickable full path, preserving exact custom-folder visibility, path tooltips, click-to-open behavior, and the anchored layout when diagnostics expands. The desktop smoke checks the caption and verifies it stays aligned with the path row. A Per-Monitor V2 `PrintWindow` capture at 120 DPI (700x550) was visually inspected; the row fits without changing the window size.
- Final Release smoke passed the profile-selection round trip, caption, diagnostics, and two synthetic recording sessions. Both MP4s decoded through FFmpeg framemd5 with no warnings; packet DTS was nondecreasing across 388 packets in the first file and 230 in the second. The default decode-to-null path emitted its known equal-DTS warning, so packet checks and passthrough framemd5 were used to validate these files. Camera/audio capture was disabled in the smoke build.

### 2026-12-06 — dark staged resolution picker in Settings

- Replaced the bright native resolution combo-box field in Settings with a dark, DPI-scaled owner-drawn button and a popup list of the same supported resolutions. The selected value remains in the settings draft and is committed only by the existing OK action; Cancel discards it.
- Removed the obsolete combo-box owner-draw and measure-item handling. Shortened the resolution helper copy so it fits the available space at the tested 125% scale.
- Added a desktop UI smoke check that opens Settings, changes draft controls, cancels, and verifies the main-window profile and resolution remain unchanged.
- MSVC Debug and Release builds for the app and smoke targets succeeded. Full CTest passed 532/532 in Debug (48.20 s) and 532/532 in Release (49.73 s).
- Release desktop UI smoke passed at Per-Monitor V2 120 DPI with Settings cancel, resolution selection round-trip, layout, and two synthetic start/pause/resume/stop sessions. Both generated H.264/AAC MP4s decoded through FFmpeg framemd5 without warnings. Physical camera/audio were disabled in the smoke build.
- The production renderer remains Win32/GDI. The picker improves dark-theme consistency; it does not establish a need for Direct2D/DirectWrite or WinUI 3. Hardware camera/audio checks and other DPI/mixed-monitor configurations remain pending.

### 2026-12-06 — destination row, browse affordance, and CMake 4.5.1 validation

- Reworked the main-window destination section into a compact folder-icon caption, ellipsized destination directory, and small chevron browse button. Clicking the path opens the configured directory; the chevron invokes the folder picker. The UI now shows the save directory consistently instead of changing to the previous recording filename. The tooltip retains the complete destination path.
- Expanded the resolution selector across the row, added a display glyph, and aligned a settings icon button at its right. Main-window and Settings resolution choices use the same dark owner-drawn popup styling, including selection state, hover, keyboard focus, and DPI-scaled sizing.
- Moved the Windows folder picker to a short-lived STA worker because the app UI thread is initialized as MTA. The UI thread continues pumping messages while the modal dialog is active; the dialog uses the current directory as its starting location and returns the selected path to the existing settings/storage path.
- Updated the smoke driver to check the folder glyph, caption, path truncation, browse control, row geometry and menu round-trip. Its synthetic-cover pixel assertion now tolerates up to 32 RGB levels of compositor/display color transformation per channel while still checking 25 points across the full virtual desktop. The initial exact-color assertion failed on this display even though the HWND covered the desktop; Debug and Release reruns passed.
- Installed portable CMake 4.5.1 under the user-local Programs directory after checking the repository preset requirement; verified the archive against Kitware's published SHA-256. No system PATH or Visual Studio installation was changed. The clean build used Visual Studio 18 / MSVC 19.52.37029 (toolset 14.52.37025) and Windows SDK 10.0.26100.0.
- Clean CMake 4.5.1 Debug and Release builds completed; CTest passed 532/532 in each configuration (Debug 60.66 s; Release 50.31 s). The Debug and Release desktop smoke checks passed at Per-Monitor V2, 120 DPI, 700x550, exercising resolution selection/restoration, Settings and folder-picker cancel, diagnostics layout, and two start/pause/resume/stop sessions.
- Both Release smoke recordings decoded without FFmpeg errors. H.264 video packet DTS was strictly increasing and PTS nondecreasing (151 and 91 packets); AAC packet DTS was strictly increasing and PTS nondecreasing (235 and 141 packets). Durations were about 5.02 s and 3.03 s. This validates the synthetic recorder smoke path, not physical camera or audio input.
- Captured and visually inspected the idle UI at native Per-Monitor V2 120-DPI sizing: `C:\Users\Admin\AppData\Local\Temp\screen-recorder-cpp23-final-ui.png`. The destination row and full-width quality selector fit without clipping. The production renderer remains Win32/GDI; no Direct2D, DirectWrite, WinUI, or new runtime dependency was introduced. Validate other monitor scales and physical camera/audio separately.
