include(FetchContent)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        063de7e9578f82b369302001269680b4b1553359 # GoogleTest v1.18.0
)

# Prevent overriding the parent project's compiler/linker settings on Windows
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Collect all unit test sources
file(GLOB_RECURSE UNIT_TEST_SRC CONFIGURE_DEPENDS unit/*.cpp)
list(FILTER UNIT_TEST_SRC EXCLUDE REGEX ".*/test_pipeline_wake_probe\\.cpp$")
list(FILTER UNIT_TEST_SRC EXCLUDE REGEX ".*/test_ffmpeg_flv_sink\\.cpp$")
list(FILTER UNIT_TEST_SRC EXCLUDE REGEX ".*/test_mf_aac_encoder\\.cpp$")
list(FILTER UNIT_TEST_SRC EXCLUDE REGEX ".*/test_mf_h264_packetizer\\.cpp$")

# A tiny child-process stand-in exercises the real TranscriptionJob pipe,
# startup deadline, and Job Object cancellation paths without Python or a model.
add_executable(asr_worker_stub manual/asr_worker_stub.cpp)
set_target_properties(asr_worker_stub PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")

if(UNIT_TEST_SRC)
    add_executable(unit_tests ${UNIT_TEST_SRC})
    add_dependencies(unit_tests asr_worker_stub)
    target_include_directories(unit_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(unit_tests PRIVATE
        GTest::gtest_main
        screen_recorder_core
    )
    target_compile_definitions(unit_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE WINRT_LEAN_AND_MEAN
    )

    include(GoogleTest)
    gtest_discover_tests(unit_tests)
endif()

# Compile the probe-only wait path in its own translation unit. Do not link
# screen_recorder_core here: that target intentionally sees the production
# header configuration without SR_LOCAL_RECORDING_PROBE.
add_executable(pipeline_wake_probe_tests unit/test_pipeline_wake_probe.cpp)
target_include_directories(pipeline_wake_probe_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(pipeline_wake_probe_tests PRIVATE GTest::gtest_main)
target_compile_definitions(pipeline_wake_probe_tests PRIVATE
    SR_LOCAL_RECORDING_PROBE SR_PIPELINE_WAKE_TEST_HOOKS
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
)
include(GoogleTest)
gtest_discover_tests(pipeline_wake_probe_tests DISCOVERY_TIMEOUT 30)

# Integration tests (placeholder)
file(GLOB_RECURSE INTEGRATION_TEST_SRC CONFIGURE_DEPENDS integration/*.cpp)
if(INTEGRATION_TEST_SRC)
    add_executable(integration_tests ${INTEGRATION_TEST_SRC})
    target_include_directories(integration_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(integration_tests PRIVATE
        GTest::gtest_main
        screen_recorder_core psapi
    )
    target_compile_definitions(integration_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE WINRT_LEAN_AND_MEAN
    )
    include(GoogleTest)
    gtest_discover_tests(integration_tests DISCOVERY_TIMEOUT 30)
endif()

if(SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING)
    add_executable(ffmpeg_sink_tests unit/test_ffmpeg_flv_sink.cpp)
    target_include_directories(ffmpeg_sink_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(ffmpeg_sink_tests PRIVATE
        GTest::gtest_main
        sr_ffmpeg_streaming
        ws2_32
    )
    sr_copy_ffmpeg_runtime(ffmpeg_sink_tests)
    include(GoogleTest)
    gtest_discover_tests(ffmpeg_sink_tests DISCOVERY_TIMEOUT 30)

    add_executable(mf_aac_packet_tests unit/test_mf_aac_encoder.cpp)
    target_include_directories(mf_aac_packet_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(mf_aac_packet_tests PRIVATE
        GTest::gtest_main screen_recorder_core)
    gtest_discover_tests(mf_aac_packet_tests DISCOVERY_TIMEOUT 30)

    add_executable(mf_h264_packetizer_tests unit/test_mf_h264_packetizer.cpp)
    target_include_directories(mf_h264_packetizer_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(mf_h264_packetizer_tests PRIVATE
        GTest::gtest_main sr_ffmpeg_streaming)
    sr_copy_ffmpeg_runtime(mf_h264_packetizer_tests)
    gtest_discover_tests(mf_h264_packetizer_tests DISCOVERY_TIMEOUT 30)
endif()
