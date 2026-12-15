cmake_minimum_required(VERSION 3.25)
project(d3d12_native_h264_reference LANGUAGES CXX)

set(UPSTREAM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/upstream")

add_executable(d3d12_native_h264_reference
    main.cpp
    ${UPSTREAM_DIR}/private/EncoderH264.cpp
    ${UPSTREAM_DIR}/private/EncoderH264DX12.cpp
    ${UPSTREAM_DIR}/private/GalliumHelpers.cpp
    ${UPSTREAM_DIR}/private/InputFrameResources.cpp
    ${UPSTREAM_DIR}/private/ReferenceFramesManager.cpp
    ${UPSTREAM_DIR}/private/Utils.cpp
    ${UPSTREAM_DIR}/thirdparty/gallium/d3d12_video_encoder_bitstream.cpp
    ${UPSTREAM_DIR}/thirdparty/gallium/d3d12_video_encoder_bitstream_builder_h264.cpp
    ${UPSTREAM_DIR}/thirdparty/gallium/d3d12_video_encoder_nalu_writer_h264.cpp
)

target_include_directories(d3d12_native_h264_reference PRIVATE
    ${UPSTREAM_DIR}
    ${UPSTREAM_DIR}/private
    ${UPSTREAM_DIR}/thirdparty
)
target_compile_features(d3d12_native_h264_reference PRIVATE cxx_std_20)
target_compile_definitions(d3d12_native_h264_reference PRIVATE NOMINMAX)
target_link_libraries(d3d12_native_h264_reference PRIVATE d3d12 dxgi dxguid)

if(MSVC)
    target_compile_options(d3d12_native_h264_reference PRIVATE /W4 /EHsc)
endif()
