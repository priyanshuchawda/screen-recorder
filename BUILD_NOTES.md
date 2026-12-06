# Windows Build Notes

The supported Windows build uses C++23 with MSVC Build Tools 14.52 (compiler 19.52) and CMake 4.2 or newer. The checked-in configure preset pins the Visual Studio 2026 v145 toolset to 14.52.37025. Install the Visual Studio 2026 C++ workload and Windows 11 SDK 10.0.26100 or newer, then use the preset below. See the [README build section](README.md#build--run) for the full workflow.

```powershell
cmake --preset windows-vs2026
cmake --build --preset windows-release --target ScreenRecorder
cpack --config build\cpp23-windows\CPackConfig.cmake -C Release
```

The ZIP is generated in the repository root as `ScreenRecorder-<version>-windows-x64.zip`.

## Output paths

| Artifact | Path |
|---|---|
| App (Debug) | `build\cpp23-windows\Debug\ScreenRecorder.exe` |
| App (Release) | `build\cpp23-windows\Release\ScreenRecorder.exe` |
| Unit tests | `build\cpp23-windows\tests\Debug\unit_tests.exe` |

Run unit and integration tests with:

```powershell
ctest --preset windows-debug
```

Google Test is fetched by CMake `FetchContent` during configuration.
