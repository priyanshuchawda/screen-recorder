# Native D3D12 H.264 reference experiment

This isolated executable preserves and makes repeatable the native D3D12 H.264 feasibility result on the Intel Iris Xe. It is an experiment, not a ScreenRecorder production backend.

## Provenance and licenses

- Encoder implementation: [`artemiuzzz/DX12VideoEncoding`](https://github.com/artemiuzzz/DX12VideoEncoding), pinned to commit `858d0f2bd3a2f95d90fe388537302e6bcedf3d67`.
- Upstream project license: [`LICENSE.upstream.txt`](LICENSE.upstream.txt) (MIT).
- The included Gallium bitstream builder and Microsoft DirectX helper headers retain their source copyright and license notices in each file.
- Local changes for reproducibility: use D3D feature level 11_0, accept Windows `BOOL` support results as nonzero, default to I/P frames with B-frames disabled, add source-location details to upstream error helpers, and replace FFmpeg input/output with a deterministic NV12 input and raw H.264 output.

## Build

Use the installed Visual Studio 2026 C++ toolset and Windows SDK with D3D12 Video headers. No FFmpeg SDK or package restore is needed to build the encoder.

```powershell
cmake -S tools/experimental/d3d12_native_reference `
  -B build-d3d12-native-reference `
  -G "Visual Studio 18 2026" -A x64 `
  -T "v145,version=14.52.37025" `
  '-DCMAKE_SYSTEM_VERSION=10.0.28000.0'
cmake --build build-d3d12-native-reference --config Release
```

The runner emits synthetic 1920x1080 NV12 frames, uploads them to D3D12, and writes the encoder's Annex-B H.264 output. Defaults are 120 frames, 30 FPS, a 60-frame IDR interval and no B-frames.

```powershell
.\build-d3d12-native-reference\Release\d3d12_native_h264_reference.exe native-d3d12.h264 120
ffprobe -f h264 -framerate 30 -count_frames -select_streams v:0 `
  -show_entries stream=codec_name,profile,width,height,nb_read_frames -of default=nw=1 native-d3d12.h264
ffmpeg -v error -f h264 -framerate 30 -i native-d3d12.h264 -f null -
```

Verified on 2026-12-15 with the repository runner: 120 synthetic 1920x1080 30 FPS frames encoded through native D3D12, reported as H.264 Main, and all 120 frames decoded successfully with FFmpeg. This confirms prototype reproducibility, not a production capture path or performance advantage.

## Scope and limits

- CPU-generated NV12 input is uploaded to a D3D12 texture. This does not test WGC surface sharing or a zero-copy path.
- B-frames are disabled. The reference B-frame configuration failed at command-list close with `E_INVALIDARG` on this device; B-frame reference-list behavior remains an independent investigation.
- The runner does not benchmark rate-control accuracy or visual quality, mux audio, or connect to a network.
- Do not use this reference as the production encoder. Keep Media Foundation as the application baseline until an integrated, matched-quality and sustained recording comparison supports a change.
