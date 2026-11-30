# M0 — Hardware knowledge and performance lab

M0 runs alongside every recorder phase. Its job is to make measurements and
runtime capability claims traceable to the machine, Windows build, driver and
application build that produced them.

## Evidence rules

- **Runtime observed** means read from the current Windows session/device.
- **Negotiated** means an API or driver accepted the exact requested format or
  configuration.
- **Exercised** means a real recording successfully used that configuration.
- **Vendor specification** is context only; it is not proof that the installed
  driver exposes a feature.
- **Unknown / unavailable** is a valid result. Do not infer a capability from
  a model number or OS version.

Capability records must include a source/status field or an HRESULT where a
query failed. Keep slowly changing inventory separate from dynamic telemetry.
Use the evidence labels **vendor specified**, **runtime observed**,
**negotiated**, **exercised**, and **independently validated**; never promote a
candidate enumeration result to an exercised encoder capability.
Do not log audio endpoint IDs, serial numbers, user names, or other unnecessary
identifiers in shared diagnostics.

## M0.1 capability inventory map

| Area | Runtime source and interpretation | Status |
| --- | --- | --- |
| OS version/build | `RtlGetVersion`; app architecture from pointer size | Implemented and observed by read-only probe |
| SDK and build | Full source SHA, working-tree state, compiler/version, configuration, SDK and target architecture | Refreshed at build time and embedded in app/probes; executable SHA-256 and effective per-translation-unit flags remain benchmark-runner work |
| CI tests | Windows Debug and Release build/test matrix | Added to `.github/workflows/windows-ci.yml`; GitHub execution on the M0 branch remains pending |
| Capture APIs | Runtime API presence checks and actual WGC initialization; never infer support from build number alone | WGC initialization is logged; native interval/timestamps remain per-session evidence |
| CPU model/topology/cache | CPUID brand/vendor and Windows `GetLogicalProcessorInformationEx`; CPU Sets map logical processors to cores and report process allocation | Core/cache/CPU Set mappings observed; Windows efficiency classes are reported without claiming universal P/E labels |
| ISA | CPUID feature bits plus OS-enabled extended state (for AVX-family); distinguish hardware-present from usable-by-process | Implemented and observed by read-only probe |
| Graphics adapter | Actual D3D11 device adapter: DXGI description, LUID and PCI IDs | Implemented and observed by read-only probe |
| Driver/WDDM | Active adapter LUID through DXGI, then `D3DKMTQueryAdapterInfo` for WDDM KMD level and UMD driver version | Implemented in the inventory snapshot |
| Memory budget | `GlobalMemoryStatusEx`; `IDXGIAdapter3::QueryVideoMemoryInfo` | Implemented and observed by read-only probe; values are dynamic snapshots |
| Video processing | `ID3D11VideoProcessorEnumerator` caps and format flags; `Enumerator1::CheckVideoProcessorFormatConversion` checks an explicit format/color-space pair | Query and descriptor configuration logged at processor creation; candidate pair support is not a claim that the pipeline explicitly selected that color space |
| Encoder | Adapter-associated MFT candidates plus exact negotiated input/output profile and selected MFT | Read-only probe matched H.264 and HEVC candidates to this D3D adapter; per-profile negotiation and real frame exercise remain distinct evidence |
| Display | Active source/target modes, signal rate, rotation, output technology/scaling, system DPI, adapter LUID and advanced-color state | Implemented and observed by read-only probe; DPI is system DPI, not per-monitor scaling; HDR state is queried per active target |
| Audio | Per-source endpoint flow/role, initialized shared mix and recording formats, supported engine period range/current engine period, buffer size and successfully queued packet count | Runtime initialization/start status distinguishes unavailable sources from defaults; actual packet cadence is counted in-session |
| Power | `GetSystemPowerStatus`; normalize unknown sentinels and preserve raw values; AC/DC and battery-saver state are separate from the active power plan | Implemented and observed by read-only probe; active scheme and detailed battery telemetry remain an M0 follow-up |

### M0 subphase status (2026-11-29)

| Subphase | Status | Boundary |
| --- | --- | --- |
| M0.1 runtime inventory | Initial implementation verified locally | Adapter-associated encoder candidates are enumerated separately from production selection; not every codec profile has been negotiated/exercised |
| M0.2 measurement integrity/provenance | Partial | Configuration-specific build metadata, tool/executable hashes, typed run schemas, clean-tree identity checks, bounded process timeouts and allowlist exports exist; full ETW correlation and logger queue-loss/truncation accounting remain |
| M0.3 deterministic workloads/runner | Hardware pilot exercised | Separate-process scenes and QPC scheduling exist; the live flash/tone workload uses event-driven WASAPI rendering and passed three 30-second hardware trials. Visual evidence remains GDI paint timing, so content sync is still provisional |
| M0.4 ETW/CPU/GPU profiling | Pending | WPR/WPA/GPUView/VTune workflows are documented; no matched ETW trace analysis has been completed for this build |
| M0.5 power/thermal/storage telemetry | Partial | Power plan, AC/battery and saver status are recorded for benchmark runs; watts, energy, CPU/GPU clocks, thermal flags and disk latency still need sensors/traces |
| M0.6 independent media validation | Initial implementation strengthened | Explicit codec, resolution, duration, FPS and audio expectations; frame cadence, packet/audio gaps, app counters, full decode and SHA-256 are checked; synthetic detector calibration and three clocked-tone hardware trials pass, but compositor timing and source-sync uncertainty remain |
| M0.7 integrated reference baseline | Pending | Establish only after this branch is integrated with M4.1, with clean Release binaries and matched repeated runs |

For H.264/HEVC resolution, frame rate and bitrate combinations, a profile is
**supported** only after successful Media Foundation type negotiation and
initialization. It is **hardware exercised** only after a successful recording
and independent media validation. Store those separately from a transform's
advertised types.

### Verified local snapshot (2026-11-29)

The Release read-only inventory probe ran successfully on the Dell Inspiron
target. Coreinfo 4.02 independently agreed with CPUID family/model/stepping,
the 10-core/12-thread topology, and the P/E-core mapping. The installed WDDM
driver returned adapter-associated H.264 and HEVC MFT candidates for the
selected Iris Xe adapter.

| Runtime observation | Value | Evidence boundary |
| --- | --- | --- |
| OS / SDK / compiler | Windows build 26300 / SDK 10.0.26100.0 / MSVC 19.52.37029.0 | Runtime/build metadata; full source SHA and dirty state are emitted by the probe |
| CPU | i7-1255U; family 6, model 154, stepping 4; 10 physical / 12 logical | CPUID plus Windows topology; Coreinfo cross-check; class 0 had 8 cores and class 1 had 2 |
| Caches | L1/L2/L3 size, associativity and cache-line data returned by Windows | Runtime topology; Coreinfo agrees on the hybrid core/cache mapping |
| GPU | Iris Xe, PCI 8086:46A8, Dell subsystem 1028:0B92, WDDM 3.2, driver 32.0.101.7088 | Active D3D adapter and D3DKMT query; feature level is explicitly the active device level, not the adapter maximum |
| Encoders | Intel Quick Sync H.264 and Intel HEVC candidates, both adapter-associated | MFT enumeration only; this read-only probe does not negotiate every profile or encode a frame |
| Display | Internal 1920×1080, 60.005 Hz, identity rotation, 8 bpc; advanced color supported but disabled | Active QueryDisplayConfig path; system DPI is reported separately from per-monitor scaling |
| Memory and power sample | 16 GiB installed; AC; battery percentage and saver state available; remaining-time sentinel normalized to unavailable | Point-in-time snapshot; no energy-efficiency conclusion follows from this sample |
| Power plan | `powercfg /getactivescheme` returned Power saver | Benchmark runner captures it on every run; the application inventory still does not query the active plan |

The application inventory call is timed before capture/audio engines start and
logs `collection_duration_us`. This measures the query block, not the total
user-visible start latency. A matched benchmark must include both.

### Exploratory video-processor frame-rate descriptor A/B (2026-11-29)

The production path remains zero-initialized. A probe-only environment switch
was used to compare that descriptor with explicit 15/1 input and output rates
on this Intel Iris Xe driver. Both 640×360 H.264/AAC probe recordings started
and stopped successfully; D3D11 enumerator/capability/format-conversion HRESULTs
were successful and matched. The zero-rate run wrote 113 video frames; the
explicit-rate run wrote 112. Both had no video timestamp gaps and FFmpeg
decoded them fully. The media verifier rejected both only for an audio/video
end-duration offset (about 255 ms and 280 ms), which is a separate issue.

This is a small exploratory check, not a controlled performance comparison:
there were only two and three conversion submissions in the sampled window,
the generated desktop was static, and the recordings ran on the M0-only branch.
It shows that the installed driver accepts both descriptor forms; it does not
establish an efficiency or long-term behavior difference. Production behavior
was not changed.

## M0.2 profiling tools on this laptop

| Tool | Local status | Intended evidence |
| --- | --- | --- |
| Windows Performance Recorder (WPR) | Installed (`10.0.26100`); idle at inventory | ETW CPU sampling/scheduling, context switches, disk I/O, memory, power and graphics providers |
| Windows Performance Analyzer (WPA) | Installed with Windows Performance Toolkit | Inspect WPR ETL traces and correlate CPU, I/O, memory and power timelines |
| GPUView | Installed at `C:\Program Files (x86)\Windows Kits\10\Windows Performance Toolkit\gpuview\GPUView.exe` (not on PATH) | DXGKRNL scheduling, GPU engine queues, CPU/GPU submission and stalls |
| HWiNFO64 | Portable v8.60 downloaded from vendor and Authenticode-verified | Live effective clocks, temperatures, throttling, GPU and battery sensors; freeware GUI sensor logging is manual |
| Intel VTune Profiler | Installed at `C:\Program Files (x86)\Intel\oneAPI\vtune\2026.7\bin64\vtune.exe` (not on PATH); CLI reports 2026.7.0 build 633713, Intel signature valid | CPU hotspots, threading and memory access; check supported collection modes and driver requirements before using |
| FFprobe / FFmpeg | Installed (FFmpeg 9.1) | Independent packet/frame timestamps, stream durations and complete decode verification |
| Coreinfo | Installed (Sysinternals Coreinfo 4.02) | Independent cross-check of CPU topology/cache/features, not the runtime app database |

### Repeatable capture protocol

1. Record the app commit, build configuration, output profile, active display
   mode, power source/saver state, free disk space, system memory and GPU memory
   budget before each run.
2. Use a short, repeatable workload first: static desktop, scrolling text, then
   continuously moving content. Record the same duration, resolution, frame
   rate, bitrate, audio sources and power conditions for comparisons.
3. Start WPR with an appropriate built-in or custom profile, reproduce the
   workload, stop the trace, and inspect it in WPA. Keep ETL files with the
   matching diagnostics and note the profile used; ETL traces can contain
   sensitive process and activity details.
4. Use GPUView only when GPU scheduling/queue behavior is the question. Collect
   WPR graphics events using the installed WPT/GPUView workflow and correlate
   GPU queue gaps with the app's conversion and encoder timestamps.
5. Use HWiNFO sensor readings to correlate CPU effective clocks, thermal/limit
   flags, GPU clocks and battery discharge. Keep the sensor window/log cadence
   modest so measurement overhead does not become the workload.
6. Use FFprobe and FFmpeg on every important candidate recording before
   describing it as validated. App counters alone do not prove media timing or
   decodability.

### Short Windows Performance Recorder capture

Run from an elevated PowerShell window because some ETW providers require it.
Check `wpr -status` first so an existing trace is not overwritten. For a short
recording workload, use built-in profiles and a dedicated ETL path:

```powershell
wpr -status
wpr -start GeneralProfile -start GPU -filemode
# Reproduce one short, controlled recording workload (for example 30–60 s).
wpr -stop "$env:USERPROFILE\Videos\Recordings\_diagnostics\m0-gpu.etl" "M0 controlled recorder run"
```

For CPU/scheduling, disk and power questions, substitute or add the relevant
profiles shown by `wpr -profiles` (for example `CPU`, `DiskIO`, `Power`). Avoid
collecting every provider at once: traces grow quickly and instrumentation can
perturb short workloads. Open the resulting ETL in WPA; use GPUView only for
graphics queue/scheduling questions. ETL files may contain sensitive process,
file and activity information, so keep them local unless intentionally shared.

VTune is installed on this laptop. Verify the active executable instead of
relying on the stale `VTUNE_PROFILER_2025_DIR` environment variable:

```powershell
$vtune = 'C:\Program Files (x86)\Intel\oneAPI\vtune\2026.7\bin64\vtune.exe'
& $vtune -version
& $vtune -help collect
& $vtune -collect hotspots -target-process ScreenRecorder.exe -result-dir .\_diagnostics\vtune-hotspots
```

VTune collection mode, driver permissions and GPU metric support depend on the
installed platform and profiler configuration. Check `-help collect hotspots`
and use short captures; do not interpret a requested collection mode as proof
that hardware counters were available.

## Official documentation, reviewed for M0

### Windows runtime inventory APIs

