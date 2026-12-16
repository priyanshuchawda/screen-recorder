cmake_minimum_required(VERSION 4.5.1)
project(ScreenRecorder VERSION 0.3.18 LANGUAGES CXX)

option(SCREEN_RECORDER_ENABLE_D2D_UI_PILOT
    "Enable the isolated Direct2D/DirectWrite status-pill smoke experiment" OFF)
option(SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    "Enable the optional FFmpeg 9.1 streaming SDK integration and ABI smoke target" OFF)
set(SCREEN_RECORDER_FFMPEG_ROOT "" CACHE PATH
    "Root of the pinned FFmpeg 9.1 LGPL shared SDK (contains include, lib, and bin)")

if(MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.52)
    message(FATAL_ERROR
        "The Windows C++23 build requires MSVC 19.52 (Build Tools 14.52) or newer; "
        "found ${CMAKE_CXX_COMPILER_VERSION}.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Refresh provenance at build time, not only at CMake configure time, so a
# checkout/commit change cannot silently leave stale identity in the binary.
set(SCREEN_RECORDER_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated/$<CONFIG>")
set(SCREEN_RECORDER_BUILD_INFO "${SCREEN_RECORDER_GENERATED_DIR}/build_info.h")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(SCREEN_RECORDER_TARGET_ARCH "x64")
else()
    set(SCREEN_RECORDER_TARGET_ARCH "x86")
endif()
if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
    set(SCREEN_RECORDER_WINDOWS_SDK "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
else()
    set(SCREEN_RECORDER_WINDOWS_SDK "unknown")
endif()
set(SCREEN_RECORDER_BUILD_FLAGS
    "cxx_standard:${CMAKE_CXX_STANDARD} | base:${CMAKE_CXX_FLAGS} | Debug:${CMAKE_CXX_FLAGS_DEBUG} | Release:${CMAKE_CXX_FLAGS_RELEASE} | RelWithDebInfo:${CMAKE_CXX_FLAGS_RELWITHDEBINFO} | MinSizeRel:${CMAKE_CXX_FLAGS_MINSIZEREL} | target:/W4 /utf-8 /permissive- /Zc:__cplusplus /EHsc")
add_custom_target(refresh_build_info ALL
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${SCREEN_RECORDER_BUILD_INFO}"
        "-DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
        "-DCOMPILER_VERSION=${CMAKE_CXX_COMPILER_VERSION}"
        "-DWINDOWS_SDK=${SCREEN_RECORDER_WINDOWS_SDK}"
        "-DTARGET_ARCH=${SCREEN_RECORDER_TARGET_ARCH}"
        "-DBUILD_CONFIG=$<CONFIG>"
        "-DBUILD_FLAGS=${SCREEN_RECORDER_BUILD_FLAGS}"
        -P "${CMAKE_SOURCE_DIR}/cmake/GenerateBuildInfo.cmake"
    BYPRODUCTS "${SCREEN_RECORDER_BUILD_INFO}"
    VERBATIM)

# MSVC-specific flags
if(MSVC)
    add_compile_options(/W4 /utf-8 /permissive- /Zc:__cplusplus /EHsc)
    # Embed manifest directly instead of using rc.exe (avoids path issues)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /MANIFEST:EMBED")
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        WINRT_LEAN_AND_MEAN
    )
endif()

# Windows SDK libs needed
set(WIN_LIBS
    d3d11
    dxgi
    dxguid
    mfplat
    mfuuid
    mfreadwrite
    mf
    wmcodecdspuuid
    ole32
    oleaut32
    windowsapp
    Shlwapi
    shell32
    gdi32
    Propsys
    avrt
    user32
    PowrProf
)

set(SCREEN_RECORDER_DPI_MANIFEST "${CMAKE_SOURCE_DIR}/src/app-dpi.manifest")
function(screen_recorder_embed_dpi_manifest target_name)
    target_link_options(${target_name} PRIVATE
        "/MANIFESTINPUT:${SCREEN_RECORDER_DPI_MANIFEST}")
    set_property(TARGET ${target_name} APPEND PROPERTY LINK_DEPENDS
        "${SCREEN_RECORDER_DPI_MANIFEST}")
endfunction()

# Collect all source files by module
file(GLOB_RECURSE UTIL_SRC    CONFIGURE_DEPENDS src/utils/*.cpp src/utils/*.h)
file(GLOB_RECURSE CTRL_SRC    CONFIGURE_DEPENDS src/controller/*.cpp src/controller/*.h)
file(GLOB_RECURSE CAPTURE_SRC CONFIGURE_DEPENDS src/capture/*.cpp src/capture/*.h)
file(GLOB_RECURSE AUDIO_SRC   CONFIGURE_DEPENDS src/audio/*.cpp src/audio/*.h)
file(GLOB_RECURSE ENCODER_SRC CONFIGURE_DEPENDS src/encoder/*.cpp src/encoder/*.h)
file(GLOB_RECURSE SYNC_SRC    CONFIGURE_DEPENDS src/sync/*.cpp src/sync/*.h)
file(GLOB_RECURSE STORAGE_SRC CONFIGURE_DEPENDS src/storage/*.cpp src/storage/*.h)
file(GLOB_RECURSE APP_SRC     CONFIGURE_DEPENDS src/app/*.cpp src/app/*.h)
# Keep the experimental D2D/DirectWrite renderer isolated from production,
# despite the recursive app-source glob. It is added explicitly to the local
# visual-comparison target below.
list(FILTER APP_SRC EXCLUDE REGEX "/d2d_status_pill\\.cpp$")
list(APPEND APP_SRC
    src/app/camera_overlay.cpp
    src/app/camera_overlay.h
    src/app.rc
)

# Compile the production recording engine once and link it into the app/tests.
# The manual probe gets a separate copy below so test-only fault injection can
# never leak into the application binary.
set(SCREEN_RECORDER_CORE_SOURCES
    ${CTRL_SRC}
    ${CAPTURE_SRC}
    ${AUDIO_SRC}
    ${ENCODER_SRC}
    ${SYNC_SRC}
    ${STORAGE_SRC}
    ${UTIL_SRC}
    src/streaming/audio_retention_buffer.cpp
    src/streaming/aac_adts_writer.cpp
    src/streaming/mf_aac_encoder.cpp
    src/streaming/transcription_job.cpp
)

add_library(screen_recorder_core STATIC ${SCREEN_RECORDER_CORE_SOURCES})
add_dependencies(screen_recorder_core refresh_build_info)
target_include_directories(screen_recorder_core PUBLIC ${CMAKE_SOURCE_DIR}/src PRIVATE ${SCREEN_RECORDER_GENERATED_DIR})
target_link_libraries(screen_recorder_core PUBLIC ${WIN_LIBS})

add_executable(ScreenRecorder WIN32
    ${APP_SRC}
)

target_include_directories(ScreenRecorder PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(ScreenRecorder PRIVATE screen_recorder_core)
screen_recorder_embed_dpi_manifest(ScreenRecorder)
function(sr_copy_asr_worker target_name)
    set(worker_dir "$<TARGET_FILE_DIR:${target_name}>/tools/youtube_worker")
    set(asset_commands COMMAND ${CMAKE_COMMAND} -E make_directory "${worker_dir}")
    foreach(module __init__.py __main__.py asr_worker.py postprocess_worker.py
                   subtitles.py oauth.py youtube_api.py pyproject.toml)
        list(APPEND asset_commands COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/tools/youtube_worker/${module}"
            "${worker_dir}/${module}")
    endforeach()
    add_custom_target(${target_name}_asr_worker_assets ${asset_commands} VERBATIM)
    add_dependencies(${target_name} ${target_name}_asr_worker_assets)
endfunction()
sr_copy_asr_worker(ScreenRecorder)

# Local-only desktop UI smoke target. It exercises the real Win32 controls and
# recording controller while overriding camera/audio/output settings only in
# this process; it is excluded from normal builds and never writes user config.
add_executable(ScreenRecorderUiSmoke WIN32 EXCLUDE_FROM_ALL
    ${APP_SRC}
)
target_include_directories(ScreenRecorderUiSmoke PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(ScreenRecorderUiSmoke PRIVATE SR_LOCAL_DESKTOP_UI_SMOKE)
target_link_libraries(ScreenRecorderUiSmoke PRIVATE screen_recorder_core)
if(SCREEN_RECORDER_ENABLE_D2D_UI_PILOT)
    target_sources(ScreenRecorderUiSmoke PRIVATE src/app/d2d_status_pill.cpp)
    target_compile_definitions(ScreenRecorderUiSmoke PRIVATE SR_UI_D2D_STATUS_PILOT)
    target_link_libraries(ScreenRecorderUiSmoke PRIVATE d2d1 dwrite)
endif()
screen_recorder_embed_dpi_manifest(ScreenRecorderUiSmoke)
sr_copy_asr_worker(ScreenRecorderUiSmoke)

# Local-only performance runner build. It is the full desktop app and core,
# with a test-only settings-file override so matched runs never edit user INI.
add_executable(ScreenRecorderPerfTest WIN32 EXCLUDE_FROM_ALL
    ${APP_SRC}
)
target_include_directories(ScreenRecorderPerfTest PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(ScreenRecorderPerfTest PRIVATE SR_LOCAL_DESKTOP_PERF_TEST)
target_link_libraries(ScreenRecorderPerfTest PRIVATE screen_recorder_core)
screen_recorder_embed_dpi_manifest(ScreenRecorderPerfTest)
sr_copy_asr_worker(ScreenRecorderPerfTest)

# Native Win32 driver for the isolated desktop UI smoke. It covers every
# display with a synthetic topmost surface before launching the smoke target.
add_executable(desktop_ui_smoke EXCLUDE_FROM_ALL
    tests/manual/desktop_ui_smoke.cpp
)
target_compile_definitions(desktop_ui_smoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(desktop_ui_smoke PRIVATE user32 gdi32 dwmapi)
screen_recorder_embed_dpi_manifest(desktop_ui_smoke)

# Local-only desktop runner for bounded adaptive A/V diagnostics and matched
# motion profiling. It preserves the synthetic privacy cover and is excluded
# from normal builds and hosted CI.
add_executable(desktop_audio_trace_runner EXCLUDE_FROM_ALL
    tests/manual/desktop_audio_trace_runner.cpp
)
target_compile_definitions(desktop_audio_trace_runner PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(desktop_audio_trace_runner PRIVATE user32 gdi32 dwmapi psapi)

# Read-only M0 inventory probe. This queries the same preferred D3D11 adapter
# and hardware encoder enumeration as the recorder without starting capture or
# creating a recording file.
add_executable(hardware_inventory_probe tools/hardware_inventory_probe.cpp)
add_dependencies(hardware_inventory_probe refresh_build_info)
target_include_directories(hardware_inventory_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(hardware_inventory_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(hardware_inventory_probe PRIVATE screen_recorder_core)

# Local-only D3D11 NV12 surface allocation experiment. It measures texture and
# video-processor output-view creation on the recorder-selected adapter without
# starting capture, encoding or writing a recording. Excluded from normal builds.
add_executable(nv12_surface_pool_probe EXCLUDE_FROM_ALL
    tools/nv12_surface_pool_probe.cpp
)
add_dependencies(nv12_surface_pool_probe refresh_build_info)
target_include_directories(nv12_surface_pool_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_link_libraries(nv12_surface_pool_probe PRIVATE screen_recorder_core psapi)

# Isolated D3D11 VideoProcessor probe. Measures CPU-side command submission
# for scaling and same-resolution BGRA->NV12 work; it does not claim GPU time.
add_executable(d3d11_conversion_timing_probe EXCLUDE_FROM_ALL
    tools/d3d11_conversion_timing_probe.cpp
)
add_dependencies(d3d11_conversion_timing_probe refresh_build_info)
target_include_directories(d3d11_conversion_timing_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_link_libraries(d3d11_conversion_timing_probe PRIVATE screen_recorder_core)

# Local-only GPU-resident baseline: real Windows Graphics Capture NV12
# surfaces are passed directly into the production Media Foundation encoder.
# It writes no media file and never initializes network streaming.
add_executable(gpu_resident_capture_mf_probe EXCLUDE_FROM_ALL
    tools/experimental/gpu_resident_capture_mf_probe.cpp
)
add_dependencies(gpu_resident_capture_mf_probe refresh_build_info)
target_include_directories(gpu_resident_capture_mf_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(gpu_resident_capture_mf_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(gpu_resident_capture_mf_probe PRIVATE screen_recorder_core d3d12)

# Isolated end-to-end WGC -> shareable D3D11 NV12 -> native D3D12 H.264 path.
# This opt-in probe does not alter the production Media Foundation backend.
set(D3D12_NATIVE_H264_UPSTREAM "${CMAKE_SOURCE_DIR}/tools/experimental/d3d12_native_reference/upstream")
add_executable(wgc_native_d3d12_probe EXCLUDE_FROM_ALL
    tools/experimental/wgc_native_d3d12_probe.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/EncoderH264.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/EncoderH264DX12.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/GalliumHelpers.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/InputFrameResources.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/ReferenceFramesManager.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/private/Utils.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/thirdparty/gallium/d3d12_video_encoder_bitstream.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/thirdparty/gallium/d3d12_video_encoder_bitstream_builder_h264.cpp
    ${D3D12_NATIVE_H264_UPSTREAM}/thirdparty/gallium/d3d12_video_encoder_nalu_writer_h264.cpp
)
add_dependencies(wgc_native_d3d12_probe refresh_build_info)
target_include_directories(wgc_native_d3d12_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${SCREEN_RECORDER_GENERATED_DIR}
    ${D3D12_NATIVE_H264_UPSTREAM}
    ${D3D12_NATIVE_H264_UPSTREAM}/private
    ${D3D12_NATIVE_H264_UPSTREAM}/thirdparty
)
target_compile_definitions(wgc_native_d3d12_probe PRIVATE
    NOMINMAX UNICODE _UNICODE)
target_compile_features(wgc_native_d3d12_probe PRIVATE cxx_std_23)
target_link_libraries(wgc_native_d3d12_probe PRIVATE screen_recorder_core d3d12 dxgi dxguid)

# Driver capability inventory for native D3D12 video encoding. This only
# queries support; it does not allocate encode resources or affect production.
add_executable(d3d12_video_encoder_capability_probe EXCLUDE_FROM_ALL
    tools/experimental/d3d12_video_encoder_capability_probe.cpp
)
add_dependencies(d3d12_video_encoder_capability_probe refresh_build_info)
target_include_directories(d3d12_video_encoder_capability_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(d3d12_video_encoder_capability_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(d3d12_video_encoder_capability_probe PRIVATE screen_recorder_core d3d12)

# Feasibility-only import test for a D3D11 NV12 texture shared with D3D12.
# It allocates one throwaway texture and performs no readback or encoding.
add_executable(d3d11_d3d12_shared_texture_probe EXCLUDE_FROM_ALL
    tools/experimental/d3d11_d3d12_shared_texture_probe.cpp
)
add_dependencies(d3d11_d3d12_shared_texture_probe refresh_build_info)
target_include_directories(d3d11_d3d12_shared_texture_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(d3d11_d3d12_shared_texture_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(d3d11_d3d12_shared_texture_probe PRIVATE screen_recorder_core d3d12)

# Local-only M4.2 feasibility experiment. This duplicates the core only for
# probe diagnostics and the explicit-duration feasibility helper. The desktop
# app now exposes adaptive submission behind a persisted opt-in; CFR remains
# its default behavior.
add_library(screen_recorder_vfr_probe_core STATIC EXCLUDE_FROM_ALL ${SCREEN_RECORDER_CORE_SOURCES})
add_dependencies(screen_recorder_vfr_probe_core refresh_build_info)
target_include_directories(screen_recorder_vfr_probe_core PUBLIC ${CMAKE_SOURCE_DIR}/src PRIVATE ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(screen_recorder_vfr_probe_core PUBLIC SR_LOCAL_VFR_PROBE)
target_link_libraries(screen_recorder_vfr_probe_core PUBLIC ${WIN_LIBS} oleaut32)

# Local-only Quick Sync comparison target. It links the excluded VFR probe
# core so the low-latency override and CodecAPI trace cannot enter production.
add_executable(ScreenRecorderEncoderPerfTest WIN32 EXCLUDE_FROM_ALL
    ${APP_SRC}
)
target_include_directories(ScreenRecorderEncoderPerfTest PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(ScreenRecorderEncoderPerfTest PRIVATE SR_LOCAL_DESKTOP_PERF_TEST)
target_link_libraries(ScreenRecorderEncoderPerfTest PRIVATE screen_recorder_vfr_probe_core)

add_executable(vfr_feasibility_probe EXCLUDE_FROM_ALL
    tools/experimental/vfr_feasibility_probe.cpp
)
add_dependencies(vfr_feasibility_probe refresh_build_info)
target_include_directories(vfr_feasibility_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(vfr_feasibility_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(vfr_feasibility_probe PRIVATE screen_recorder_vfr_probe_core)

# Isolated synthetic Media Foundation MP4 crash-baseline probe. A separate
# supervisor terminates this child at explicit checkpoints; it never captures
# the desktop and is excluded from normal builds and test automation.
add_executable(crash_recovery_baseline_probe EXCLUDE_FROM_ALL
    tools/experimental/crash_recovery_baseline_probe.cpp
)
target_compile_definitions(crash_recovery_baseline_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
)
target_link_libraries(crash_recovery_baseline_probe PRIVATE
    mf mfplat mfreadwrite mfuuid ole32
)

add_executable(vfr_live_interleave_probe EXCLUDE_FROM_ALL
    tools/experimental/vfr_live_interleave_probe.cpp
)
add_dependencies(vfr_live_interleave_probe refresh_build_info)
target_include_directories(vfr_live_interleave_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(vfr_live_interleave_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(vfr_live_interleave_probe PRIVATE screen_recorder_vfr_probe_core)

add_executable(adaptive_live_coordinator_probe EXCLUDE_FROM_ALL
    tools/experimental/adaptive_live_coordinator_probe.cpp
)
add_dependencies(adaptive_live_coordinator_probe refresh_build_info)
target_include_directories(adaptive_live_coordinator_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(adaptive_live_coordinator_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(adaptive_live_coordinator_probe PRIVATE screen_recorder_vfr_probe_core)

# Local-only end-to-end M4.2 experiment. This reuses the production WGC,
# WASAPI, encoder, mixer, and mux components but remains excluded from the
# desktop application and default build.
add_executable(adaptive_recording_probe EXCLUDE_FROM_ALL
    tools/experimental/adaptive_recording_probe.cpp
)
add_dependencies(adaptive_recording_probe refresh_build_info benchmark_workload)
target_include_directories(adaptive_recording_probe PRIVATE ${CMAKE_SOURCE_DIR}/src ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(adaptive_recording_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(adaptive_recording_probe PRIVATE screen_recorder_vfr_probe_core psapi)

install(TARGETS ScreenRecorder
    RUNTIME DESTINATION .
)
install(FILES
    ${CMAKE_SOURCE_DIR}/README.md
    ${CMAKE_SOURCE_DIR}/LICENSE
    DESTINATION .
)
install(FILES
    tools/youtube_worker/__init__.py
    tools/youtube_worker/asr_worker.py
    tools/youtube_worker/postprocess_worker.py
    tools/youtube_worker/subtitles.py
    DESTINATION tools/youtube_worker)

# Tests
enable_testing()

# Keep FFmpeg optional so local-only builds do not need the SDK. The pinned
# Windows LGPL shared archive supplies MSVC import libraries and runtime DLLs.
if(SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING)
    if(NOT SCREEN_RECORDER_FFMPEG_ROOT)
        message(FATAL_ERROR
            "Set SCREEN_RECORDER_FFMPEG_ROOT to the extracted FFmpeg 9.1 LGPL shared SDK")
    endif()

    set(SR_FFMPEG_INCLUDE_DIR "${SCREEN_RECORDER_FFMPEG_ROOT}/include")
    if(NOT EXISTS "${SR_FFMPEG_INCLUDE_DIR}/libavformat/avformat.h")
        message(FATAL_ERROR "FFmpeg headers not found under ${SR_FFMPEG_INCLUDE_DIR}")
    endif()

    function(sr_import_ffmpeg_component component dll_name)
        find_library(SR_FFMPEG_${component}_IMPLIB
            NAMES ${component}
            PATHS "${SCREEN_RECORDER_FFMPEG_ROOT}/lib"
            NO_DEFAULT_PATH REQUIRED)
        find_file(SR_FFMPEG_${component}_DLL
            NAMES "${dll_name}"
            PATHS "${SCREEN_RECORDER_FFMPEG_ROOT}/bin"
            NO_DEFAULT_PATH REQUIRED)
        add_library(sr_ffmpeg_${component} SHARED IMPORTED GLOBAL)
        set_target_properties(sr_ffmpeg_${component} PROPERTIES
            IMPORTED_IMPLIB "${SR_FFMPEG_${component}_IMPLIB}"
            IMPORTED_LOCATION "${SR_FFMPEG_${component}_DLL}"
            INTERFACE_INCLUDE_DIRECTORIES "${SR_FFMPEG_INCLUDE_DIR}")
    endfunction()

    sr_import_ffmpeg_component(avutil avutil-61.dll)
    sr_import_ffmpeg_component(swresample swresample-7.dll)
    sr_import_ffmpeg_component(avcodec avcodec-63.dll)
    sr_import_ffmpeg_component(avformat avformat-63.dll)

    # PE import inspection of the pinned build showed this transitive graph:
    # avformat -> avcodec,avutil; avcodec -> avutil,swresample;
    # swresample -> avutil. avfilter, avdevice and swscale are not required.
    target_link_libraries(sr_ffmpeg_avcodec INTERFACE
        sr_ffmpeg_avutil sr_ffmpeg_swresample)
    target_link_libraries(sr_ffmpeg_avformat INTERFACE
        sr_ffmpeg_avcodec sr_ffmpeg_avutil)
    add_library(sr_ffmpeg_streaming STATIC
        src/streaming/ffmpeg_flv_sink.cpp
        src/streaming/mf_h264_packetizer.cpp)
    target_include_directories(sr_ffmpeg_streaming PUBLIC ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(sr_ffmpeg_streaming PUBLIC
        sr_ffmpeg_avformat mfplat mfuuid wmcodecdspuuid ole32)
    target_link_libraries(screen_recorder_core PRIVATE sr_ffmpeg_streaming)
    target_compile_definitions(screen_recorder_core PUBLIC
        SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING=1)

    function(sr_copy_ffmpeg_runtime target_name)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:${target_name}>
                $<TARGET_FILE_DIR:${target_name}>
            # avcodec-63.dll imports swresample-7.dll directly. CMake's
            # TARGET_RUNTIME_DLLS does not traverse this imported-target edge
            # through the static streaming library on all generators.
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sr_ffmpeg_swresample>"
                "$<TARGET_FILE_DIR:${target_name}>"
            COMMAND_EXPAND_LISTS
            VERBATIM)
    endfunction()

    sr_copy_ffmpeg_runtime(ScreenRecorder)

    add_executable(ffmpeg_sdk_abi_smoke tests/manual/ffmpeg_sdk_abi_smoke.cpp)
    target_link_libraries(ffmpeg_sdk_abi_smoke PRIVATE sr_ffmpeg_streaming)
    sr_copy_ffmpeg_runtime(ffmpeg_sdk_abi_smoke)
    add_test(NAME FfmpegSdkAbiSmoke COMMAND ffmpeg_sdk_abi_smoke)

    add_executable(ffmpeg_packet_passthrough_probe
        tests/manual/ffmpeg_packet_passthrough_probe.cpp)
    target_link_libraries(ffmpeg_packet_passthrough_probe PRIVATE sr_ffmpeg_streaming)
    sr_copy_ffmpeg_runtime(ffmpeg_packet_passthrough_probe)
endif()

add_subdirectory(tests)
find_program(POWERSHELL_CORE_EXECUTABLE NAMES pwsh pwsh.exe)
if(POWERSHELL_CORE_EXECUTABLE)
    add_test(NAME BenchmarkIntegrityPowerShell
        COMMAND "${POWERSHELL_CORE_EXECUTABLE}" -NoProfile -File
            "${CMAKE_SOURCE_DIR}/tools/benchmark/Test-BenchmarkIntegrity.ps1")
endif()

# Explicitly built local hardware diagnostic; it records a disposable desktop
# session and is not run as part of the unattended unit-test suite.
add_executable(recording_probe EXCLUDE_FROM_ALL
    tests/manual/recording_probe.cpp
)
target_include_directories(recording_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(recording_probe PRIVATE SR_LOCAL_RECORDING_PROBE)

# Fault injection must be compiled into the mux writer translation unit, which
# belongs to the library. Keep this probe-only copy isolated from the production
# core so the app cannot contain or activate the simulated writer stall.
add_library(screen_recorder_probe_core STATIC EXCLUDE_FROM_ALL ${SCREEN_RECORDER_CORE_SOURCES})
add_dependencies(screen_recorder_probe_core refresh_build_info)
target_include_directories(screen_recorder_probe_core PUBLIC ${CMAKE_SOURCE_DIR}/src PRIVATE ${SCREEN_RECORDER_GENERATED_DIR})
target_link_libraries(screen_recorder_probe_core PUBLIC ${WIN_LIBS})
target_compile_definitions(screen_recorder_probe_core PRIVATE SR_LOCAL_RECORDING_PROBE)
target_include_directories(recording_probe PRIVATE ${SCREEN_RECORDER_GENERATED_DIR})
target_link_libraries(recording_probe PRIVATE screen_recorder_probe_core psapi)
sr_copy_asr_worker(recording_probe)

# Independent synthetic desktop workload. It is built separately from the
# recorder so benchmark process CPU samples can exclude GDI drawing work.
add_executable(benchmark_workload
    tools/benchmark/workload/benchmark_workload.cpp
)
add_dependencies(benchmark_workload refresh_build_info)
target_include_directories(benchmark_workload PRIVATE ${SCREEN_RECORDER_GENERATED_DIR})
target_compile_definitions(benchmark_workload PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(benchmark_workload PRIVATE user32 gdi32 ole32)

# Standalone timing experiment for comparing wait primitives. This tool does
# not change the recorder's production scheduler and is excluded from default
# builds.
add_executable(scheduler_wait_probe EXCLUDE_FROM_ALL
    tools/benchmark/scheduler_wait_probe.cpp
)
target_compile_definitions(scheduler_wait_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# Local Release experiment for audio mixer output allocation strategies. It is
# standalone, excludes desktop capture/encoding, and is not part of CI.
add_executable(audio_mixer_allocation_benchmark EXCLUDE_FROM_ALL
    tools/benchmark/audio_mixer_allocation_benchmark.cpp
    tools/benchmark/audio_mixer_allocation_sink.cpp
)
target_include_directories(audio_mixer_allocation_benchmark PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(audio_mixer_allocation_benchmark PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE WINRT_LEAN_AND_MEAN
)

# Isolated Media Foundation AAC sink-writer experiment comparing fresh audio
# samples/buffers with tracked sample reuse. Excluded from default builds.
add_executable(mf_audio_sample_reuse_probe EXCLUDE_FROM_ALL
    tools/benchmark/mf_audio_sample_reuse_probe.cpp
)
target_include_directories(mf_audio_sample_reuse_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(mf_audio_sample_reuse_probe PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
)
target_link_libraries(mf_audio_sample_reuse_probe PRIVATE
    mfplat mfreadwrite mfuuid ole32 psapi
)

# Packaging
set(CPACK_PACKAGE_NAME "ScreenRecorder")
set(CPACK_PACKAGE_VENDOR "ScreenRecorder")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Native Windows screen recorder")
set(CPACK_PACKAGE_FILE_NAME "ScreenRecorder-${PROJECT_VERSION}-windows-x64")
set(CPACK_GENERATOR "ZIP")
include(CPack)
