# Native UI Rendering Quality Plan

- **Status:** research baseline and implementation plan
- **Audit date:** 2026-12-06
- **Audited branch head:** `14ca49e` (`feat/native-ui-modernization`)
- **Scope:** Windows UI sharpness, DPI correctness, text and shape rendering. The recording pipeline is out of scope.

## Executive decision

Keep the existing C++20 Win32 application and recording engine. Fix and verify DPI awareness first. Recheck the UI using GDI after that correction before deciding whether to migrate any drawing. If a visible rendering problem remains, prototype DirectWrite for text and Direct2D for owner-drawn surfaces in a small, reversible slice.

Do not migrate to WinUI 3, Qt, Skia, Electron, or a browser-based UI as part of this work. Do not assume that Direct2D will make the app sharper or more efficient by itself; compare actual screenshots and resource use before expanding its use.

## 1. Verified repository and executable baseline

The Windows app is a C++20 Win32 program. The main window and camera overlay use HWNDs and native window messages. Several controls are owner-drawn. The current drawing implementation uses GDI, including `HDC`, brushes, pens, `DrawTextW`, `RoundRect`, and `CreateFontW`. Fonts include Segoe UI and Cascadia Mono with ClearType quality requested. The settings dialog also uses GDI. The camera preview has its own GDI drawing path.

The app is **not currently using** WinUI/XAML, Qt, Direct2D, DirectWrite, or Skia for its UI. The existing D3D11, DXGI, Media Foundation, and WASAPI libraries belong to capture, encoding, and audio paths; they are not evidence of GPU-rendered UI.

The source already contains `GetDpiForWindow()` calls and `WM_DPICHANGED` handlers in the main window, settings dialog, and camera overlay. Those handlers are useful, but do not by themselves make the process DPI-aware.

The Release executable's embedded manifest was extracted with `mt.exe`. It contains an `asInvoker` execution level and **no DPI-awareness entry**. `SetProcessDpiAwarenessContext()` is used in selected test/benchmark tools, but not in the app startup path. A live `ScreenRecorderUiSmoke.exe` window reported DPI-awareness enum `0` (DPI-unaware) and 96 DPI.

The current Windows session reports Windows 11 build 26300, a 1920×1080 display at 60 Hz, and system DPI 96 (100%). This describes the environment available for this audit. It does not establish the scaling used on another Dell display or prove the cause of every attached screenshot's softness.

### What the evidence means

Microsoft documents that a DPI-unaware desktop app is treated as 96 DPI and bitmap-stretched on a display above 96 DPI. The embedded manifest and live smoke-window query confirm that this build is DPI-unaware, so high-DPI bitmap scaling is a concrete compatibility risk.

The provided screenshot may also be softened by capture, upload, or display resizing. Since this audit environment reports 96 DPI, missing DPI awareness alone does not explain blur observed here at 100% scaling. We need a pixel-for-pixel capture from the actual Release executable at the target display scaling before attributing that screenshot's blur to DPI virtualization.

GDI with ClearType can render crisp text. Direct2D and DirectWrite provide modern geometry and text APIs, but they do not correct a missing DPI contract by themselves. Direct2D can use hardware acceleration, but actual hardware use and any CPU, GPU, battery, or latency effect must be measured on the target machine.

## 2. UI technology decision

| Layer | Current implementation | Plan |
| --- | --- | --- |
| Application/windowing | C++20, Win32 HWNDs and messages | Keep |
| Controls | Native child HWNDs, several owner-drawn | Keep initially; preserve keyboard and accessibility behavior |
| Main/settings/overlay drawing | GDI and custom draw helpers | Keep as the DPI-corrected comparison baseline |
| Fonts | Segoe UI and Cascadia Mono via `CreateFontW` | Measure at the correct DPI; consider DirectWrite only if it improves the verified target case |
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

Do not switch on Per-Monitor V2 before the coordinate/API audit. The app currently runs as DPI-unaware, so API values and layout behavior may be virtualized. Enabling awareness changes those coordinate assumptions and can expose clipping or input regressions even though the source already contains DPI helpers.

### UI-R2 — Corrected GDI comparison

Rebuild and repeat UI-R0 after the DPI migration while retaining the current GDI renderer. This isolates the effect of correct DPI rendering from a graphics-API rewrite. Review font size/weight, ClearType on opaque surfaces, control bounds, and icon dimensions. If the UI is sharp at the target scale, retain GDI for that surface.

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

## 5. Next smallest engineering task

Complete UI-R0's executable and monitor-scale evidence, then create a source-level DPI inventory for `main.cpp`, `settings_dialog.cpp`, and `camera_overlay.cpp`. The first implementation change should be the manifest and layout correction only after that inventory identifies the coordinate assumptions to fix and the smoke test can validate them. Keep the GDI renderer unchanged in that change so DPI correctness can be measured independently.

## 6. Official references

- [High DPI Desktop Application Development on Windows](https://learn.microsoft.com/en-us/windows/win32/hidpi/high-dpi-desktop-application-development-on-windows) — DPI awareness modes, bitmap virtualization, migration and mixed-DPI testing.
- [SetProcessDpiAwarenessContext](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setprocessdpiawarenesscontext) — Microsoft recommends declaring process-default awareness in the manifest and setting it before DPI-dependent APIs if using the API.
- [WM_DPICHANGED](https://learn.microsoft.com/en-us/windows/win32/hidpi/wm-dpichanged) — DPI change notification and suggested rectangle.
- [Direct2D](https://learn.microsoft.com/en-us/windows/win32/direct2d/direct2d-portal) — 2D geometry, bitmap, and text rendering; GDI and Direct3D interoperability.
- [DirectWrite](https://learn.microsoft.com/en-us/windows/win32/directwrite/direct-write-portal) — text layout, ClearType, Unicode, and Direct2D integration.
- [Typography in Windows](https://learn.microsoft.com/en-us/windows/apps/design/signature-experiences/typography) — Windows typography and Segoe UI Variable guidance.
- [Segoe Fluent Icons](https://learn.microsoft.com/en-us/windows/apps/design/iconography/segoe-fluent-icons-font) — icon font guidance and availability caveats.

## Work log

### 2026-12-06 — initial source and binary audit

- Confirmed GDI-based owner drawing and no Direct2D/DirectWrite UI implementation in the audited branch.
- Extracted the Release app manifest; no DPI-awareness declaration was present.
- Queried a live UI smoke window: awareness `DPI_AWARENESS_UNAWARE`, window DPI 96.
- Queried current environment: Windows 11 build 26300, 1920×1080 at 60 Hz, system DPI 96.
- Conclusion: high-DPI environments are at risk of OS bitmap stretching. The current 96-DPI session does not establish that this alone caused softness in the submitted screenshot.
- No production renderer, DPI settings, Windows display settings, or recording code were changed for this audit.
