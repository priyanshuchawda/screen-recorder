cmake_minimum_required(VERSION 3.20)
project(FedoraScreenRecorder VERSION 0.1.5 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1)
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0)
pkg_check_modules(GSTREAMER_AUDIO REQUIRED IMPORTED_TARGET gstreamer-audio-1.0)
pkg_check_modules(GSTREAMER_VIDEO REQUIRED IMPORTED_TARGET
    gstreamer-video-1.0 gstreamer-allocators-1.0)
pkg_check_modules(GSTREAMER_APP REQUIRED IMPORTED_TARGET gstreamer-app-1.0)
pkg_check_modules(PORTAL REQUIRED IMPORTED_TARGET libportal libportal-gtk4)
# Optional in Fedora builds. When FFmpeg development files are installed,
# compile and exercise the portable Windows FLV/RTMPS worker on Linux too.
pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavformat libavcodec libavutil)

add_executable(fedora-screen-recorder src/main.cpp src/portal_restore_token.cpp)
target_link_libraries(fedora-screen-recorder PRIVATE
    PkgConfig::GTK4
    PkgConfig::ADWAITA
    PkgConfig::GSTREAMER
    PkgConfig::GSTREAMER_AUDIO
    PkgConfig::GSTREAMER_VIDEO
    PkgConfig::GSTREAMER_APP
    PkgConfig::PORTAL
)
target_compile_options(fedora-screen-recorder PRIVATE -Wall -Wextra -Wpedantic)

add_library(fedora-gst-packet-bridge STATIC
    ../src/streaming/gst_encoded_packet_adapter.cpp)