- [GetLogicalProcessorInformationEx](https://learn.microsoft.com/windows/win32/api/sysinfoapi/nf-sysinfoapi-getlogicalprocessorinformationex) — processor groups, core and cache topology.
- [GetSystemCpuSetInformation](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-getsystemcpusetinformation) — active CPU sets and efficiency class; useful for hybrid scheduling context.
- [DXGI adapter description](https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiadapter-getdesc) — runtime adapter description and LUID.
- [D3DKMTQueryAdapterInfo](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtqueryadapterinfo), [WDDM driver-version query](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmthk/ne-d3dkmthk-_kmtqueryadapterinfotype), and [WDDM version values](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmthk/ne-d3dkmthk-_qai_driverversion) — active KMD model support and UMD driver version.
- [QueryVideoMemoryInfo](https://learn.microsoft.com/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiadapter3-queryvideomemoryinfo) — process usage and current dynamic memory budget.
- [D3D11 video processor format support](https://learn.microsoft.com/windows/win32/api/d3d11/nf-d3d11-id3d11videoprocessorenumerator-checkvideoprocessorformat) — format support flags for a created processor enumerator.
- [Media Foundation encoder type negotiation](https://learn.microsoft.com/windows/win32/medfound/media-type-negotiation-on-the-encoder) — enumerate and negotiate actual MFT media types.
- [Audio device formats](https://learn.microsoft.com/windows/win32/coreaudio/device-formats) — distinguishes the shared-mode engine mix format from endpoint format support.
- [IAudioClient3 shared engine periods](https://learn.microsoft.com/windows/win32/api/audioclient/nf-audioclient-iaudioclient3-getsharedmodeengineperiod) — engine wake periods for a stream format.
- [GetSystemPowerStatus](https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-getsystempowerstatus) — AC/DC, charging, battery and battery-saver fields.
- [QueryDisplayConfig](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-querydisplayconfig) — active display paths and signal modes.
- [CheckVideoProcessorFormatConversion](https://learn.microsoft.com/windows/win32/api/d3d11_1/nf-d3d11_1-id3d11videoprocessorenumerator1-checkvideoprocessorformatconversion) — driver support for a specific input/output format and color-space pair.
- [GraphicsCaptureSession.IsSupported](https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.issupported) and [MinUpdateInterval](https://learn.microsoft.com/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval) — check runtime/API support and actual application of the capture interval.

### Profiling and platform references

- [WPR/WPA and GPUView overview](https://learn.microsoft.com/windows-hardware/drivers/display/using-gpuview) and [install GPUView](https://learn.microsoft.com/windows-hardware/drivers/display/installing-gpuview).
- [Intel Core i7-1255U product specifications](https://www.intel.com/content/www/us/en/products/sku/226259/intel-core-i71255u-processor-12m-cache-up-to-4-70-ghz/specifications.html) — reference only; runtime values still come from this laptop.
- [Intel 64 and IA-32 Software Developer Manuals](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html) and [Optimization Reference Manual / hybrid architecture material](https://www.intel.com/content/www/us/en/developer/articles/technical/intel64-and-ia32-architectures-optimization.html).
- [Dell Inspiron 15 3520 support manuals](https://www.dell.com/support/product-details/en-py/product/inspiron-15-3520-laptop/resources/manuals) — chassis/service context, not runtime device proof.
- [Intel VTune Profiler](https://www.intel.com/content/www/us/en/developer/tools/oneapi/vtune-profiler.html) — CPU hotspot, memory, threading and selected GPU analysis workflows; check exact feature support before relying on a collection.
- VTune CLI verified locally with `vtune.exe -version`; version 2026.7.0, build 633713. The installed command-line binary is `C:\Program Files (x86)\Intel\oneAPI\vtune\2026.7\bin64\vtune.exe`. Use this full path or the matching `vtune-vars.bat`; the existing `VTUNE_PROFILER_2025_DIR` environment variable points to a stale version.
- [FFprobe documentation](https://ffmpeg.org/ffprobe.html) and [FFmpeg documentation](https://ffmpeg.org/documentation.html).

### Local read-only inventory command

Build `hardware_inventory_probe` and run it to query the selected D3D11 adapter,
adapter-associated H.264/HEVC candidates, CPU/cache/CPU Set topology, OS,
memory, AC/DC and battery-saver state, available system battery telemetry,
active display paths and DXGI memory budgets. The active power-plan GUID/name is
not yet collected by the application; capture it externally with
`powercfg /getactivescheme` for every benchmark. It explicitly initializes COM in MTA and Media
Foundation with RAII. It does not start WGC capture or create a recording. The
probe output is a point-in-time capability snapshot; actual encoder profile
acceptance and video/audio negotiation outcomes remain tied to recorder
initialization and recording diagnostics.

### Sanitized sharing and media verification

Before sharing diagnostics, export a copy with profile paths removed. The
original is left intact:

```powershell
.\tools\Export-SanitizedDiagnostics.ps1 `
  -InputPath .\_diagnostics\ScreenRec.diagnostics.txt `
  -OutputPath .\_diagnostics\ScreenRec.sanitized.jsonl
```

The JSONL export has a versioned envelope, event/session/QPC fields when
present, and sanitized source event text. It is machine-readable but does not
yet normalize every event payload into a typed schema. Inspect the output
before sharing it.

Use the media verifier on important application recordings:

```powershell
.\tools\Verify-Recording.ps1 `
  -InputPath .\ScreenRec.mp4 `
  -ReportPath .\_diagnostics\ScreenRec.media-verification.json `
  -ExpectedCodec h264 `
  -ExpectedWidth 1280 -ExpectedHeight 720 `
  -ExpectedDurationSeconds 300 -DurationToleranceSeconds 2 `
  -ExpectedFps 30 -ExpectedCfrFps 30 `
  -AudioExpectation required -ExpectedAudioCodec aac `
  -ApplicationVideoFrames 9000
```

The verifier requires expected codec, dimensions, duration, frame rate and an
explicit audio expectation (`required` or `absent`) so a missing or wrong stream
cannot silently pass as a complete validation. It scans packets for missing
timestamps/durations, decoded frames for presentation-order cadence and gaps,
checks requested A/V stream timing and audio packet continuity, reconciles
optional application counters, hashes the MP4, and runs a full FFmpeg decode.
Packet PTS order is not treated as presentation order because B-frame codecs
may reorder packets; decoded-frame timestamps are used for that check. This
does not measure perceptual A/V sync; that requires a repeated synthetic
flash-and-tone workload with calibrated display/audio output latency. The tool
was smoke-tested with generated H.264/AAC media, including expected-audio,
missing-audio and report-path collision checks. A short recording-probe smoke
run also exercised per-run JSON, inventory capture and writer-counter
reconciliation; its FPS assertion correctly rejected a below-target run. This
does not establish a product baseline or validate a final M0+M4.1 release.

## M0 + M4.1 integration: first local ETW and hardware investigation

This section records exploratory evidence collected on the Dell Inspiron 15
3520 target. The ETLs, full diagnostics, screenshots and recordings are kept
outside the repository under a local evidence directory; none are committed.
These short runs are not official performance baselines.

### CPU.light trace

- WPR profile: `CPU.light`, file mode; trace duration 46.448 seconds.
- `xperf -a tracestats -timespan actual` reported zero lost buffers and zero
  lost events.
- Reports were generated with `xperf -a profile -detail`, `-a cswitch -process`
  and `-a diskio`.
- The context-switch report attributed cumulative thread CPU time of about
  2.448 s to `recording_probe.exe`, 0.097 s to `benchmark_workload.exe`,
  1.147 s to DWM and 1.326 s to `audiodg.exe`. This was a short smoke workload,
  not a matched idle/workload/recording comparison.
- Sampled module attribution included `igdkmdn64.sys`, `dxgkrnl.sys`,
  `igd11dxva64.dll` and `igd10um64xe.dll`, alongside Windows and audio modules.
  Private Intel symbols and full stack attribution were unavailable, so this
  does not identify an Intel driver hotspot or prove GPU execution time.
- The DiskIO report did not provide interpretable nonzero device I/O for this
  run. Storage latency remains unmeasured. Profiler overhead has not been
  quantified against a matched uninstrumented run.

### GPU.light trace and GPU engine counters

- WPR profile: `GPU.light`, file mode; trace duration 49.197 seconds.
- `xperf -a tracestats -timespan actual` reported zero lost buffers and zero
  lost events. The trace contains DXGI/DxgKrnl graphics events and process data.
- GPUView opened and loaded the trace for the Intel Iris Xe adapter. Its
  hardware-queue view showed activity on 3D, Video Decode and Video Processing
  queues. No Video Encode queue was visible in the inspected view. This does
  not disprove hardware-MFT use; it means this trace has not yet established
  Video Encode engine utilization or per-process encode duration.
- A separate short Windows GPU Engine counter sample during a static
  640x360@15 smoke showed the recorder PID on 3D, Copy, Video Decode and Video
  Processing/unknown engine instances. Video Decode samples averaged about
  0.89% with a 1.85% maximum. Video Processing, Copy and 3D sampled zero in
  that static run; several engine names were blank/unknown, and no Video Encode
  instance was reported. These brief counter samples are not representative of
  sustained encoding load.
- WPA and WPA Exporter executables are present, but both fail at startup because
  their adjacent `wpa.deps.json` / `wpaexporter.deps.json` files are missing
  from the installed toolkit. Consequently no WPA tables or symbol-coverage
  report could be produced. GPUView remains usable for visual ETL inspection.

### Encoder path and short recording verification

Runtime diagnostics for the integrated smoke identify the activated transform
as **Intel Quick Sync Video H.264 Encoder MFT**, CLSID
`{4BE8D3C0-0515-4A37-AD55-E4BAE19AF471}`. The negotiated format was NV12 input
to H.264 output at 640x360, 15/1 FPS and 1 Mbps, with asynchronous transform
mode. The probe wrote and the verifier decoded 184 or 185 frames across short
12-second runs, with no missing video PTS. This is direct evidence of a
successful hardware-MFT recording path. Production enumeration was global, so
the selected candidate's adapter association remains explicitly unknown; the
logs do not establish Video Encode engine utilization independently.

After adding independent per-stream queue-discard counters, three 12-second
local smoke runs produced the following final writer values: 185 video packets
accepted and written, 1,231–1,236 audio packets accepted and written, zero
video/audio queue rejections, zero sink-write failures, and zero discarded
packets. The media verifier and full decode passed in all three. These probes
were intentionally built from a dirty working tree while testing the
diagnostics change, so the harness marked `provenance_matches=false` on all
three; they are counter-format verification only and are not eligible benchmark
results.

A second, clean-tree 12-second smoke on commit `4a83972` passed the complete
benchmark gate: provenance matched, outcome was complete, and FFprobe plus full
FFmpeg decode passed. The MP4 contained 186 H.264 frames at 640x360 with an
actual presentation rate of approximately 15 FPS and 1,240 AAC audio packets.
Per-stream writer counts independently reconciled as video 186/186 and audio
1,240/1,240 accepted/written, with zero discards, queue rejections or sink
write failures; aggregate writer counts were 1,426/1,426. The short run sampled
1.351% normalized recorder CPU under Power Saver on AC. This single static smoke
is harness validation only, not a performance baseline. Loopback initialized,
but observed zero loopback packets, so it does not validate active system audio.

### TraceProcessing and isolated loopback follow-up

The WPA/WPAExporter installation remains unusable because its dependency
manifests are missing. As a local alternative, a .NET 10 x64 analyzer using
`Microsoft.Windows.EventTracing.Processing.All` 1.12.10 processed the existing
loss-free traces. The analyzer and raw ETLs remain under the local evidence
directory and are not part of the repository.

- `integrated-cpu-light-smoke.etl` (SHA-256
  `ca12e928e1c5d4aafb34be8fe8477975a671715ad8df027c42f4ce9fc5ca3268`):
  TraceProcessing measured 2.448 CPU seconds for `recording_probe.exe` PID
  9040 over the 46.448-second trace. Its 24,149 ready intervals had median
  0.027 ms, p95 0.140 ms, p99 0.215 ms and maximum 2.337 ms. The trace had no
  reported lost events/buffers, but unrelated browser and shell activity
  dominated system CPU; this is exploratory trace evidence, not a baseline.
- `integrated-gpu-light-motion.etl` (SHA-256
  `fe67cae0709d5df96b483f79c12d0091099f110cb56e47b2a3b0879363d02bf5`):
  TraceProcessing parsed 502,068 DxgKrnl events and 2,862 DMA packets without
  reported trace loss. For recorder PID 21976, adapter 2 had Render-type DMA
  packet groups on nodes 4, 5 and 1, with summed execution durations 647.740,
  333.003 and 7.306 ms respectively. These are classified as Render packets;
  node meanings and Video Encode engine utilization were not established.
  Disk event sizes were not decoded reliably by the local analyzer, so no disk
  byte or latency conclusion is drawn.

The manual recording probe now has an opt-in `--audio-mode` selector so a
loopback-only test can leave microphone capture disabled; production defaults
remain microphone plus loopback. On a 20-second 640x360@15 Release probe with a
known repeating 1 kHz digital tone kept active through recording stop, the
microphone observed zero packets and loopback observed 1,903 audio packets.
All 307 video frames and 2,210 total writer packets were accepted and written,
with zero rejections, discards, sink failures or drain timeout. FFprobe found
307 ordered H.264 frames, 1,903 AAC packets, no timestamp gaps, and FFmpeg
decoded the complete file. A decoded-waveform check found the expected 200 ms
tone each second: mean 1 kHz amplitude 0.08698 in tone windows versus 0.00305
between tones (28.5x ratio).

The strict verifier passed media decoding, cadence and packet reconciliation,
but flagged A/V start alignment: audio began 1.384 s after video; the end offset
was 32 ms. The tone was deliberately launched after recording had started, so
this is expected for that active-loopback test and is not a synchronization
measurement. A separate exploratory run where the tone stopped several seconds
before video ended showed slow `WriteSample` calls up to about 1.03 s and
triggered the 15-second writer drain timeout; 21 accepted video packets were
discarded while accepted audio was written. This is a real failure observation,
but the short runs do not prove that audio/video skew caused it. Keep the
failure evidence and investigate the quiet-tail behavior before making a
causality claim.

Both loopback-only runs used a dirty working tree, Power Saver and battery
operation under high system-memory pressure. They verify active loopback
capture and probe source selection, not official benchmark eligibility,
perceptual A/V synchronization, AC performance or power efficiency.

### Quiet-audio writer stall: reproduction and focused correction

The earlier loopback-only test exposed long synchronous Sink Writer calls
when the audio stream stopped advancing. The hypothesis was tested on AC at
640x360@15, 1 Mbps, Power Saver with the same local probe and generated audio
patterns. The pre-change 15-second runs reproduced the failure for no playback,
tone startup after 5.5 seconds, a tone gap followed by resumed tone, and a tone
stopping five seconds before the end. Depending on the case, `WriteSample`
blocked for about 1.0–1.04 seconds repeatedly, the 15-second writer drain
timed out, and 12–60 video packets were discarded. The tone-through-stop,
actively rendered zero-PCM, and quiet-interval pause/resume controls completed.

The diagnostic timestamps support the timeline-starvation explanation: in the
original quiet-tail run, audio stopped at PTS 9.71 s while video writes reached
PTS 13.48 s (3.77 s skew); `WriteSample` then blocked for about 1.03 s per video
sample. In the no-playback run, no audio samples were submitted and the sink's
processed timestamp stayed at 2.31 s while video submissions advanced beyond
4.78 s. This is direct evidence of the stream-gap and stall association; the
short experiments do not isolate every internal Media Foundation scheduling
decision.

The correction keeps Sink Writer throttling enabled. The mixer now starts on
the common session timeline, emits 10 ms zero-PCM blocks through a bounded
watermark 30 ms behind the latest scheduled video timestamp, preserves the
timeline through source gaps, and fills the final interval through the last
video sample boundary. A late packet whose timeline was already emitted is
counted and triggers the existing terminal-loss path. Diagnostics report
generated silence blocks/frames and late packet frames. This avoids generating
silence in an unbounded catch-up loop. `SendStreamTick` and disabled-throttling
experiments have not been implemented; default throttling remains active as
documented by [IMFSinkWriter::WriteSample](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-writesample).
Microsoft documents `SendStreamTick` as the mechanism for stream gaps and
recommends audio ticks at least once per second during a gap; it remains a
separate follow-up comparison, not a production change
([API reference](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-sendstreamtick)).

After the correction, five AC probes completed: no render stream, tone ending
before video stop, tone starting after five seconds, a tone gap/resume, and a
quiet interval spanning pause/resume. All decoded fully and reconciled writer
counts with zero discard, sink failure or drain timeout. The bounded silence
counts were 1,676 blocks (no playback), 811 (quiet tail), 551 (delayed start),
545 (gap/resume), and 241 (pause/resume). Maximum `WriteSample` latency ranged
from 0.212 to 6.724 ms. The quiet-tail case improved from 41 video packets
discarded, a 15.074 s drain and 1,029 ms maximum write to 0 discarded packets,
zero drain time and 1.267 ms maximum write. The delayed-start case improved
from 362 total discarded packets and drain timeout to zero discards and a
complete file.

A repeated quiet-tail run on the final Release probe also completed: 226/226
video frames and 1,649/1,649 audio blocks were written, with no drain timeout or
discard. Its maximum `WriteSample` duration was 21.063 ms. FFmpeg decoding
passed; the strict verifier again failed only `av_start_alignment` (1.431 s)
while the end offset was 7.2 ms.

All five pre-origin MP4s passed full FFmpeg decoding. Their audio/video end
offsets were approximately 2–16 ms, but the strict verifier reported
`av_start_alignment`: the audio track began at 0 with leading silence while the
first WGC video frame arrived 0.69–1.63 s after the session clock started.
The verifier tolerance was not changed. The common-origin correction and its
post-change validation are documented below; calibrated perceptual A/V sync
remains open.

### Shared recording media origin follow-up

The controller now retains the request-relative `SyncManager` clock and chooses
the first usable WGC frame's original session PTS as a single media origin.
That frame is output at PTS 0; later video PTS, the pause-aware scheduler clock,
and audio packet PTS are all rebased by that same value. Audio acquired before
the origin is dropped as pre-roll if wholly earlier, or trimmed at an exact
sample-frame boundary if it crosses the origin. No video is synthesized before
the first usable capture. The diagnostic event records the original session
origin, request-to-ready and capture-to-ready latency, and trimmed/discarded
audio frame totals. The UI remains in Starting until the first usable video is
ready. The shared `SyncManager` anchor itself is not reset while producers run.

Short Release hardware probes on AC validated this policy at 15, 30 and 60 FPS.
Each was independently checked with the strict media verifier and full FFmpeg
decode. At 15 FPS, a 15-second loopback-only quiet-tail run wrote 227/227 video
frames and 1,513/1,513 audio blocks; writer accepted/written totals were
1,740/1,740, with no losses or drain timeout. Video/audio both start at 0.000 s,
end offset was 13.4 ms, and the verifier passed. At 30 FPS, a 500 ms injected
first-conversion delay produced a 531.7 ms capture-to-ready interval and 17
startup backfilled slots; 452/452 video frames and 1,506/1,506 audio blocks
were written. The verifier passed with 0 ms start offset and 5.3 ms end offset.
At 60 FPS, the same injected delay produced a 525.9 ms capture-to-ready
interval and 38 backfilled slots; 602/602 video frames and 1,003/1,003 audio
blocks were written. The verifier passed with 0 ms start offset and 14.7 ms end
offset. All three had zero packet discards, queue rejections, sink failures,
drain timeouts and late audio frames. These are short correctness probes, not
calibrated digital-sync or performance baselines; the delayed cases used
loopback-only with no active playback, so they validate track origin and
container timing rather than an audible synchronization marker.

The 500 ms artifacts predate the direct request-QPC diagnostic field, so their
request-to-ready value is session-anchor-relative. A final-build 30 FPS probe
with 1,000 ms injected conversion delay measured 2.708 s from recording
request to usable video, 1.027 s from capture timestamp to conversion
readiness, and 29 backfilled slots against the one-second/30-slot budget. The
controller then counted three missed CFR slots instead of extending startup
grace. It wrote 299/299 video frames and 1,006/1,006 audio blocks with zero
writer losses or timeout; full FFmpeg decoding passed, while the unchanged
strict verifier rejected `expected_cfr_cadence`. This is the expected bounded
failure result for a delay beyond the grace budget, not a clean recording.
The 100 ms startup-delay case, user cancellation before the first frame, and
pause/resume at 30/60 FPS remain to be exercised.

The startup review found that a queued capture could replace the frame that
selected the origin before the pacer emitted slot zero. The controller now
holds that opening frame until the first output slot is scheduled, then resumes
normal newest-frame coalescing. A 20-second watchdog now reports terminal
`watchdog_initial_video_timeout` if no common video origin becomes available.
Microphone and loopback queues remain fixed-capacity (2,048 packets each); an
audio queue overflow remains a terminal loss. The watchdog's 20-second budget
uses the pause-aware shared session clock, which starts at the recording
request. It is checked only while the controller is Recording; time spent
Paused does not consume the budget. The diagnostic monitor polls every five
seconds, so the observed stop can occur after the threshold.

After the opening-frame gate was added, a fresh 8-second Release probe at
640x360@30 with a 500 ms injected first-conversion delay completed. The
diagnostic selected `normalized_video_pts=0`; FFprobe/FFmpeg verification passed
all assertions: 241/241 decoded video frames, 30 FPS with no CFR gaps, audio and
video starting at 0, 9.3 ms end offset, and 1,044/1,044 writer packets
accepted/written with zero discard. This confirms the gate in a delayed-start
hardware run, but it did not force a multi-frame startup queue or exercise the
20-second no-origin watchdog.

The no-origin fault path was then exercised on battery with the probe-only
nonblocking WGC-frame suppression enabled. Microphone and loopback initialized
and started successfully; a generated low-level loopback tone played during
startup. The probe suppressed 249 WGC callbacks and recorded
`watchdog_initial_video_timeout` at 21,245 ms from request, 20,031 ms from
diagnostics-monitor start, and 21,242 ms of active session time against the
20,000 ms threshold. At the 20-second resource sample, queues were at 2,023/2,048
microphone packets and 2,008/2,048 loopback packets; producers stopped after
the watchdog, with five audio queue drops counted during shutdown. Both audio
source stop events completed. No media samples had reached the writer, so
finalization kept an empty partial file and correctly reported
`failed_partial_kept`; this is failure-path cleanup evidence, not a recoverable
recording. The probe exited successfully against those expected assertions.
This exploratory run used a dirty probe build, battery power and Power Saver.

A separate 8-second follow-up probe after that failed startup completed at
640x360@15 with no audio sources. FFprobe and full FFmpeg decoding passed: 121
video frames at 15 FPS, zero CFR gaps, both streams starting at zero, 2.6 ms end
offset, 927/927 writer packets accepted/written, and no media losses. This was a
new probe process, so it confirms the machine and capture path recovered after
the failure; it does not prove reuse of the same controller instance.

The mixer/origin/startup regressions cover timeline continuity over silence,
empty-source silence generation, pause-frozen watermarks, leading/trailing
silence, late-packet accounting, shared-origin packet rebasing including the
sub-sample end boundary, and opening-frame/startup-timeout policy. The
continuity test failed before the correction because the mixer re-anchored to a
resumed packet PTS; all twelve timeline/origin/startup regressions pass after
the correction.
Full Debug and Release builds and CTest each passed 303/303.

### M0 status after the first integrated measurements

| Area | Evidence/status |
| --- | --- |
| Integrated Debug and Release suites | 303/303 passed in each configuration on commit `821fce2`; the subsequent benchmark-only script correction passed the focused PowerShell integrity suite and all 303 Release CTests |
| Hardware encoder | Intel Quick Sync MFT activated and produced decodable H.264 output; adapter association at production selection is unknown |
| CPU trace | Loss-free short trace analyzed with xperf; WPA function-level analysis blocked by incomplete toolkit installation and private symbols |
| GPU trace | Loss-free trace inspected in GPUView and partially analyzed with TraceProcessing; Render-type DMA activity observed, but Video Encode utilization not established |
| Per-stream writer reconciliation | Independent accepted, written, discarded, rejected and sink-failure counters are now emitted and checked |
| Active loopback | Prior loopback-only tone capture verified; in the no-video startup run both sources started and loopback packets accumulated to 2,008 queued; no recorded media was expected |
| Quiet-audio reliability | Clock-watermarked silence prevents reproduced writer stalls in five post-fix AC probes; 15/30/60 FPS shared-origin probes passed, while a 1 s injected delay correctly exceeded bounded CFR startup grace |
| Digital A/V synchronization | Offline detector calibrated; first live loopback marker correlation observed audio about 260–283 ms after video, but source/device timing is not calibrated; 2/3 short CFR runs each missed one slot |
| Repeated uninstrumented baseline | Six 30-second runs passed at 360p15 and 720p30 on battery/Power Saver; exploratory only, not an official matched AC baseline |
| Battery energy, thermal state, CPU package power | Not measured in this campaign |

The present measurements do not justify an optimization claim. The next useful
work is to repair or reinstall the Windows Performance Toolkit components
needed by WPA, collect a sustained motion trace that visibly exercises the
encoder, and establish short matched idle/workload/recording measurements
before optimizing the pipeline.

### Battery exploratory benchmark campaign (2026-11-30)

The user requested proceeding without the charger. These runs therefore used
battery power and the existing Windows Power Saver plan; they are exploratory
measurements, not official AC baselines and not an A/B optimization comparison.
Battery percentage is recorded only as a coarse state indicator, not as an
energy measurement. Battery Saver itself was reported off. No system power
settings were changed.

| Profile / workload | Run | Media duration | Recorder CPU | CPU time | Peak private / working set | Written video frames | Missed slots | Writer queue high-water | Write latency p95 / max | Encode accepted-to-output p95 | Video file size | Verification |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 640x360@15 static | `static-01-c190a918` | 30.533 s | 0.922% | 3.594 s | 148.9 / 130.3 MiB | 458 | 0 | 7 packets | 128 / 246 us | 4,096 us | 4,428,272 B | Pass |
| 640x360@15 static | `static-02-11dd2c0e` | 30.600 s | 1.059% | 4.125 s | 149.1 / 130.2 MiB | 459 | 0 | 7 packets | 128 / 388 us | 4,096 us | 4,438,141 B | Pass |
| 640x360@15 static | `static-03-29469640` | 30.600 s | 1.075% | 4.188 s | 149.1 / 130.1 MiB | 459 | 0 | 7 packets | 128 / 316 us | 4,096 us | 4,438,141 B | Pass |
| 1280x720@30 scrolling | `scrolling-01-6efb165f` | 30.467 s | 1.309% | 5.094 s | 182.1 / 178.7 MiB | 914 | 0 | 4 packets | 256 / 726 us | 8,192 us | 19,149,181 B | Pass |
| 1280x720@30 scrolling | `scrolling-02-32846e58` | 30.600 s | 1.547% | 6.016 s | 182.5 / 179.1 MiB | 918 | 0 | 4 packets | 256 / 1,123 us | 8,192 us | 19,235,877 B | Pass |
| 1280x720@30 scrolling | `scrolling-03-044cb460` | 30.600 s | 1.666% | 6.469 s | 182.2 / 178.9 MiB | 918 | 0 | 4 packets | 256 / 879 us | 8,192 us | 19,235,877 B | Pass |

All six recordings had complete outcomes, zero missed CFR slots, zero capture
drops, zero writer rejections/discards/write failures, reconciled accepted and
written packets, and passed FFprobe assertions plus full FFmpeg decoding. The
360p median normalized CPU was 1.059%; the 720p median was 1.547% (range
1.309–1.666%). These normalized process CPU figures divide process CPU time by
wall time and 12 logical processors. They do not measure whole-system energy.
At 360p the fixed-frame scheduler encoded 458–459 frames while capture supplied
one initial image; at 720p it wrote 914–918 frames from 759–798 captured frames.
This is expected CFR repetition/coalescing behavior, not a count of unique
image changes. The synthetic scrolling workload reported 900/900 requested
updates generated in each final 720p repetition; its GDI paint completions are
not compositor-present timestamps.

The 360p campaign battery snapshot went from 32% to 31%; the final 720p campaign
went from 23% to 22%. Power source remained Battery and the active plan remained
Power Saver. These percentage changes cannot be converted into watts or Wh.
The 360p campaign used clean Release binaries from commit
`66dc921126e22c6bb4f823319571c833b89374d6`; recording-probe SHA-256
`7ed7c60f4db93340209cec78188d52122af2f48e81c32c66b87ca5c3dc2a081a`, workload
SHA-256 `0b45f9f65553952798c238c342f898af940743357d4d8b94820ce471a5e34e6c`.
The final 720p campaign used clean Release binaries from commit
`821fce26a59e7c92d423f5697e2e7cf715e4046d`; recording-probe SHA-256
`ca119f3ec23d1d8b3e78189a9a1779c3dbf59a8c2310ba4e4ded86f9729cb99c`, workload
SHA-256 `6aa113187471c0b274717a981f1209f15505370b8972ba823bbece0da61da1bb`.
Both used MSVC 19.52.37029.0, Windows SDK 10.0.26100.0, x64 Release, Windows
build 26300 and Intel graphics driver 32.0.101.7088. FFmpeg/FFprobe 9.1
executable hashes and every per-file media SHA-256 are in the local JSON run
manifests. Raw MP4s, diagnostics, inventories and manifests remain outside Git.

Two earlier 720p campaign attempts are retained as failed evidence. The first
three runs expected 50 seconds of workload updates while the recording lasted
30 seconds; this exposed the runner's `DurationSeconds + 20` mismatch. After
that one-line correction, another three media-valid runs still failed eligibility
because the recording probe embedded the preceding commit SHA. The probe was
rebuilt explicitly; the final three runs above then passed all expectations.
The first static campaign was independently valid because its workload has no
periodic update cadence. The runner correction is commit `821fce2`.

### Remaining M0 measurements

The battery data establishes short exploratory observations at two profiles.
The three requested 120-second AC profile campaigns are now complete and
eligible within their matched run groups. Idle/workload-only controls,
incremental recording energy, ten-minute stability, calibrated hardware A/V
synchronization, same-process controller recovery after startup failure,
cancellation before the first frame, immediate pause/resume, a sustained GPU
trace and calibrated live A/V source timing remain pending. A 30-second live
loopback marker experiment has now produced exploratory content-offset results;
the offset is not yet attributable between stimulus output latency and
recorder timing. Keep M0 open.

### Offline flash/tone detector calibration (2026-11-30)

Added `tools/benchmark/av_sync.py` and
`tools/benchmark/Test-AVSyncDetector.ps1`. The analyzer decodes a bright ROI
sample per presentation frame and 1 kHz audio energy windows, preserving
FFprobe video PTS and the audio stream start time. It reports signed offset,
median absolute offset, p95/max, linear drift, unmatched audio markers and
missing video PTS. Its uncertainty estimate includes half a video frame and
the 10 ms audio analysis hop. It is a detector-calibration tool, not a live
WGC/WASAPI workload or a physical A/V latency measurement.

The eight generated MP4 references passed the detector suite:

| Reference | Expected condition | Detector result |
| --- | --- | --- |
| 30 FPS, timestamp offset +3 s | Zero content offset with AAC priming | 7/7 markers; signed offset -11.333 ms; drift approximately 0; video start 3.000 s and AAC stream start 2.978667 s retained |
| 30 FPS positive shift | Audio +150 ms | 7/7 markers; measured median signed shift approximately +140 ms |
| 30 FPS negative shift | Audio -150 ms | 7/7 markers; measured median signed shift approximately -160 ms |
| 30 FPS drift, timestamp offset +2 s | +50 ms initial offset and +600 ms/min drift | Measured initial offset +48.667 ms; drift +600 ms/min |
| 30 FPS missing tone | One audio marker omitted | 7 video / 6 audio; one missing audio marker reported |
| 30 FPS extra tone | One extra audio marker inserted | 7 video / 8 audio; one extra audio marker reported |
| 15 FPS | Zero offset | 7/7 markers within reported frame/sample uncertainty |
| 60 FPS | Zero offset | 7/7 markers within reported frame/sample uncertainty |

The test script reports five passing groups: zero offset/timestamps/AAC priming;
positive and negative offsets; known linear drift; missing and duplicate marker
classification; and 15/60 FPS. The decoded marker offset for a nominal zero
case is not exactly zero because the codec/edit-list presentation origin and
10 ms audio detector window affect onset estimation; the measured residual is
inside its declared 26.7 ms estimate at 30 FPS. This calibration only validates
the synthetic detector against generated files. It does not establish recorder
content synchronization. A short live loopback recording and content marker
analysis are now documented below; pause/resume sync, longer live trials, and
calibrated compositor/audio-device timing remain pending.

### Official AC profile campaigns (2026-11-30)

Three repeated 120-second profile campaigns completed on AC power with the
existing Power Saver plan. Each campaign had three successful runs, clean
Release provenance, `comparison_eligible=true`, zero failed runs, zero missed
CFR slots, zero capture drops, zero writer losses, and passed media verification
including complete FFmpeg decode. These are profile reference groups; they are
not optimization A/B comparisons. Idle and workload-only controls have not yet
been collected. Power Saver remained active; Battery Saver was off; no power
settings were changed.

| Profile / workload | Run | Duration | CPU | CPU seconds | Peak private / working set | Written / captured video frames | Writer queue high | Write P95 / max | Encoder P95 upper bound | Writer accepted / written | File size |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 640x360@15 static | `static-01-ac379a4b` | 120.27 s | 0.653% | 9.61 s | 148.7 / 129.7 MiB | 1,804 / 2 | 8 | 64 / 1,286 us | 2.048 ms | 13,830 / 13,830 | 17.0 MiB |
| 640x360@15 static | `static-02-0f4666d8` | 120.40 s | 0.890% | 13.12 s | 149.1 / 129.9 MiB | 1,806 / 1 | 9 | 128 / 474 us | 2.048 ms | 13,846 / 13,846 | 17.0 MiB |
| 640x360@15 static | `static-03-21ac1aa6` | 120.47 s | 1.078% | 15.78 s | 148.9 / 129.9 MiB | 1,807 / 3 | 7 | 128 / 508 us | 4.096 ms | 13,853 / 13,853 | 17.0 MiB |
| 1280x720@30 scrolling | `scrolling-01-a1357a12` | 120.27 s | 1.687% | 24.72 s | 182.5 / 179.6 MiB | 3,608 / 3,092 | 6 | 256 / 1,303 us | 8.192 ms | 15,634 / 15,634 | 74.0 MiB |
| 1280x720@30 scrolling | `scrolling-02-c60bbb85` | 120.33 s | 1.892% | 27.70 s | 182.6 / 178.8 MiB | 3,610 / 3,154 | 5 | 512 / 1,256 us | 8.192 ms | 15,643 / 15,643 | 74.0 MiB |
| 1280x720@30 scrolling | `scrolling-03-5243cc4b` | 120.43 s | 1.892% | 27.98 s | 182.5 / 178.7 MiB | 3,613 / 3,128 | 6 | 512 / 10,998 us | 8.192 ms | 15,656 / 15,656 | 74.0 MiB |
| 1920x1080@60 motion | `motion-01-b2280d7f` | 120.25 s | 2.845% | 41.67 s | 226.1 / 216.8 MiB | 7,215 / 6,793 | 4 | 512 / 1,936 us | 8.192 ms | 19,240 / 19,240 | 145.0 MiB |
| 1920x1080@60 motion | `motion-02-4c09186f` | 120.22 s | 2.888% | 42.30 s | 226.4 / 216.7 MiB | 7,213 / 6,924 | 4 | 512 / 1,071 us | 8.192 ms | 19,234 / 19,234 | 145.0 MiB |
| 1920x1080@60 motion | `motion-03-bbac9ce9` | 120.33 s | 3.216% | 47.59 s | 226.4 / 217.0 MiB | 7,220 / 6,596 | 4 | 512 / 2,677 us | 8.192 ms | 19,253 / 19,253 | 145.0 MiB |

Campaign medians were 0.890% CPU / 149.1 MiB private / 129.9 MiB working set
at 360p15; 1.890% / 182.5 MiB / 178.8 MiB at 720p30; and 2.888% / 226.4
MiB / 216.8 MiB at 1080p60. Every run had zero missed deadlines, zero capture
queue drops, zero writer discard/rejection/failure, and zero encoder
backpressure. The static 360p workload captured only 1–3 WGC images while the
CFR scheduler produced 1,804–1,807 frames from the retained image. This is
evidence of redundant CFR submissions in static content, not a measured CPU or
energy saving from eliminating them.

Battery snapshots were 12% to 18% during 360p, 19% to 26% during 720p, and 26%
to 34% during 1080p while AC remained connected. Percentage changes are not
power or energy measurements. CPU package power, GPU engine utilization,
temperature and physical disk latency were unavailable in these runs.

All nine runs used commit `faffd2f154d8bc441e9023a63931256b324cb8aa`, clean
Release x64 binaries, MSVC 19.52.37029.0, SDK 10.0.26100.0, Windows build 26300,
Intel driver 32.0.101.7088 and the same workload artifact. Recording-probe
SHA-256 was
`f17b3af3cbe11ede59ab974bb04842686a0204b35e7eaed9b304af0e725ffa9e`; workload
SHA-256 was
`daf2a29fbee54de478a4b79fc3efd88ff01ccfc2bb1b76ae6757e23bc22b81ac`. FFmpeg
and FFprobe 9.1 executable hashes, media SHA-256s, encoder configuration,
diagnostics and verification reports are in the local campaign manifests. Raw
recordings remain outside Git.

### Live flash/tone exploratory recording (2026-11-30)

The live marker workload was added on commit `b4e6a2e`, and the recording probe
was updated on `659c447` to accept the `av-sync` scenario. The benchmark runner
now records the selected audio mode and requires the workload to submit tones
without missing scheduled marker opportunities. An initial three-run attempt
was preserved but ineligible because the recording probe had been rebuilt at
`659c447` while the workload and inventory probe still embedded `b4e6a2e`.
All binaries were rebuilt at `659c447` before the second attempt.

The matched exploratory attempt used AC power, the existing Power Saver plan,
Battery Saver off, 1280x720@30, 5 Mbps, 30 seconds, and loopback-only AAC. The
workload scheduled 15 paired markers per run. It reports tone submission QPC
and GDI paint completion, which are not actual audio-device or compositor
presentation timestamps.

| Run | Outcome | CFR misses | Video frames | Audio blocks | Video/audio markers | Median signed offset (audio minus video) | P95 / max absolute offset | Drift estimate | Media verification |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `av-sync-01-29014f49` | Complete | 0 | 903 | 3,010 | 16 / 15 | +260.0 ms | 293.3 / 293.3 ms | +12.4 ms/min | FFprobe and full FFmpeg decode pass |
| `av-sync-02-62edea8d` | Incomplete | 1 | 904 | 3,016 | 15 / 15 | +263.3 ms | 292.3 / 313.3 ms | -17.6 ms/min | FFprobe and full FFmpeg decode pass |
| `av-sync-03-2aff7cd6` | Incomplete | 1 | 904 | 3,016 | 15 / 15 | +283.3 ms | 305.3 / 333.3 ms | -28.9 ms/min | FFprobe and full FFmpeg decode pass |

All three runs submitted 15 tones with zero workload-scheduler marker misses.
The first run contained one additional decoded visual transition at 13.2 s,
near the expected 13.1 s flash; the detector therefore reported one unmatched
visual marker. This is an unresolved duplicate/flicker or detector event and
must not be hidden. The second and third runs detected 15 markers in each
stream. All runs had zero writer losses and loopback packets were observed.
Two of three recordings were classified incomplete because each had one
missed CFR slot, despite successful media verification. The failed reliability
outcomes remain in the run manifests and do not count as successful repetitions.

The observed media-content estimates show the loopback tone approximately
260–283 ms later than the captured flash in these short recordings. This is a
real encoded-content observation, but it is **not yet calibrated source
synchronization evidence**: the generator uses asynchronous `PlaySoundW`
submission, not `IAudioClock` playback timing, and its visual event timestamp
is GDI paint completion, not compositor presentation. The estimated drift over
only 30 seconds is inconclusive. Do not use this result to change production
timestamps or claim an A/V sync pass. A clock-timed WASAPI render workload and
compositor/capture timing correlation are still needed to determine how much of
the offset comes from stimulus output latency versus recorder timing.

The three provenance-matched runs used clean Release binaries from commit
`659c4479f320f92d021e424d74ce8d061b3cbab9`, with recording-probe SHA-256
`60930e3e0646679cd45b93c7a7c13c9214eaf11435dfe16395b7b7fe2811ac97`, workload
SHA-256 `cc16c2991f11ea561adc956672152bfce5486c3dc2d11f11e5d329f29896e7b2`,
and inventory-probe SHA-256
`d9c10eef702de8f0617277df8605e56c73c3e48755c5ca9ab4871d417f6eedd3`. The
three MP4 SHA-256 values are in the run table's local evidence manifests; files
remain outside Git. This short trial exposed a strict deadline reliability
issue: two runs had exactly one missed slot at 30 FPS. It is preserved for
focused investigation; queues and deadline thresholds were not changed. Raw
MP4s, diagnostics, inventory output and analysis JSON remain local.

### WASAPI timing revision for the synchronization workload (2026-11-30)

After reviewing the uncalibrated results above, the independent workload's
`PlaySoundW` path was replaced with a dedicated shared-mode, event-driven
WASAPI render client. It generates the low-level 1 kHz markers on a continuous
sample timeline and records the endpoint mix format, `IAudioClock` device
position/frequency/QPC timestamp, `GetCurrentPadding` value, and estimated QPC
time of samples queued for rendering. The benchmark accepts the AV-sync case
only when queued tone markers equal the expected count, the renderer reports
success, `IAudioClock::GetPosition` never reports an inaccurate timestamp, and
no visual workload marker was missed.

This clock correlation estimates queued digital samples. It does not establish
physical speaker presentation. The visual marker still records GDI paint
completion rather than compositor presentation, so the prior +260 to +283 ms
encoded-content offsets remain historical, uncalibrated observations and must
not be used to adjust production timestamps. The revised Debug and Release
workload binaries compile, and offline detector plus benchmark-integrity tests
pass. No revised live audio or recording run was made during this change;
device behavior and actual loopback timing remain to be validated in a later
hardware session.

### Clock-correlated WASAPI pilot (2026-11-30)

After commit `3942e72ccf84e74f1947d94d8f610b2ed72f50e7` was rebuilt from a
clean Release tree, the existing 30-second `av-sync` scenario was run three
times on AC at 1280x720@30, 5 Mbps, loopback-only AAC. Windows reported the
Power Saver plan, Battery Saver off, Intel hardware H.264 MFT, and a 48 kHz
stereo 32-bit-float loopback stream. The workload render endpoint was also
48 kHz stereo float; `IAudioClock::GetPosition` returned accurate QPC timestamps
on every event callback.

| Run | Outcome | Frames | CFR misses | Writer packets accepted/written/discarded | Tone/visual markers | Median signed offset (audio minus video) | Median absolute / P95 / max absolute | Drift estimate | Detector uncertainty |
| --- | --- | ---: | ---: | --- | --- | ---: | --- | ---: | ---: |
| 1 | Complete | 902 | 0 | 3908 / 3908 / 0 | 15 / 15 | +16.7 ms | 16.7 / 22.7 / 36.7 ms | +21.7 ms/min | 26.7 ms |
| 2 | Complete | 902 | 0 | 3908 / 3908 / 0 | 15 / 15 | +6.7 ms | 6.7 / 9.7 / 16.7 ms | +2.1 ms/min | 26.7 ms |
| 3 | Complete | 902 | 0 | 3908 / 3908 / 0 | 15 / 15 | +13.3 ms | 13.3 / 32.7 / 46.7 ms | -72.9 ms/min | 26.7 ms |

All recordings passed the full media verifier and FFmpeg decode. Each had 902
video frames, 3,006 audio blocks, no audio/video losses, and 30.0666 s video
duration. Each decoded all 15 tones and 15 visual markers. Pooling the 45
detected marker pairs gives a median signed offset of +6.7 ms, median absolute
error of 13.3 ms, P95 absolute error of 26.7 ms and maximum of 46.7 ms. The
run-to-run drift estimates are noisy on these 30-second samples and should not
be interpreted as a stable drift measurement.

The detector's stated 26.7 ms uncertainty excludes compositor scanout and
audio-endpoint timing. The visual source still uses GDI paint completion, not
WGC compositor presentation, so these are improved but **not yet calibrated
end-to-end synchronization results**. No production timestamp correction is
justified. The workload's own normalized CPU was 0.14–0.22%; recorder CPU was
1.505–1.577%, with 181.8–182.0 MiB sampled peak private bytes. Battery readings
rose from 61% to 63% while AC was connected; this is charge-level telemetry,
not an energy measurement.

The three per-run result files are valid and report clean provenance. The
runner initially exited after those runs because
`benchmark-summary.schema.json` omitted the new `av-sync` scenario from its
scenario enum. This enum has now been corrected and a regression check added;
the failed summary attempt is preserved in the local campaign's
`runner-failure.json`, and the original media/results were not overwritten.

### Post-run inspection of live synchronization diagnostics

The local diagnostics were inspected after the charger was disconnected; no
additional hardware run was made. In both incomplete runs, the stop request
occurred at about 30.00–30.01 s. The single missed CFR slot was recorded 61–87
ms later for deadline PTS 30.0666667 s. The scheduler emitted at PTS 30.1000000
s after observing 30.1055077 s in run 3 (5.508 ms late) and 30.1065377 s in run
2 (6.538 ms late). Encoder input capacity was available, the encoder was not
blocked, and backpressure attempts were zero. MFT ProcessInput/ProcessOutput
P95 upper bounds were 2.048/0.256 ms; conversion P95 was 2.048 ms, with maximum
conversion submissions of 5.052 ms and 9.712 ms respectively. No capture,
writer, or audio losses were reported.

Both missed events occurred while `stop()` was still stopping the disk monitor
and before capture shutdown completed. Source review confirms the encode loop
continues while the state is `Stopping` and `encode_running_` remains true;
`stop()` stops the disk monitor and producers before it clears that flag and
joins the encode thread. Therefore a CFR deadline can still be serviced during
the shutdown interval after the requested test duration. This timing
correlation explains why the missed slots cluster just after the 30 s stop
request, but does not yet establish whether a small controller wake delay,
stop-stage contention, or both caused the 5.5–6.5 ms lateness. Do not attribute
these events to audio or encoder backpressure, and do not change deadline
thresholds based on this evidence alone.

The first run's extra detected visual marker was checked against decoded ROI
pixels. At 13.100 and 13.133 s the 48x48 ROI averaged luma 255; it returned to
16 at 13.167 s, then became 255 again at 13.200 and 13.233 s before returning
to 16. Thus the extra detector transition corresponds to an actual split
bright interval in the encoded frames, not only a threshold crossing in the
analysis output. The workload event file has one scheduled marker for this
time; its current paint log does not timestamp every subsequent repaint, and
GDI paint completion is not compositor presentation. The exact cause remains
undetermined. Capture-side `SystemRelativeTime` correlated with per-frame ROI
state, plus paint-state transition events, is needed before calling this a
workload bug, compositor repeat, or encoder issue.

### CFR shutdown-boundary follow-up (2026-11-30)

The 120-second 60-FPS synchronization run above recorded four missed slots
after `stop_requested`, while the encoder reported available input capacity and
no backpressure. Source inspection showed that the scheduler remained active
until the disk monitor and capture/audio producers had stopped. The controller
now suppresses regular CFR deadlines as soon as the session enters `Stopping`;
the worker remains alive to drain queued media, and its existing final-pending-
frame path remains available. A focused unit test covers recording, stopping,
inactive-encoder, and final-frame-drain policy.

Two exploratory hardware runs were made with this change. The first used the
probe's in-process `motion` workload at 1280x720@60, 5 Mbps, for 35 seconds,
with audio disabled. It ended incomplete with 88 missed slots during active
recording (first at 0.642 s, last at 34.319 s), 2,010 video frames, and no
encoder-capacity shortages or backpressure. The largest reported conversion
submission was 6.373 ms. FFmpeg decoded the file, but strict cadence/FPS
verification failed. This run shows a separate active-recording 60-FPS
scheduling weakness; it must not be attributed to shutdown or hidden by the
shutdown-boundary correction.

The second used the independent frozen workload at 1280x720@60, 5 Mbps, for
30 seconds, with loopback-only audio. It completed with 1,802 video frames,
exact 60-FPS presentation cadence, zero missed slots, zero writer discards,
4,805/4,805 writer packets, and successful full FFprobe/FFmpeg verification.
The run manifest reports battery power (78% before and after), Power Saver,
Battery Saver off, and a 60.005-Hz internal display. The recorder binary was
from the local modified tree; the independent workload artifact was built from
the clean `aae34af8e472d8ba3d46b05fa1121f9e495230c0` checkout. This is a
successful exploratory battery run, not an official AC benchmark and not a
matched before/after comparison. Raw media and diagnostics remain local.

The focused scheduling policy change and the smoke result support stopping
regular CFR deadline production at the stop boundary, but the 35-second run
shows that active 60-FPS reliability still needs investigation. No general
60-FPS reliability claim is made.

### Analysis of the 88-slot active-recording failure

The preserved 35-second diagnostic was re-parsed event by event. All 88 miss
events were single-slot misses and were observed before the stop request. They
were spread through the run: 15/14/14/11/14/11/9 misses in successive 5-second
windows. Inter-miss spacing had a 328 ms median (37 ms minimum, 1.491 s
maximum), so the events were intermittent rather than confined to startup or
shutdown. At the observation point, the scheduler was 16.713–29.876 ms past the
last missed deadline (21.212 ms median, 28.662 ms P95). The previously reported
4.545 ms median and 13.209 ms maximum are lateness relative to the subsequently
emitted deadline, not relative to the missed deadline.

Every miss reported encoder input capacity available, zero backpressure
attempts, zero pending inputs, and a conversion submission maximum of 6.373 ms.
The run ended with 941 captured frames, 2,010 accepted/encoded/written video
frames, 88 missed slots, zero capture drops, and zero writer losses. Periodic
writer samples show queue high-water mark 4 packets, 458 us maximum WriteSample
latency and 256 us P95. These observations make encoder input saturation and
the media-writer queue unlikely explanations for this run; they do not establish
that GPU scheduling or all driver waits were idle.

The diagnostic includes aggregate wake-source counts (941 capture, 2,010
encoder-output, no audio notifications) and 1,196 timer-deadline wakeups, but it
does not timestamp each requested deadline, wait return, queue-drain interval,
or frame submission. It therefore cannot separate timer expiry delay from
thread ready delay or controller work. A bounded in-memory timing summary and
per-miss queue/previous-encode-call context have been compiled into the manual
recording probe for the next controlled capture; the normal desktop build does
not take the added QPC samples. No timer mechanism or thread priority has been
changed. The current machine is on battery, so no new matched
hardware matrix run was made during this analysis.

### 2026-11-30: 720p60 scheduler isolation (exploratory)

Five initial 35-second cases were run from a clean Release build at commit
`506723251c463acf970cfa46a3542de0a52adeb2`; cases with failures and their
controls were repeated. All used 1280x720, 60 FPS, 5 Mbps, the Power Saver
plan, Battery Saver off, and the internal 1920x1080 display at 60.005 Hz.
Power was battery throughout; charge readings fell from 63% to 52%. These
single-run/repeat smoke experiments are exploratory, not official performance
comparisons. No system power or scheduling settings were changed.

| Case | Workload / audio | Run results | Strict media result |
| --- | --- | --- | --- |
| A | In-process motion, sources disabled | 35 and 4 missed slots; both incomplete | Both MP4 files fully decoded |
| B | Independent motion, sources disabled | 6 misses/incomplete, then 0/complete | First failed CFR; repeat passed |
| C | In-process motion, loopback enabled | 4 and 4 missed slots; both incomplete | Both MP4 files fully decoded |
| D | Independent motion, loopback enabled | 0 and 0; both complete | Both passed CFR and full verification |
| E | Independent static, sources disabled | 15 and 12 missed slots; both incomplete | Both failed CFR; full decode passed |

All runs used the same Release recorder binary. The valid independent-workload
runs used workload SHA-256
`04e65788c2e62b67b825efc5e815b32c77987d0ad09d299e7cad85ff6fa04ac6`; their
inventory, recorder, and workload provenance matched. An earlier B attempt
with a stale inventory binary was preserved but excluded. The first A attempt
also used a stale, dirty probe binary and is excluded from the table.

The independent motion workload requested, generated, and paint-completed
2,100 updates in 35 seconds with zero reported missed updates. GDI paint
completion is not compositor presentation. The independent static workload
completed one paint update. The in-process motion workload completed about
1,110–1,130 paints over 36 seconds (about 31 updates per second), so it is not
the same rendering load as the independent 60-update-per-second workload.
Loopback-only runs initialized and started loopback successfully; disabled-source
runs disabled both microphone and loopback. The muxer still wrote generated
silent AAC blocks in disabled-source runs, so those runs contain no claim about
captured audio activity.

Across the clean runs, capture-drop and writer-loss counters remained zero and
writer accounting reconciled. The failed outcomes were due to CFR deadline
misses; they were not decode failures. Encoded video counts were 2,063–2,104
frames. Independent-workload CPU was approximately 0.44–0.55% normalized for
motion and 0.02–0.03% for static; this is workload-process CPU, not total-system
cost.

The probe timing summary showed deadline-observation maxima of about 16.9–30.8
ms in the in-process motion runs and 17.2 ms in the static runs. Their
deadline-wake-lateness P95 values were upper histogram buckets of 16.384 ms;
the corresponding maxima were 16.9–25.3 ms for in-process motion and 17.2 ms
for static. Wait-return-to-loop-entry P95 was at most 4 microseconds, and
pre-deadline controller-work P95 was at most 64 microseconds. These summaries
are bucket upper bounds, and the wake-lateness histogram combines timeout and
pipeline-notification returns. They cannot identify whether the late return was
a timer timeout, a delayed notification, or OS scheduling. The controller's
post-wait work and capture-queue drain measurements were short in these runs;
they do not explain the late observation by themselves.

The outcomes do not isolate one cause. In-process motion missed slots with and
without loopback; independent motion without sources failed once and passed on
repeat; loopback independent motion passed twice; static without sources failed
twice. Workload update rates differ between in-process and independent modes.
The results are compatible with wake timing contributing, but do not prove timer
granularity or audio notifications caused the misses. No wait mechanism, thread
priority, or production scheduling behavior was changed.

One separate WPR CPU-profile run was attempted around an in-process motion
recording. `wpr -status` was idle before collection; `wpr -start CPU -filemode`
and `wpr -stop` succeeded, but WPR reported 157,443 lost events and instructed
that the trace be recorded again. The 731,906,048-byte ETL is retained locally
but excluded from timing conclusions and was not analyzed. WPR was stopped and
idle afterward. A smaller or better-buffered scheduling trace is still needed.

Raw recordings, diagnostics, benchmark JSON, and the event-loss ETL remain in
the local `_diagnostics` evidence directory and are not part of the repository.
The next useful timing capture must distinguish timeout returns from
notification returns and correlate the relevant wait return with each missed
deadline before any timer change is considered.

### 2026-11-30: wait-source instrumentation refinement (hardware run deferred)

The local probe-only instrumentation was extended to distinguish a condition-
variable timeout, a notification received after blocking, and a generation
change observed before blocking. For deadline-armed waits it separately counts
early and on/after-deadline returns by source. It records QPC plan, wait-entry,
wait-return, and subsequent deadline-observation times, source notification
deltas, controller thread ID, and the four most recent entries in a bounded
eight-entry history when a CFR miss is reported. An unavailable previous encode
timestamp now has an explicit availability flag. The production desktop build's
wait path is unchanged; only the manual recording probe uses the added path.

The existing `CPU.light` profile was inspected and is available for a focused
scheduling trace. No new ETL was collected: the laptop was at 32% and discharging
before the Debug/Release validation; after that validation Windows reported
26% and discharging. The battery floor was crossed, so no recording matrix or
trace was started. This is an environment constraint, not a test result. WPR
remained idle. The requested independent-static A/B cases (audio disabled,
loopback idle, and continuous low-level PCM; two repetitions each), timer
microbenchmark, and ETW correlation remain pending. No timer mechanism or
production scheduling behavior has been changed, and no root cause is claimed.

### 2026-11-30: static timeout and timer A/B (exploratory, AC/Balanced)

The user authorized Balanced power and AC charging for short hardware
experiments. Windows reported AC present (`GetSystemPowerStatus`,
`ACLineStatus=1`), Balanced plan GUID
`381b4222-f694-41f0-9685-ff5bb260df2e`, and Battery Saver off. The same
recorder/workload executable hashes, 1280x720@60 profile, 5 Mbps, Windows
Graphics Capture, hardware H.264 MFT, independent static workload, audio
sources disabled, display timing, and power conditions were used for both
controller campaigns. These were exploratory A/B runs built from a dirty
diagnostic tree, not official baselines; the benchmark runner correctly
reported provenance ineligible. All reports and MP4 files remain under the
local diagnostics evidence directory.

| Wait path | Run outcomes | Frames written | Missed CFR slots | Decoded FPS | Recorder CPU normalized |
| --- | --- | --- | --- | --- | --- |
| Existing condition-variable wait | 3 incomplete / 0 complete | 1,877; 1,880; 1,920 | 223; 220; 180 | 53.63; 53.71; 54.85 | 0.09%; 0.11%; 0.31% |
| Probe-only high-resolution waitable timer + pipeline event | 3 complete / 0 incomplete | 2,098; 2,100; 2,100 | 0; 0; 0 | 60.00; 60.00; 60.00 | 1.51%; 1.79%; 2.08% |

All six files decoded. Each high-resolution-path recording passed strict CFR
media verification, reconciled 2,098–2,100 video samples and 3,496 audio
samples with zero discards, and reported a complete recording outcome. The
three existing-path runs were incomplete due to CFR misses, despite successful
decoding. Both paths used the same recorder executable SHA-256
`c04942ecea46d55548f03d7c6a6e8ea6fd277bb3c726ab1d08a5e7b091315d97` and
workload executable SHA-256
`8d365c854e85466f44cb24a1be379c1fe6f16d1d24e9c5daade8c2e7100eab71`.
The runner marked provenance ineligible because the recorder was built from
the diagnostic dirty tree while the inventory probe was clean. CPU differs
because the existing wait path failed to produce all requested frames; the
1.79% median on the high-resolution path is a complete 60 FPS workload and is
not a valid estimate of timer-only overhead.

The probe-only wait instrumentation reported deadline-wake P95 at an upper
histogram bucket of 2,048 us for the high-resolution path, with a 1,861 us
maximum in its first run. Existing-path missed-slot events recorded timeout
returns after the requested deadline. No production wait code or desktop
executable was changed. The opt-in mechanism uses a one-shot high-resolution
waitable timer and an auto-reset event while preserving the generation
counter; it is compiled only into `recording_probe` and activated only with
`SR_PROBE_HIGH_RES_WAIT=1`.

#### Timer-only QPC microbenchmark

`scheduler_wait_probe.exe` compared an isolated millisecond-rounded condition
variable, a standard one-shot waitable timer, and a high-resolution one-shot
waitable timer. It used absolute QPC deadlines, 10-second trials, three
repetitions per mode and frame rate, and randomized the three modes within
each repetition. It ran on the same AC/Balanced conditions. Results below are
the average of the three per-run quantiles; missed count is summed over the
three trials (30 seconds of observation per cell).

| FPS / wait method | Mean of run P50 lateness | Mean of run P95 lateness | Missed intervals / 30 s |
| --- | ---: | ---: | ---: |
| 15 / condition variable | 5.16 ms | 16.24 ms | 0 |
| 15 / standard timer | 5.92 ms | 16.60 ms | 0 |
| 15 / high-resolution timer | 0.394 ms | 0.780 ms | 0 |
| 30 / condition variable | 9.98 ms | 19.75 ms | 0 |
| 30 / standard timer | 7.30 ms | 16.84 ms | 0 |
| 30 / high-resolution timer | 0.433 ms | 0.879 ms | 0 |
| 60 / condition variable | 8.27 ms | 21.88 ms | 168 |
| 60 / standard timer | 7.67 ms | 17.89 ms | 94 |
| 60 / high-resolution timer | 0.441 ms | 0.886 ms | 0 |

The largest high-resolution timer wake lateness at 60 FPS was 3.993 ms. A
timer-only missed interval is counted when wake lateness reaches or exceeds
the next frame interval. `GetThreadTimes` returned 15.625 ms-quantized values
for these short, low-CPU trials, so the microbenchmark does not establish CPU
overhead. The integrated recorder process CPU values above include capture,
conversion, encoding, audio timeline, initialization, and shutdown work.

#### CPU.light trace and event correlation

The loss-free trace
`CPUlight-static-disabled-720p60.etl` covers 46.6669385 seconds and reports
zero lost buffers and zero lost events (`xperf -a tracestats`). The recording
process was PID 13924 and the controller thread was TID 1912. `xperf -a
cswitch -thread` reports 349,046 us cumulative CPU for that thread over the
trace. `xperf -a readythread -list` contains 3,819 ready events for TID 1912;
that list alone does not pair readiness with dispatch.

For the first missed slot, the probe recorded a requested deadline at QPC
109333485668 and timeout return at QPC 109333764183 (10 MHz), 27.852 ms late,
with no pipeline notification source delta. A bounded `xperf -a dumper`
window shows the controller thread transitioning from wait to ready and from
ready to running in under one millisecond around the late return; the trace
does not show 27.9 ms spent ready but unscheduled. It does not prove why the
timed wait remained blocked until then, and this single event is not a complete
ready-latency distribution. It supports testing the timer/wait path while
leaving wait expiration, spurious wake/re-wait, and other timing interactions
as possible causes. The ETL was collected on the existing condition-variable
path, not the experimental high-resolution path.

Commands included `wpr -status`, `wpr -profiledetails CPU.light`,
`wpr -start CPU.light -filemode`, `wpr -stop <local-etl>`,
`xperf -i <local-etl> -a tracestats`, `xperf -i <local-etl> -a cswitch
-thread`, `xperf -i <local-etl> -a readythread -list`, and a bounded
`xperf -i <local-etl> -a dumper -range <start-us> <end-us> -add_fieldnames`.
The local WPA/Exporter dependency issue remains; this CPU.light trace was
analyzed using xperf reports and a bounded event dump. No GPU-specific trace
or GPU-engine utilization was collected in this experiment.

The result justifies further matched validation of the probe-only wait path,
including motion, audio notifications, pause, cancellation, and shutdown. It
does not yet justify enabling the timer mechanism in the production desktop
recorder. CPU from the two controller paths is not an isolated timer-overhead
comparison because only the experimental path delivered the full frame count.

#### QPC-deadline hardening and isolated wait tests (2026-11-30)

The recording-probe wait now receives the absolute QPC deadline rather than
the controller's millisecond-rounded duration. It arms the one-shot timer from
the remaining QPC interval immediately before waiting. The opt-in high-
resolution wait is used only when an active CFR frame deadline can wake the
controller; idle, pause, and other non-deadline waits retain the condition-
variable path. Timer creation, arming, or wait failures fall back using the
remaining time to the same QPC deadline. A failed event signal is recorded;
the finite frame-deadline timer still bounds that wait. Timer cancellation is
checked and stale signaled timer state is drained before rearming. Generation
is reconciled again under the mutex after timer/event completion.

The probe implementation is compiled into an isolated Windows test executable
with test-only failure hooks, not into the production core. Its 12 tests cover
notification before and during waits, deadline expiration, creation/arm/wait
failure fallback, stale event and timer signals, multi-producer notifications,
a notification after timer selection, event-signal failure, and timer-cancel
failure. The focused tests and full registered suites passed in Debug and
Release: 316/316 in each configuration. Existing C4324 alignment warnings in
the bounded queues remain unchanged.

No new integrated recording campaign was run for this code revision. At the
time of validation, `GetSystemPowerStatus` reported AC disconnected and 80%
battery; Balanced was the active Windows power plan. The prior AC/Balanced
timer and recorder trials therefore remain evidence for the earlier candidate,
not for this QPC-deadline hardening. Production scheduling remains unchanged,
and the high-resolution path remains probe-only pending clean hardware
validation of motion, audio, lifecycle, CPU overhead, and frame reliability.

#### Clean Release scheduler validation on the target laptop (2026-11-30)

The QPC-deadline candidate was committed as `9337db46a8a01ee958003039729033e36ff74665`
on `feat/m0-m4-integration`, then rebuilt in Release from a clean tree. Recorder
SHA-256 was
`db05e847094fc1b64727f64707b93f0e7569753a061396b3e1b1ebd37735ed02`; frozen
workload SHA-256 was
`1e10aaf6e480d608d98210068a40da50c1071b9a18810ab62c3596223352b77d`. All
following campaigns were explicitly exploratory. Windows reported the
Balanced plan, Battery power, and Battery Saver off; AC was disconnected.
Battery fell from 71% to 63% across these short tests. These are not official
AC reference results.

The matched scheduler comparison used 1280x720 at 60 FPS, 5 Mbps, 35 seconds,
the same clean binaries and static workload, no input audio, and the same
Balanced/battery conditions. Three runs at 65% battery used the existing
condition-variable path; three runs beginning at 64% used the opt-in
high-resolution timer plus notification event:

| Wait path | Complete runs | Missed CFR slots | Decoded FPS range | Deadline-wake lateness P95 bucket |
| --- | ---: | ---: | ---: | ---: |
| Condition variable | 0/3 | 94, 84, 91 | 57.31–57.60 | 32.768 ms |
| High-resolution timer | 3/3 | 0, 0, 0 | 60.00 | 1.024 ms |

The high-resolution path's P99 lateness bucket was 2.048 ms, with per-run
maximum lateness of 3.674–5.251 ms. The condition-variable path's per-run
maximum was 25.124–25.967 ms. Percentiles are histogram bucket upper bounds.
The candidate therefore demonstrated a repeatable static 60 FPS reliability
improvement under these battery conditions. This does not establish lower CPU
or energy use: the condition-variable recordings were incomplete. Their
normalized process CPU readings were 1.27–1.40%, compared with 1.81–2.13% for
the successful high-resolution runs, and cannot be interpreted as a fair
efficiency comparison.

Additional high-resolution trials on the same clean Release build:

| Workload | Audio mode | Runs | Missed slots | Median normalized recorder CPU | Media / source result |
| --- | --- | ---: | --- | ---: | --- |
| Static 720p60 | Disabled | 3/3 | 0 each | 1.86% | Full decode passed; silent AAC track present |
| Static 720p60 | Loopback enabled, no playback | 3/3 | 0 each | 1.63% | Full decode passed; loopback reported 0 source packets |
| Flash/tone workload, 720p60 recording, 30 Hz workload | Loopback only | 3/3 at 36 s | 0 each | 2.61% | 18/18 generated markers; loopback observed 3,604–3,606 packets; full decode passed |
| Motion 720p60 | Disabled | 2/3 | 0, 0, 6 | 3.32% median of successful runs | One run was incomplete; its decoded video was 59.83 FPS |

The first static run used `AudioExpectation=absent` and failed only because the
recorder writes a continuous silent AAC stream when both input sources are
disabled. That failed evidence is retained locally. Repeating with the
container's actual expected AAC track produced the three successful results
above; no verifier threshold was changed.

The initial 35-second flash/tone campaign also produced a harness boundary
failure: audio queued 18 markers through the 35-second endpoint while the
visual scheduler reported 17 markers before stopping. All three files decoded
and had zero missed CFR slots, but the run reports were correctly marked
failed. Repeating for 36 seconds produced 18 expected and queued markers in
each run and passed. This validates active digital loopback capture and
recording integrity; the detector did not calculate decoded-content A/V
offset. The visual reference remains GDI paint completion and the audio clock
estimates queued render position, so this is not calibrated compositor or
physical playback synchronization.

The one failed motion run recorded six missed slots, no queue drops or writer
losses, and two encoder input backpressure/recovery episodes (maximum wait
1.089 ms). Miss events occurred after waits for encoder-capacity notifications
with no CFR deadline armed while input capacity was unavailable. The preceding
successful encode-call gaps were 32.860 ms and 111.586 ms; the MFT input
processing P95 was in the 16.384 ms histogram bucket. These observations make
encoder readiness and output cadence candidates for further investigation,
but do not prove causality. The other two motion runs passed, so active 60 FPS
motion reliability is still not established.

Campaigns and raw MP4s, diagnostics, inventory snapshots and CSV files are
preserved outside Git under the local `_diagnostics/m0-local-evidence`
directory; none are tracked. The source tree remained clean during those
runs. This machine reported approximately 63% battery at the end, Balanced
plan, and Battery Saver off. No system power plan change was needed because
Balanced was already active. No production scheduler switch, ETW trace, GPU
engine, thermal or energy measurement was made in this continuation.

M0 scheduler status: high-resolution QPC waiting remains probe-only. Static
60 FPS battery reliability is supported by matched exploratory trials;
motion reliability, same-controller lifecycle behavior, calibrated decoded
A/V synchronization, matched AC validation and timer energy/CPU overhead
remain open. Do not promote these battery runs to the official baseline.

#### Encoder-capacity wait audit (2026-11-30)

The existing local motion campaign was inspected before making code changes.
In its failed run, the two missed-slot diagnostics reported preceding waits
with no CFR deadline armed and an `EncoderInputCapacity` notification delta
of one. At the point of each miss the application input capacity was available
again; capture and audio queues were empty, with no capture drops, queue drops,
writer losses, or sink-write failures. The wait therefore resumed on a real
capacity notification, rather than demonstrating a lost notification in that
recorded run. The 32.860 ms and 111.586 ms intervals since the preceding
successful encode call remain unexplained by the recorded 0.911/1.089 ms
backpressure maxima. These counters cover different intervals and do not
establish that MFT execution or encoder output cadence caused the gap.

Source review did identify a separate check-to-sleep race: the controller
registered a capacity waiter before its frame submission, but that submission
could consume the last deferred-input slot. The final wait-planning check then
observed no capacity and disabled the CFR deadline without registering a
waiter. The final wait-planning path now uses the scheduler's atomic
check-or-register operation. This preserves bounded queues and the existing
notification path; it does not change encoder limits or frame-loss rules.

Two focused regressions model this interleaving at the scheduler and
controller-wake boundary. The full CTest suite passed 318/318 in both Debug
and Release after the change. The Release `recording_probe` and desktop
application both built successfully after the source change; final clean-commit
provenance will be refreshed after committing. The hardware correction has
not been retested. At validation time Windows reported Balanced power,
58% battery, and discharging. Do not treat the earlier battery motion trials
as validation of this correction or as official performance results.

Current conclusion: the source-level lost-wake opportunity is closed, but the
motion missed-slot cause and long encode-call gaps are not resolved. Repeat
the matched motion trial on AC with the corrected clean Release build and
retain a focused trace if a miss recurs.

#### Post-fix exploratory motion check (2026-11-30)

After commit `4e0695d22452a59701686c861a5f93c9215a11a4`, the Release recorder
was rebuilt with clean embedded provenance. A three-run independent motion
campaign at 1280x720, 60 FPS, 5 Mbps, 35 seconds, audio disabled used the
high-resolution timer path on Balanced battery power. The source tree was
clean. Recorder SHA-256 was
`e1b2660c2e5e8d0dac06173bd97dc8acc6347de86988feda0b3f2609fc410852`; the
frozen workload SHA-256 remained
`1e10aaf6e480d608d98210068a40da50c1071b9a18810ab62c3596223352b77d`.
Windows reported Battery power, Battery Saver off, and the Balanced plan.

| Run | Missed CFR slots | Decoded FPS | Frames | Normalized recorder CPU | Battery during run | Strict result |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 1 | 104 | 57.03 | 1,995 | 4.19% | 35% to 34% | Failed FPS/CFR |
| 2 | 215 | 53.86 | 1,886 | 3.77% | 34% to 33% | Failed FPS/CFR |
| 3 | 94 | 57.31 | 2,007 | 4.10% | 33% to 32% | Failed FPS/CFR |

All three files had complete packet timestamps and passed FFmpeg decoding;
the benchmark correctly rejected them for expected-FPS/CFR failures. No run
was dropped from the failure count. The probe reported the high-resolution
timer as available in each run.

At missed-slot events, the largest observed encoder-capacity backpressure
waits were 169.462 ms, 106.735 ms, and 111.660 ms. The largest intervals
between successful encode calls were 227.288 ms, 167.007 ms, and 159.690 ms.
The largest conversion-submission latency snapshots were 82.890 ms,
76.498 ms, and 150.690 ms. Per-run maximum timeout wake lateness was
197.714 ms, 151.241 ms, and 122.658 ms, despite P95 timeout lateness remaining
in the 1.024 ms bucket. These counters identify long-tail events but do not
attribute them to a single stage; no ETW trace was collected for this campaign.

The source-level final-wait registration fix is therefore not a motion
reliability fix by itself. These runs show substantial capacity stalls,
conversion-submission outliers, and occasional long timeout returns under
this battery workload. They do not establish whether the primary cause is
GPU-driver synchronization, encoder readiness, controller scheduling, or an
interaction among them. The prior 1/3 failure battery campaign and this 0/3
campaign also differed in run conditions over time, so their pass rates are
not an isolated A/B comparison of the code change.

At the end of this short campaign Windows reported 30% battery and
discharging. No further hardware trials were run. AC motion validation and a
focused, loss-free scheduling/GPU trace remain required before production
scheduler conclusions. Keep these runs exploratory; they are not a new
official baseline.

#### AC/Balanced motion validation after the capacity-handshake correction (2026-11-30)

The capacity-handshake correction was committed in `4e0695d22452a59701686c861a5f93c9215a11a4`; the report-only commit at the start of this campaign was `147adccc21ee9599a68e556e0cffef32459abe49`. Release binaries were built from a clean tree at the latter commit. Windows inventory snapshots at the beginning and end of runs reported AC power, the Balanced plan (`381b4222-f694-41f0-9685-ff5bb260df2e`), and Battery Saver off. The machine was charging. Battery percentage increased during the campaigns; those changes are not energy measurements.

All runs used the opt-in high-resolution wait path, the frozen independent motion workload, Windows Graphics Capture, hardware H.264 MFT, and disabled microphone and loopback audio. The recorder executable SHA-256 was `9f4bd496340a989b18f94c7ed6d82158e0e8d99c7428cc2a59046edb9dccaa4a`; the independent workload SHA-256 was `1e10aaf6e480d608d98210068a40da50c1071b9a18810ab62c3596223352b77d`. Source provenance was clean and matched commit `147adccc21ee9599a68e556e0cffef32459abe49`; the workload artifact retained its separately recorded clean Release provenance. The workload scenario revision was `f611ef74143f7468a9425c548daf956cc8cb6782dc4207661a81236e8ecb4b6e`.

| Recording profile | Runs | Recorder CFR misses | Decoded FPS | Recorder outcome and media validation | Workload result | Median recorder CPU | Median peak private / working set |
| --- | ---: | --- | --- | --- | ---: | ---: | ---: |
| 1280x720, 60 FPS, 5 Mbps, 35 s | 3 | 0, 0, 0 | 60.00 each | 3/3 complete; full media verification passed | 3/3 complete; 2,100 updates each, no misses | 1.74% | 181.5 / 176.0 MiB |
| 1280x720, 60 FPS, 5 Mbps, 120 s | 3 | 0, 0, 0 | 60.00 each | 3/3 complete; full media verification passed | 3/3 complete; 7,200 updates each, no misses | 1.35% | 181.5 / 176.2 MiB |
| 1920x1080, 60 FPS, 10 Mbps, 120 s | 3 | 0, 0, 0 | 60.00 each | 3/3 complete; full media verification passed | 2/3 complete; one run generated 7,198/7,200 updates (2 missed), other two generated all updates | 1.53% | 225.7 / 215.0 MiB |

The complete-recording frame counts were 2,100/2,101/2,099 at 720p35s, 7,201/7,200/7,201 at 720p120s, and 7,201/7,201/7,200 at 1080p120s. Recorder writer discards and CFR misses were zero in every run. At 1080p, all three recorder outputs completed and decoded at 60.00 FPS, but the benchmark harness correctly marked the first run unsuccessful because the workload generator missed two requested updates. Thus recorder/media correctness was 3/3; whole-harness success was 2/3. Do not count this as a fully successful 1080p benchmark campaign.

Maximum timeout-wake lateness observed per run was 0.954–1.108 ms for the 35-second 720p runs, 2.042–10.513 ms for 120-second 720p runs, and 4.442–13.494 ms for the 1080p runs. None produced a recorder CFR miss. These are maxima from the probe's timeout-wake measurements, not a complete causal attribution of controller scheduling or GPU execution.

This AC campaign did not reproduce the severe recorder motion failures seen in the earlier battery campaigns: the corrected candidate completed all 720p and 1080p recordings with no recorder CFR misses or writer losses. It does not prove that battery operation caused the earlier failures. The battery and AC trials were not matched in charge, temperature, background activity, and time; no CPU/GPU clock, thermal, GPU-engine, or ETW scheduling trace was collected here. At 1080p one workload-only update miss remains an independent harness reliability issue. The high-resolution scheduler is still opt-in and probe-only; production scheduling behavior was not changed.

Raw campaign manifests, diagnostics, resource samples, and recordings remain in the local evidence directory and are not committed. Matched idle/workload-only controls, battery-versus-AC comparison, focused GPU/CPU trace analysis, decoded-content A/V synchronization, lifecycle recovery, and production scheduler validation remain open. These exploratory results do not replace or revise the earlier official reference campaigns.

#### Independent diagnostic ZIP audit and production deadline wait (2026-11-30)

The independent review of `screen-recorder-m0-review.zip` corrected two
interpretations. The three battery motion MP4s all passed full FFmpeg decoding;
their benchmark runs failed the expected-FPS/CFR assertions. Their manifests
also report `provenance_matches=false` because the inventory executable
provenance did not match, so these remain exploratory rather than official
baseline evidence. One battery workload update was missed in run 3. The ZIP
README was corrected to preserve these distinctions; raw diagnostics and
recordings were not modified. Its CPU.light report belongs to an earlier static
AC test and cannot explain the battery motion stalls.

The diagnostic audit found 413 missed CFR slots across the three battery
motion runs. Of these, 340 slots in 152 events followed a wait with an encoder
capacity notification and no armed CFR timer; 73 slots in 12 events followed a
deadline timeout. This is temporal correlation, not proof that encoder
processing alone caused the losses. Final encoder queue-residence P95 upper
buckets were 65.536, 131.072, and 65.536 ms; ProcessInput P95 upper buckets
were 16.384, 32.768, and 16.384 ms. The maximum final capacity wait was
460.939 ms in the first run. Writer losses were zero and all files decoded.
The system was under approximately 93-94% memory load on both AC and battery,
so memory load by itself does not explain the power-condition difference.

The high-resolution QPC deadline wait was promoted from probe-only into the
shared `PipelineWakeSignal` path used by the production controller. It is used
only when a CFR frame deadline can wake the controller; queue-capacity waits,
idle/pause states, and other notification waits continue using the
generation-protected condition variable. Timer/event creation or arm failure
falls back to a condition-variable wait recomputed against the same absolute
QPC deadline. The existing opt-in recording-probe switch remains useful for
its A/B diagnostics. Production no longer rounds the CFR deadline to whole
milliseconds before choosing its wait path.

The focused production API test first failed to compile because the production
deadline wait did not exist, then passed after implementation. A second test
checks that a pipeline notification interrupts a one-second absolute deadline.
All 12 probe timer/concurrency tests also passed, including stale signals,
notification/timer races, injected failures, finite fallback, and concurrent
producers. Full CTest suites passed 320/320 in Debug and 320/320 in Release;
the desktop application, recording probe, unit tests, integration tests, and
probe-wait tests built in both configurations.

Exploratory hardware runs were made from a dirty Release tree after the change.
Windows reported AC connected and the Balanced plan at the start; the battery
charge was 67%. The post-run power-status check reported AC connected,
Battery Saver off, and 76% charge. All use the in-process synthetic motion
window, 1280x720 at 60 FPS, 5 Mbps, 35 seconds, and disabled input audio.
The probe opted into the same shared QPC timer/event wait implementation.

| Run | Captured frames | CFR frames | Missed slots | Dropped/writer losses | Outcome |
| --- | ---: | ---: | ---: | ---: | --- |
| Pause/resume lifecycle | 11 | 539 | 0 | 0 | Complete; strict probe/media validation passed |
| Stop while paused | 2 | 479 | 0 | 0 | Complete; strict probe/media validation passed |
| Motion 1 | 1,063 | 2,100 | 0 | 0 | Complete; full verification passed |
| Motion 2 | 1,073 | 2,100 | 0 | 0 | Complete; full verification passed |
| Motion 3 | 1,101 | 2,099 | 0 | 0 | Complete; full verification passed |

Each motion run reported hardware encoder mode, zero input backpressure,
zero queue/writer loss, and zero missed deadlines. These runs demonstrate the
timer-integrated probe path on this AC session; they are not a clean-provenance
benchmark, not the frozen independent workload, and not a controlled comparison
with the prior failed battery trials. The desktop binary built with the
production wait path, but the physical recordings were made through the local
probe harness. The battery-specific MFT/GPU/system-resource cause remains
unresolved, as do matched AC/battery tests, focused motion ETW/GPU traces,
same-controller recovery after startup failure, and long-duration calibrated
A/V synchronization. No power-plan or affinity settings were changed.

After commit `405d5035ab35398df2fac4451ee3071e6f5b58b1` was pushed, its clean
Release recording probe was rebuilt and one additional 35-second 720p60,
5-Mbps in-process motion run was performed on AC/Balanced with input audio
disabled and the probe high-resolution wait enabled. The binary reported
`working_tree=clean`; the wait reported timer availability. It captured 1,160
frames and encoded 2,098 CFR frames, with zero missed slots, drops,
backpressure, writer losses, or finalization failures. The recording outcome
was complete and the probe's full-media validation passed. This single clean
run supports that the committed candidate executes successfully on hardware;
it is not a repeated baseline and still uses the probe harness rather than
the desktop UI or the frozen independent workload.

#### Production deadline-wait diagnostics and saved A/V analysis (2026-11-30)

The production deadline-wait API now returns a structured result instead of
discarding everything except the notification boolean. The controller emits
one bounded per-session summary with timer availability at start/end, timer
and notification-event creation errors, QPC deadline wait count, high-resolution
timer-path count, fallback count, and the last fallback, wait, notification
signal, and timer-cancel error codes. It does not log per frame. Timer fallback
continues to recompute the remaining time against the original absolute QPC
deadline. Pipeline notification-source increments now occur inside the same
mutex critical section as the generation increment, so `probe_snapshot()`
reports source counts and generation from one consistent point. Counter reset
uses that mutex as well.

Focused Release validation passed: six `M4PipelineWake` tests and all 13
`PipelineWakeProbe` tests. The probe tests cover timer creation, arm and wait
failures, finite fallback, simultaneous/stale signal handling, multi-producer
notifications, and reusing one wake object across consecutive waits. After the
final timer-availability atomic and error-count changes, both Debug and Release
full builds succeeded and CTest passed 321/321 in each configuration. The
build emitted existing C4324 bounded-queue alignment-padding warnings.

The existing decoded-content reports were inspected directly from local JSON;
no recordings were made for this review. Five reports contain 165 matched
visual/audio markers, with no missing or extra audio markers. Their values are:

| Trial | Markers | Median absolute offset | P95 | Maximum | Linear-fit drift | Verification |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 30 s WASAPI pilot 1 | 15/15 | 16.7 ms | 22.7 ms | 36.7 ms | +21.68 ms/min | Not a long-duration test |
| 30 s WASAPI pilot 2 | 15/15 | 6.7 ms | 9.7 ms | 16.7 ms | +2.14 ms/min | Not a long-duration test |
| 30 s WASAPI pilot 3 | 15/15 | 13.3 ms | 32.7 ms | 46.7 ms | -72.90 ms/min | Not a long-duration test |
| 120 s, 30 FPS | 60/60 | 6.7 ms | 40.0 ms | 40.0 ms | +0.60 ms/min | Strict CFR and full decode passed |
| 120 s, 60 FPS | 60/60 | 10.0 ms | 10.0 ms | 10.0 ms | +10.71 ms/min | Full decode passed; strict CFR failed |

For the 120-second 60 FPS trial, signed offsets are approximately -6.7 ms
through the marker near 29 s, then approximately +10 ms from about 31 s onward.
This is a step close to one 60 FPS frame, not evidence of a steadily accumulating
offset. The reported linear-fit drift compresses that step into a misleading
single slope. The detector estimates 18.3 ms uncertainty for this report and
uses frame-quantized visual PTS and 10 ms audio analysis hops; compositor
scanout and physical audio endpoint latency are excluded. The 60 FPS media
fully decodes and its streams have 0 ms start and about 4 ms end-boundary
offset, but the media verifier reports one CFR gap event of 83.334 ms, so this
trial does not pass strict recording correctness. The 30 FPS file fully decodes,
passes CFR, and has 6.679 ms end-boundary offset. These results characterize
decoded synthetic markers and container timing, not physical audiovisual
synchronization.

#### Current battery-conscious validation status (2026-11-30)

At the time of the latest local check the machine was discharging at an
estimated 65% battery; no additional recording or benchmark was started. The
source audit shows `SessionController::start()` accepts only the Idle state,
reinitializes capture, audio, encoder and mux components, resets per-session
counters, and the startup rollback path drains all three queues, stops/join
threads, shuts down the encoder and aborts the partial writer before returning
the state machine to Idle. The shared capture object recreates its internal WGC
implementation on `initialize()`, while audio and encoder initialization
explicitly call their shutdown paths first. This makes same-instance recovery
plausible from source, but no same-`SessionController` hardware recovery has
yet been executed; keep that acceptance item open.

The desktop GUI executable is present in the local Release build, and the
production code compiles as part of that target. A GUI start/pause/resume/stop
recording was not performed: the desktop app captures the full monitor and a
clean synthetic-only display could not be guaranteed from the current desktop
state. Do not treat probe recordings as desktop UI validation, and do not
replace the installed app or shortcut. Run this short manual UI check only on
a prepared synthetic desktop: start a local build, record briefly, pause,
resume, stop, and independently verify the resulting local MP4 plus its
diagnostics.

M0 exit status after this update: production timer diagnostics and
notification-count synchronization are implemented and full Debug/Release
validation passed. Same-controller recovery on hardware, desktop UI recording,
stop-boundary verification, and a long calibrated A/V trial remain open. Matched
battery/AC resource attribution remains exploratory
hardware characterization, not a reason to change timer or encoder behavior
without new evidence. Raw recordings and ETLs remain local.

#### Same-controller recovery and final local checks (2026-11-30)

The local Release probe was rebuilt from the `9fe88d140169332cd119943666cb7a415f6a72d0`
tree with the current uncommitted fallback-diagnostic and same-controller
probe changes. Its build event correctly reports `working_tree=dirty`; these
hardware results are exploratory and are not clean-provenance benchmarks.

Two consecutive 8-second 640x360@15 static, no-audio sessions on one
`SessionController` both completed. Each wrote 120 CFR frames, had zero missed
slots, queue drops, writer losses or finalization failures, and reported the
high-resolution timer available at session start and end. FFmpeg decoded both
files successfully. A second same-instance test suppressed WGC delivery: the
watchdog classified session 1 as `failed_partial_kept` after 20,243 ms from
request (20,000 ms active timeout), with 75 suppressed callbacks and no audio
queue loss. Session 2 then completed a 21-second 640x360@15 recording with 315
encoded frames, zero missed slots/drops and successful full FFmpeg decoding.
Its timer was available at both session boundaries. The deliberately failed
first session remains a failure-path artifact, not a successful recording.

The independent marker detector was run against existing generated references
and passed zero, positive and negative offsets, known drift, missing/duplicate
markers, timestamp offsets/AAC priming, and 15/60 FPS cases.

A new 120-second requested 1280x720@60, 5-Mbps loopback-only A/V run was
attempted as a smoke-class experiment from the dirty tree on AC/Balanced with
Battery Saver off. It stopped after 40.733 seconds when the recorder's terminal
capture-queue-loss guard fired: 1,240 captured frames, 2,444 encoded/written
frames, 7 queue drops, zero missed CFR slots, zero writer loss, and reconciled
writer accounting. Full FFmpeg decode and continuous stream timing passed, but
the duration and complete-recording assertions failed. The independent
workload logged 1,258 generated updates out of 3,600 requested, one missed
update, and 21/21 scheduled tone markers. Independent decoded-media analysis
matched 20/20 visible/audio markers: median signed/absolute offset +3.33 ms,
P95 absolute error 20.5 ms, maximum 30.0 ms, linear-fit drift +27.81 ms/min,
and detector uncertainty 18.33 ms. This short, incomplete trial is exploratory;
its GDI visual timestamp limitation and detector uncertainty still apply. The
recording and all raw diagnostics remain local under
`m0-local-evidence/avsync-live-20261130/m0-final-120s-60fps/`.

The subsequent short pause/resume plus second-session probe did not exercise
that lifecycle: the recorder immediately reported `disk_space_low` in both
sessions and preserved zero-byte partial files. At the follow-up check, C: had
about 65 MiB free, below the recorder's 500-MB safety floor. No evidence files
were deleted. Further recordings and long-duration tests were stopped to avoid
writing into a critically low-space volume. Resolve disk capacity before
retrying pause/resume, stop-while-paused, stop-boundary or ten-minute tests.

The actual desktop GUI flow was not exercised. The user authorized screen
content capture, but both available UI automation runtimes failed during
initialization with `The system cannot find the path specified`, before a
window could be selected or any UI action taken. The Release and Debug desktop
executables build, but that is not runtime GUI validation. Do not modify the
installed application or shortcut; resume GUI validation when the automation
runtime is usable, using the local Release executable.

Final local validation for these source changes: Release and Debug builds of
`ScreenRecorder`, `recording_probe`, and test targets succeeded; full CTest
passed 322/322 in each configuration. Existing C4324 bounded-queue alignment
padding warnings remain. M0 stays open: the same-controller normal and
watchdog-recovery paths passed on the probe, but pause/resume and stop-while-
paused remain unverified due to the disk guard; actual desktop UI, stop-boundary
hardware validation, and sustained calibrated A/V remain pending. The battery
motion regression is still an unresolved limitation, and the incomplete
120-second attempt above is preserved as a failure rather than excluded.

#### Clean-provenance recovery and A/V runs (2026-11-30)

After evidence storage recovered, clean Release binaries were rebuilt from
commit `ba17b9dacffbe058dc7d443dc5183f52c2765ea8` (`working_tree=clean`). The
following new local evidence supersedes the earlier dirty-tree and low-disk
attempts for the listed cases; raw MP4s and detailed diagnostics remain outside
Git.

Same-controller lifecycle probes:

- Missing-video watchdog followed by recovery: session 1 ended as the expected
  `failed_partial_kept` after 20,535 ms from request (20,533 ms active against
  the 20,000 ms active timeout); four WGC callbacks were suppressed and no
  audio queue drops occurred. Session 2 on the same controller completed at
  640x360@15 with 315 encoded frames, zero drops/writer losses, and successful
  full FFmpeg decode.
- Pause/resume followed by a second session: pause and resume were observed;
  both sessions completed. The second session wrote 180 frames with no loss.
  Both resulting MP4 files independently decoded with FFmpeg exit code 0.
- Stop while paused: completed 640x360@15 output with 90 frames and zero
  drops; full FFmpeg decode passed.

Clean 120-second digital A/V trial: 1280x720@60, 5 Mbps, loopback-only,
Balanced plan, AC, Battery Saver off, commit above, Release binaries, and no
ETW instrumentation. The complete recording measured 120.042646 s, contained
7,202 video frames at 60 FPS, had zero CFR gaps, zero missed slots, zero queue
drops and zero writer losses, and passed full FFmpeg decoding. CPU time was
14.844 s (1.009% normalized across 12 logical processors); sampled peak private
bytes were 190,881,792 and peak working set was 186,523,648 bytes. The marker
analysis matched 60 audio/video pairs; it also reported three video-only
transitions, which remain unexplained and were not filtered away. Median signed
offset was -6.667 ms, median absolute error 6.667 ms, P95 absolute error 10 ms,
maximum 23.333 ms, fitted drift -5.99 ms/min, and detector uncertainty 18.333
ms. Container A/V start offset was 0 ms and end offset 9.329 ms. This is
digital synthetic-content timing; visual timing is GDI/frame-quantized, and
physical display, speaker, or microphone latency was not measured.

Clean 10-minute digital A/V trial: same 1280x720@60, 5 Mbps loopback-only
profile, Balanced plan, AC, Battery Saver off, clean Release commit, and no ETW
instrumentation. The container duration was 600.021313 s; all 36,000 frames
were written, audio/video start offset was 0 ms and end offset 4.663 ms. Full
FFmpeg decode, audio continuity, packet accounting, and all media checks passed
except strict CFR cadence: one 33.333 ms gap at approximately 323.783 s
produced 59.9983 FPS and an `incomplete` outcome. There were no capture queue
drops, writer losses, encoder backpressure events, or terminal failure. The
single miss followed a loopback notification wait; the event recorded a 35.509
ms gap since the previous successful encode call, but no encoder backpressure
or queued capture at that point. This correlation does not establish the
cause. The workload requested 600 seconds and reported 600.01665 seconds of
measured media time. CPU time was 104.95 s (1.455% normalized), sampled peak
private memory 182.2 MiB and working set 178.1 MiB; writer queue high-water was
3, with 96,001/96,001 packets accepted/written and none discarded.

The ten-minute decoded-marker analysis found 303 video transitions, 300 audio
markers and 300 matched pairs, plus three unexplained video-only transitions.
Median signed and absolute offset were about +20 ms, P95 23.333 ms, maximum
50 ms, fitted drift -0.031 ms/min, and detector uncertainty 18.334 ms. This
does not measure physical audiovisual latency. Preserve the extra transitions
as an unresolved detector/source finding.

The latest desktop application UI run remains blocked: both available UI
automation runtimes failed before selecting a window with a native-pipe
initialization error. No desktop UI action or recording was performed. GUI
start/pause/resume/stop validation therefore remains open; the probe lifecycle
results above do not substitute for it. Stop-boundary race validation and
battery-dependent motion reliability also remain open. Do not close M0 based
only on these successful probes; the ten-minute strict-CFR failure is retained
as a reliability failure.


#### Focused audit of 10-minute miss and A/V evidence (2026-11-30)

The original benchmark manifests and resource-sample CSVs were checked against
the summary values. The earlier paragraph accidentally copied the 10-minute
CPU total into the 120-second result. Correct values from the manifests are:

| Run | Process CPU time | Normalized CPU | Peak private bytes | Peak working-set bytes |
| --- | ---: | ---: | ---: | ---: |
| 120-second 720p60 | 14.84375 s | 1.009% | 190,881,792 | 186,523,648 |
| 600-second 720p60 | 104.953125 s | 1.455% | 191,090,688 | 186,765,312 |

The 120-second resource CSV contains 121 samples and the 600-second CSV 593
samples; the corresponding final cumulative CPU readings agree with their
benchmark manifests. The process CPU sampler excludes the workload process.

The 10-minute strict-CFR miss remains one event at approximately 323.783 s.
Its diagnostic records a preceding loopback-notification wait, a 20.8875 ms
wait-return lateness relative to the frame deadline, and a 35.509 ms gap from
the prior successful encode call. At that observation, encoder capacity was
available, encoder queue depth and capture queue depth were zero, no encoder
backpressure was active, and the loopback queue depth was two. This locates the
miss but does not identify why the controller observed it late; no causal fix
is justified from this single event.

The three extra visual detections in each recording were localized by checking
the decoded ROI luma around the detector timestamps. In each case, the intended
150 ms bright flash contains a single dark decoded frame followed by another
bright frame, which the threshold detector counts as a second rising edge:

- 120-second run: around 29.133 s, 35.133 s, and 37.100 s.
- 600-second run: around 89.033 s, 91.067 s, and 479.067 s.

This confirms a one-frame dark interruption in the recorded ROI for those six
markers; it does not establish whether the transient originated in workload
painting, desktop composition/capture, or later frame handling. The extra
transitions are therefore retained as unmatched visual events, not dismissed
as detector false positives. Existing estimates remain based on 60/60 and
300/300 matched pairs respectively, with the documented 18.33 ms measurement
uncertainty and GDI/frame quantization limitation.

The deterministic stop-boundary policy unit test
`M4FixedFramePacer.StopsRegularCfrDeadlinesAtStopRequestButAllowsDrain`
checks that regular CFR scheduling stops after the recording-state gate while
permitting the existing final pending-frame drain. It does not exercise a
concurrent stop arriving between the controller state check and encode
submission. That race remains open; no threaded stop-boundary hardware test was
run in this battery-only continuation.

Desktop UI validation remains a short manual check when desired: open the
locally built Release `ScreenRecorder.exe` without replacing the installed
copy; start a brief recording on a synthetic-only desktop, pause, resume, stop,
then start and stop a second recording. Independently decode both MP4s and
inspect their production diagnostics. No screen recording was started in this
continuation, and no assistance from the user is needed while that test runs.


#### Native desktop UI smoke and CFR stop-admission validation (2026-12-01)

The regular CFR stop-boundary race now has an explicit state-machine
linearization point. `SessionMachine::try_begin_regular_video_submission()`
checks and admits a regular slot while holding the state mutex briefly; GPU and
MFT work proceeds after releasing the mutex. A slot admitted before the Stop
transition may complete using its pre-stop PTS. A slot attempting admission
after Stop is rejected. The final pending-frame drain remains a separate path.
The latch-based regression
`SessionMachineTest.StopBetweenRegularFrameAdmissionAndSubmissionIsLinearized`
forces Stop between admission and the simulated submit, verifies the admitted
slot can complete, and verifies subsequent regular admission is rejected. It
does not emulate a full controller, GPU, or MFT execution race. The existing
full Debug and Release CTest runs at commit `75a02646d6b8283c7dd7573bb5f6795c96644dd8`
both passed 323/323 tests.

A local Release-only `ScreenRecorderUiSmoke` build exercised the native
Win32 application controls using `desktop_ui_smoke.exe`: Start, Pause, Resume,
Stop, then a second Start and Stop. The helper identifies the child process
window by PID and class, clicks the existing button controls, waits for their
enabled/caption states, and leaves the installed recorder and shortcut
untouched. This test target uses the same application UI and handlers but
compile-time disables microphone, loopback, and camera capture and redirects
output to a dedicated local evidence directory; it is not a run of the normal
production executable with the user's persisted camera setting.

The first stricter cover attempt aborted before launching the app when its
whole-desktop pixel check failed. A subsequent run reasserted the opaque
synthetic cover and passed 5x5 virtual-desktop coverage checks before each
recording and UI transition. It produced two recordings in
`m0-local-evidence/desktop-ui-smoke-75a0264-r3/`. Both diagnostics report
`session_stop status=complete`, Intel Quick Sync H.264, zero missed CFR slots,
zero video/audio losses, zero writer discards, and successful encoder drain and
finalization. Full FFmpeg decode returned exit code 0 for both MP4s. Each has
1280x720 H.264 at 30 FPS and silent AAC (mean/max decoded volume -91 dB, as
expected with audio capture disabled). The first is about 5.09 seconds and the
second about 3.07 seconds. One-second decoded-frame samples had whole-frame and
bottom-30-pixel mean luma of 35.01 and 35 respectively throughout both files,
consistent with the synthetic purple cover; this is a sampled content check,
not a frame-by-frame forensic proof. The previous failed cover attempt is
preserved locally and was not treated as a recording result.

The persisted `%APPDATA%\\ScreenRecorder\\settings.ini` SHA-256 after the run
is `947F490641110541693E1D56E6F7E218F98195C2C6745B0B5F22D658CC0D8E1F`, equal
to the recorded pre-run hash. No persistent recorder setting changed. The test
was on battery (`power=Battery` in both session diagnostics) and is functional
GUI evidence only, not an official performance result. The synthetic capture
test does not validate user-selected microphone or loopback audio.

M0 remains open. The unexplained single CFR gap in the prior ten-minute trial,
the separately documented battery motion failures, and full-controller
concurrent stop/teardown validation remain tracked. Do not treat the
deterministic admission test as proof that all hardware interleavings are
resolved.


#### Production desktop executable smoke and resource reconciliation (2026-12-01)

The original resource evidence was re-read from the local
`final-clean-120s-60fps` and `final-clean-10min-60fps` manifests and
`resource-samples.csv` files. The two runs do not have duplicate CPU values:
the 120-second manifest reports 14.84375 process CPU seconds and 1.009%
normalized CPU; the 600-second manifest reports 104.953125 seconds and
1.455%. Their resource CSVs contain 121 and 593 samples respectively. The
last sampled cumulative CPU values are 14.78125 s and 104.796875 s because the
last one-second sample precedes process exit; each manifest's final process
CPU measurement is the authoritative campaign total. Normalization is process
CPU divided by elapsed wall time and 12 logical processors. The corrected
table above is consistent with the source manifests; no measurement change
was needed in this continuation.

The clean local Release production executable was exercised in the interactive
Windows session without replacing the installed application or changing the
shortcut. A temporary full-virtual-desktop synthetic cover passed a 5x5 pixel
grid check before the test and before the UI actions. Using the normal persisted
settings (720p30, camera overlay enabled, production microphone and loopback
defaults), the native controls completed Start, Pause, Resume, Stop, followed
by a second Start and Stop. Both sessions report `status=complete`, Intel
Quick Sync H.264, successful microphone and loopback startup, zero scheduled
video drops, zero audio loss, zero writer loss/discard, and successful encoder
drain and finalization. FFmpeg decoded both MP4s with exit code 0. They contain
1280x720 H.264 and 48 kHz stereo AAC. This was a brief functional check on
battery, not an official performance or audio-quality test. Recordings remain
local; no audio or camera content was exported. The settings file SHA-256 was
identical before and after the run, and the settings file was not edited.

The production executable SHA-256 was
`1AEE5A8A0319212233AA258D2B3F1938E4DE3E395C7CA5DE6DA706F49DCF078A`; its
embedded source commit was `75a02646d6b8283c7dd7573bb5f6795c96644dd8`.
The later `1032b8f` commit changed only the test helper and documentation, so
the production source represented by that binary is unchanged from the
reviewed candidate. The normal desktop runtime gate is now satisfied for this
short lifecycle flow. Long-run strict CFR still failed once in the existing
ten-minute trial; battery motion reliability remains separately unresolved.


## M0 closure handoff (2026-12-01)

**Status: closed with documented limitations.** The M0
hardware inventory, measurement workflow, M4.1 integration, recording-path
correctness fixes, baseline campaigns, and desktop runtime smoke are complete
to the extent supported by the evidence below. The remaining defects and
measurement limits are retained as explicit follow-up items. The ten-minute
confirmation recording is intentionally skipped; its existing strict-CFR
failure is not waived or reclassified as a pass. No more benchmark or long
recording is required to prepare this review.

### Consolidated validated reference profiles

| Reference group | Conditions and outcome | Median recorder CPU | Median peak private / working set |
| --- | --- | ---: | ---: |
| 640x360@15, 1 Mbps, static | 3 x 120 s, AC, Power Saver plan, Battery Saver off; clean Release provenance; 3/3 complete, strict verification and full decode pass; zero missed CFR slots and writer/capture losses | 0.890% | 149.1 / 129.9 MiB |
| 1280x720@30, 5 Mbps, scrolling | 3 x 120 s, same AC campaign conditions; clean Release provenance; 3/3 complete, strict verification and full decode pass; zero missed CFR slots and writer/capture losses | 1.892% | 182.5 / 178.8 MiB |
| 1920x1080@60, 10 Mbps, motion | Original AC/Power Saver reference: 3 x 120 s; 3/3 full-harness successes, clean provenance, strict verification and full decode; zero missed CFR slots or writer/capture losses | 2.888% | 226.4 / 216.8 MiB |
| 1920x1080@60, 10 Mbps, independent motion | Later AC/Balanced retest: 3 x 120 s; recorder media 3/3 complete with zero recorder CFR misses or writer/capture losses, but one workload run missed two requested updates (whole-harness success 2/3) | 1.53% | 225.7 / 215.0 MiB |
| 1280x720@60, 5 Mbps, independent motion | Later AC/Balanced retest: 3 x 120 s; media and workload verification passed 3/3, zero recorder CFR misses or writer/capture losses | 1.35% | 181.5 / 176.2 MiB |

CPU utilization and memory values are recorder-process measurements, not
whole-system energy results. The static case encoded repeated CFR frames from
one to three captured images; this is an M4.2 candidate opportunity, not a
measured energy saving. Battery campaigns are exploratory and not comparable
to the AC reference groups. The earlier battery 720p60 motion failures remain
valid negative evidence despite successful AC groups.

### Exit checklist

| M0 deliverable | Closure status | Evidence boundary / follow-up |
| --- | --- | --- |
| Hardware inventory and runtime capability reporting | Complete | Dell i7-1255U / Iris Xe inventory observed; MFT candidates, negotiated profile and exercised hardware MFT are distinguished |
| Integrated M0 + M4.1 production scheduler | Complete for review | Production QPC deadline wait integrated with safe fallback and bounded diagnostics; no global timer-resolution request or busy wait |
| Independent workload, provenance and strict benchmark validation | Complete | Frozen independent workload and campaign manifests used; preserve the noted battery inventory-provenance mismatch |
| Encoder, writer, quiet audio and common media origin | Validated in tested cases | Quick Sync H.264 exercised; active loopback and writer drain fixes passed their documented probes |
| Repeated reference performance profiles | Complete with scope limits | AC 360p15, 720p30 and 1080p60 groups above; later AC 720p60 retest; no matched idle/workload-only system-energy attribution |
| A/V content and sustained recording evidence | Partial, documented | 165/165 markers in earlier reports and 300/300 in the ten-minute trial; low fitted drift, but six extra one-frame dark interruptions remain; physical display/speaker latency is out of scope |
| Startup recovery, pause/resume, stop-paused and desktop UI flow | Validated in tested cases | Same-controller watchdog recovery probes and normal Release GUI Start/Pause/Resume/Stop/second-session smoke passed; installed application and shortcut were not replaced |
| Concurrent stop/teardown race | Open follow-up | Deterministic state-machine admission test passes; complete controller/GPU/MFT stop interleaving has not been exercised |
| Strict sustained 60 FPS reliability | Accepted known limitation; [issue #167](https://github.com/priyanshuchawda/screen-recorder/issues/167) | Existing ten-minute 720p60 recording has one CFR gap at approximately 323.783 s; no cause established. Confirmation run skipped by instruction |
| Battery motion reliability | Accepted known limitation; carry into M5; [issue #168](https://github.com/priyanshuchawda/screen-recorder/issues/168) | Three failed battery 720p60 runs and 413 missed slots; battery/AC trials were not fully matched and cause remains unproven. Do not claim battery 60 FPS motion is validated |
| GPU engine, energy and thermal attribution | Accepted measurement limitation; [issue #170](https://github.com/priyanshuchawda/screen-recorder/issues/170) | Quick Sync execution is verified; precise Video Encode utilization, package energy, thermal flags and recorder-attributable battery energy remain unavailable or incomplete |
| Full-controller concurrent stop/teardown | Accepted validation gap; [issue #169](https://github.com/priyanshuchawda/screen-recorder/issues/169) | Deterministic admission test passes, but full controller/GPU/MFT teardown interleavings have not been exercised |

### Branch, provenance and review boundary

At the start of this closure-note update, branch `feat/m0-m4-integration` had
a clean working tree and local HEAD matched `origin/feat/m0-m4-integration` at
`fe60163375b9ce6c9ffdf812d5a2131d748d84fa`. A fresh fetch confirmed
`origin/main` at `5162abd42ae13b9966b53d39c9051928d9ba9b0f` is an ancestor; the
integration branch was 64 commits ahead and had not been merged. Subsequent
closure-note corrections were documentation-only commits. Since production
executable commit `75a02646d6b8283c7dd7573bb5f6795c96644dd8`, the only changed
paths are this hardware report and `tests/manual/desktop_ui_smoke.cpp`; the
production source is unchanged. The desktop binary SHA-256 and embedded commit
are recorded above.
The full Debug and Release suites each passed 323/323 at `75a0264`; the later
changes were the local UI helper and documentation. The helper was rebuilt and
executed, and the production Release executable completed the short GUI flow.

Raw MP4s, ETLs, manifests, and detailed diagnostics remain local and were not
added to Git. No further long recordings or benchmarks were run for this
closure handoff. M0 is submitted for final independent acceptance; merge into
`main` and M4.2 implementation wait for that review. After acceptance, move to
M4.2 adaptive capture/encoding. Carry battery motion reliability into M5 along
with deeper GPU, CPU, memory, power, and energy optimization work.
