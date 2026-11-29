# M0 source and API manifest

This manifest records the documentation scope used by the hardware inventory
and profiling work. Vendor data supplies context; the recorder's capability
claims must come from the runtime Windows/driver queries listed here.

| Source | Sections or API contract used | Applies to | Evidence role |
| --- | --- | --- | --- |
| [Intel Core i7-1255U specifications](https://www.intel.com/content/www/us/en/products/sku/226259/intel-core-i71255u-processor-12m-cache-up-to-4-70-ghz/specifications.html) | Hybrid core counts, cache summary, graphics/media feature context | Target machine reference | Vendor specification only |
| [Intel 64 and IA-32 SDM](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html) | CPUID leaf 0/1/7 and extended leaves; XSTATE/OSXSAVE feature reporting | Safe CPU identity and SIMD availability | Architectural interpretation; CPUID is queried locally |
| [Intel Optimization Reference Manual](https://www.intel.com/content/www/us/en/developer/articles/technical/intel64-and-ia32-architectures-optimization.html) | Hybrid scheduling, cache/memory behavior, software optimization guidance | Later M5 scheduling and CPU work | Hypothesis source; benchmark required |
| [GetLogicalProcessorInformationEx](https://learn.microsoft.com/windows/win32/api/sysinfoapi/nf-sysinfoapi-getlogicalprocessorinformationex) | `RelationProcessorCore`, `RelationCache`, variable-size records and group masks | Core/cache topology | Runtime observed |
| [GetSystemCpuSetInformation](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-getsystemcpusetinformation) | CPU Set ID, group/logical index, efficiency class, LLC/NUMA and allocation flags | Logical processor map | Runtime observed; class values are not universal P/E labels |
| [GetEnabledXStateFeatures](https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-getenabledxstatefeatures) | OS-enabled AVX extended state | AVX2/FMA usability | Runtime observed together with CPUID |
| [MFTEnum2](https://learn.microsoft.com/windows/win32/api/mfapi/nf-mfapi-mftenum2) and [MFT_ENUM_ADAPTER_LUID](https://learn.microsoft.com/windows/win32/medfound/mft-enum-adapter-luid) | Hardware transform enumeration associated with a DXGI adapter LUID | H.264/HEVC encoder candidates | Runtime candidate enumeration, not profile negotiation |
| [Media Foundation encoder type negotiation](https://learn.microsoft.com/windows/win32/medfound/media-type-negotiation-on-the-encoder) | Input/output media type negotiation and transform initialization | Exact codec profile | Negotiated only when the recorder accepts the requested profile |
| [DXGI QueryVideoMemoryInfo](https://learn.microsoft.com/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiadapter3-queryvideomemoryinfo) | Segment budget, current usage and reservation availability | UMA/local/non-local GPU memory | Dynamic runtime snapshot |
| [D3D11 CheckVideoProcessorFormatConversion](https://learn.microsoft.com/windows/win32/api/d3d11_1/nf-d3d11_1-id3d11videoprocessorenumerator1-checkvideoprocessorformatconversion) | Input/output DXGI format and color-space pair | BGRA to NV12 conversion | Runtime candidate-pair query; not proof that a color space was selected or exercised |
| [IAudioClient3 shared engine periods](https://learn.microsoft.com/windows/win32/api/audioclient/nn-audioclient-iaudioclient3) | Supported range at initialization and current shared engine period after Start | Microphone and loopback initialization | Runtime observed per endpoint/source |
| [QueryDisplayConfig](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-querydisplayconfig) and [advanced color info](https://learn.microsoft.com/windows/win32/api/wingdi/ns-wingdi-displayconfig_get_advanced_color_info) | Active source/target paths, signal timing, rotation, output technology, advanced color | Display refresh/HDR context | Runtime observed; target adapter LUID is compared to D3D adapter |
| [GetSystemPowerStatus](https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-getsystempowerstatus) | AC/DC, battery percentage/flags, saver state and unknown sentinels | Recording power context | Runtime snapshot; unknown values stay unavailable |
| [WPR command-line reference](https://learn.microsoft.com/windows-hardware/test/wpt/wpr-command-line-options) and [GPUView](https://learn.microsoft.com/windows-hardware/drivers/display/using-gpuview) | Profile selection, trace start/stop, file-mode limits and GPU scheduling timelines | M0.4 profiling | ETW experiment; trace is not yet captured |
| [Intel VTune Profiler](https://www.intel.com/content/www/us/en/developer/tools/oneapi/vtune-profiler.html) | Hotspots and supported collection modes | CPU hotspot investigations | Installed CLI verified locally; collection not yet run |
| [FFprobe](https://ffmpeg.org/ffprobe.html) and [FFmpeg](https://ffmpeg.org/documentation.html) | Stream/packet metadata and complete decode | Independent output validation | Per-recording validation; not a hardware capability query |
| [Dell Inspiron 15 3520 manuals](https://www.dell.com/support/product-details/en-py/product/inspiron-15-3520-laptop/resources/manuals) | Platform/service context only | Target chassis and battery/storage behavior | Vendor reference; do not alter firmware/storage mode to obtain telemetry |

## Deliberately not inferred

- A datasheet feature does not prove the installed driver exposes it.
- MFT enumeration does not prove a resolution/FPS/bitrate profile negotiates.
- A negotiated profile does not prove sustained hardware encoding or valid output.
- DXGI memory budget/usage is not GPU engine utilization.
- Battery percentage is not recorder-attributable energy consumption.
- A global MFT fallback is reported with unknown adapter association.
- SMART/NVMe details unavailable behind Intel RST/VMD remain unavailable; BIOS
  storage mode is not changed to collect them.