target_include_directories(fedora-gst-packet-bridge PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(fedora-gst-packet-bridge PUBLIC PkgConfig::GSTREAMER)

if(FFMPEG_FOUND)
    add_library(fedora-ffmpeg-streaming STATIC
        ../src/streaming/ffmpeg_flv_sink.cpp)
    target_include_directories(fedora-ffmpeg-streaming PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_link_libraries(fedora-ffmpeg-streaming PUBLIC PkgConfig::FFMPEG)

    add_library(fedora-gst-rtmp-publisher STATIC
        ../src/streaming/gst_rtmp_publisher.cpp
        ../src/streaming/gst_enhanced_rtmp_sink.cpp)
    target_include_directories(fedora-gst-rtmp-publisher PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_link_libraries(fedora-gst-rtmp-publisher PUBLIC
        fedora-gst-packet-bridge fedora-ffmpeg-streaming
        PkgConfig::GSTREAMER PkgConfig::GSTREAMER_APP)
    target_link_libraries(fedora-screen-recorder PRIVATE fedora-gst-rtmp-publisher)
    target_compile_definitions(fedora-screen-recorder PRIVATE SR_HAVE_FFMPEG_STREAMING=1)

    add_executable(fedora-enhanced-rtmp-publish-probe EXCLUDE_FROM_ALL
        ../tools/experimental/verify_enhanced_rtmp_publish.cpp)
    target_link_libraries(fedora-enhanced-rtmp-publish-probe PRIVATE
        fedora-gst-rtmp-publisher PkgConfig::FFMPEG)
    target_compile_options(fedora-enhanced-rtmp-publish-probe PRIVATE
        -Wall -Wextra -Wpedantic)
endif()

add_executable(fedora-compositor-benchmark EXCLUDE_FROM_ALL
    tools/compositor_benchmark.cpp)
target_link_libraries(fedora-compositor-benchmark PRIVATE
    PkgConfig::GSTREAMER PkgConfig::GSTREAMER_VIDEO)
target_compile_options(fedora-compositor-benchmark PRIVATE -Wall -Wextra -Wpedantic)

add_executable(fedora-camera-dmabuf-probe EXCLUDE_FROM_ALL
    ../tools/experimental/v4l2_dmabuf_probe.cpp)
target_link_libraries(fedora-camera-dmabuf-probe PRIVATE
    PkgConfig::GSTREAMER PkgConfig::GSTREAMER_VIDEO PkgConfig::GSTREAMER_APP)
target_compile_options(fedora-camera-dmabuf-probe PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    pkg_check_modules(GSTREAMER_APP REQUIRED IMPORTED_TARGET gstreamer-app-1.0)
    add_executable(fedora-profile-tests tests/profile_policy_test.cpp)
    add_executable(fedora-camera-device-tests tests/camera_devices_test.cpp)
    add_executable(fedora-telemetry-tests tests/telemetry_test.cpp)
    add_executable(fedora-recovery-tests tests/recovery_actions_test.cpp)
    add_executable(fedora-camera-preview-tests tests/camera_preview_policy_test.cpp)
    add_executable(fedora-recording-fault-tests tests/recording_faults_test.cpp)
    add_executable(fedora-encoder-policy-tests tests/encoder_policy_test.cpp)
    add_executable(fedora-recording-clock-tests tests/recording_clock_test.cpp)
    add_executable(fedora-disk-space-policy-tests tests/disk_space_policy_test.cpp)
    add_executable(fedora-camera-composition-policy-tests
        tests/camera_composition_policy_test.cpp)
    add_executable(fedora-camera-pipeline-builder-tests
        tests/camera_pipeline_builder_test.cpp)
    add_executable(fedora-audio-pipeline-builder-tests
        tests/audio_pipeline_builder_test.cpp)
    add_executable(fedora-pipeline-memory-trace-tests tests/pipeline_memory_trace_test.cpp)
    add_executable(fedora-pipewire-capture-policy-tests tests/pipewire_capture_policy_test.cpp)
    add_executable(fedora-queue-diagnostics-tests tests/queue_diagnostics_test.cpp)
    add_executable(fedora-gstreamer-queue-backpressure-tests
        tests/gstreamer_queue_backpressure_test.cpp)
    add_executable(fedora-portal-restore-token-tests
        tests/portal_restore_token_test.cpp src/portal_restore_token.cpp)
    add_executable(fedora-stream-output-policy-tests tests/stream_output_policy_test.cpp)
    target_include_directories(fedora-stream-output-policy-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(fedora-stream-output-policy-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER PkgConfig::GSTREAMER_APP)
    gtest_discover_tests(fedora-stream-output-policy-tests DISCOVERY_TIMEOUT 30)
    add_executable(fedora-recording-segments-tests tests/recording_segments_test.cpp)
    target_include_directories(fedora-recording-segments-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(fedora-recording-segments-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER PkgConfig::GSTREAMER_APP)
    gtest_discover_tests(fedora-recording-segments-tests DISCOVERY_TIMEOUT 30)
    add_executable(fedora-gst-packet-bridge-tests
        tests/gst_encoded_packet_adapter_test.cpp)
    target_link_libraries(fedora-gst-packet-bridge-tests PRIVATE
        fedora-gst-packet-bridge GTest::gtest_main)
    gtest_discover_tests(fedora-gst-packet-bridge-tests DISCOVERY_TIMEOUT 30)
    if(FFMPEG_FOUND)
        add_executable(fedora-ffmpeg-sink-tests
            ../tests/unit/test_ffmpeg_flv_sink.cpp)
        target_include_directories(fedora-ffmpeg-sink-tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../src)
        target_link_libraries(fedora-ffmpeg-sink-tests PRIVATE
            fedora-ffmpeg-streaming GTest::gtest_main)
        gtest_discover_tests(fedora-ffmpeg-sink-tests DISCOVERY_TIMEOUT 30)
        add_executable(fedora-gst-rtmp-publisher-tests
            tests/gst_rtmp_publisher_test.cpp
            tests/gst_enhanced_rtmp_sink_test.cpp)
        target_link_libraries(fedora-gst-rtmp-publisher-tests PRIVATE
            fedora-gst-rtmp-publisher GTest::gtest_main)
        gtest_discover_tests(fedora-gst-rtmp-publisher-tests DISCOVERY_TIMEOUT 30)
    endif()
    target_include_directories(fedora-profile-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-camera-device-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-telemetry-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-recovery-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-camera-preview-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-recording-fault-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-encoder-policy-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-recording-clock-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-disk-space-policy-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-camera-composition-policy-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-camera-pipeline-builder-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-audio-pipeline-builder-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-pipeline-memory-trace-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-gstreamer-queue-backpressure-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-pipewire-capture-policy-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-queue-diagnostics-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(fedora-portal-restore-token-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(fedora-profile-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-camera-device-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-telemetry-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-recovery-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-camera-preview-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-recording-fault-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-encoder-policy-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-recording-clock-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-disk-space-policy-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-camera-composition-policy-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-camera-pipeline-builder-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER)
    target_link_libraries(fedora-audio-pipeline-builder-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER)
    target_link_libraries(fedora-pipeline-memory-trace-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER_VIDEO)
    target_link_libraries(fedora-pipewire-capture-policy-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER)
    target_link_libraries(fedora-queue-diagnostics-tests PRIVATE GTest::gtest_main)
    target_link_libraries(fedora-gstreamer-queue-backpressure-tests PRIVATE
        GTest::gtest_main PkgConfig::GSTREAMER PkgConfig::GSTREAMER_APP)
    target_link_libraries(fedora-portal-restore-token-tests PRIVATE GTest::gtest_main)
    include(GoogleTest)
    gtest_discover_tests(fedora-profile-tests)
    gtest_discover_tests(fedora-camera-device-tests)
    gtest_discover_tests(fedora-telemetry-tests)
    gtest_discover_tests(fedora-recovery-tests)
    gtest_discover_tests(fedora-camera-preview-tests)
    gtest_discover_tests(fedora-recording-fault-tests)
    gtest_discover_tests(fedora-encoder-policy-tests)
    gtest_discover_tests(fedora-recording-clock-tests)
    gtest_discover_tests(fedora-disk-space-policy-tests)
    gtest_discover_tests(fedora-camera-composition-policy-tests)
    gtest_discover_tests(fedora-camera-pipeline-builder-tests DISCOVERY_TIMEOUT 30)
    gtest_discover_tests(fedora-audio-pipeline-builder-tests)
    gtest_discover_tests(fedora-pipeline-memory-trace-tests)
    gtest_discover_tests(fedora-pipewire-capture-policy-tests)
    gtest_discover_tests(fedora-queue-diagnostics-tests)
    gtest_discover_tests(fedora-gstreamer-queue-backpressure-tests
        PROPERTIES TIMEOUT 15)
    gtest_discover_tests(fedora-portal-restore-token-tests)
endif()

include(GNUInstallDirs)
install(TARGETS fedora-screen-recorder RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES io.github.screenrecorder.Fedora.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES io.github.screenrecorder.Fedora.metainfo.xml
    DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
install(FILES io.github.screenrecorder.Fedora.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
