#include <windows.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <iostream>

#include "encoder/encoder_probe.h"

using Microsoft::WRL::ComPtr;

namespace {

HRESULT check_video_feature_safely(ID3D12VideoDevice* device,
                                  D3D12_FEATURE_VIDEO feature,
                                  void* data, UINT size,
                                  bool* seh_fault_caught) noexcept {
    __try {
        return device->CheckFeatureSupport(feature, data, size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *seh_fault_caught = true;
        return E_UNEXPECTED;
    }
}

struct ProfileStorage {
    D3D12_VIDEO_ENCODER_PROFILE_H264 h264 = D3D12_VIDEO_ENCODER_PROFILE_H264_MAIN;
    D3D12_VIDEO_ENCODER_PROFILE_HEVC hevc = D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
    D3D12_VIDEO_ENCODER_LEVELS_H264 min_h264_level = D3D12_VIDEO_ENCODER_LEVELS_H264_1;
    D3D12_VIDEO_ENCODER_LEVELS_H264 max_h264_level = D3D12_VIDEO_ENCODER_LEVELS_H264_4;
    D3D12_VIDEO_ENCODER_LEVEL_TIER_CONSTRAINTS_HEVC min_hevc_level{
        D3D12_VIDEO_ENCODER_LEVELS_HEVC_1, D3D12_VIDEO_ENCODER_TIER_HEVC_MAIN};
    D3D12_VIDEO_ENCODER_LEVEL_TIER_CONSTRAINTS_HEVC max_hevc_level{
        D3D12_VIDEO_ENCODER_LEVELS_HEVC_62, D3D12_VIDEO_ENCODER_TIER_HEVC_HIGH};

    D3D12_VIDEO_ENCODER_PROFILE_DESC descriptor(D3D12_VIDEO_ENCODER_CODEC codec) noexcept {
        D3D12_VIDEO_ENCODER_PROFILE_DESC desc{};
        if (codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
            desc.DataSize = sizeof(h264);
            desc.pH264Profile = &h264;
        } else {
            desc.DataSize = sizeof(hevc);
            desc.pHEVCProfile = &hevc;
        }
        return desc;
    }

    D3D12_VIDEO_ENCODER_LEVEL_SETTING level_descriptor(
        D3D12_VIDEO_ENCODER_CODEC codec, bool maximum) noexcept {
        D3D12_VIDEO_ENCODER_LEVEL_SETTING desc{};
        if (codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
            auto& level = maximum ? max_h264_level : min_h264_level;
            desc.DataSize = sizeof(level);
            desc.pH264LevelSetting = &level;
        } else {
            auto& level = maximum ? max_hevc_level : min_hevc_level;
            desc.DataSize = sizeof(level);
            desc.pHEVCLevelSetting = &level;
        }
        return desc;
    }
};

const wchar_t* codec_name(D3D12_VIDEO_ENCODER_CODEC codec) noexcept {
    return codec == D3D12_VIDEO_ENCODER_CODEC_H264 ? L"h264" : L"hevc";
}

const wchar_t* format_name(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_NV12 ? L"nv12" : L"p010";
}

struct ProfileCase {
    D3D12_VIDEO_ENCODER_CODEC codec;
    const wchar_t* name;
    int profile_value;
};

bool query_profile_format(ID3D12VideoDevice* device, const ProfileCase& test,
                          DXGI_FORMAT format, bool& any_seh) {
    ProfileStorage storage;
    if (test.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
        storage.h264 = static_cast<D3D12_VIDEO_ENCODER_PROFILE_H264>(test.profile_value);
    } else {
        storage.hevc = static_cast<D3D12_VIDEO_ENCODER_PROFILE_HEVC>(test.profile_value);
    }

    auto profile = storage.descriptor(test.codec);
    D3D12_FEATURE_DATA_VIDEO_ENCODER_PROFILE_LEVEL level{};
    level.NodeIndex = 0;
    level.Codec = test.codec;
    level.Profile = profile;
    level.MinSupportedLevel = storage.level_descriptor(test.codec, false);
    level.MaxSupportedLevel = storage.level_descriptor(test.codec, true);
    bool seh = false;
    const HRESULT level_hr = check_video_feature_safely(
        device, D3D12_FEATURE_VIDEO_ENCODER_PROFILE_LEVEL, &level, sizeof(level), &seh);
    any_seh = any_seh || seh;
    if (seh) {
        std::wcout << L"event=d3d12_driver_fault stage=profile_level_query codec="
                   << codec_name(test.codec) << L" profile=" << test.name
                   << L" seh_fault_caught=1\n";
        return false;
    }
    std::wcout << L"event=d3d12_profile codec=" << codec_name(test.codec)
               << L" profile=" << test.name << L" query_hr=0x" << std::hex
               << static_cast<unsigned>(level_hr) << std::dec
               << L" supported=" << (SUCCEEDED(level_hr) && level.IsSupported ? 1 : 0)
               << L" min_level_data_size=" << level.MinSupportedLevel.DataSize
               << L" max_level_data_size=" << level.MaxSupportedLevel.DataSize << L"\n";
    if (SUCCEEDED(level_hr) && level.IsSupported && test.codec == D3D12_VIDEO_ENCODER_CODEC_HEVC) {
        std::wcout << L"event=d3d12_hevc_level_range profile=" << test.name
                   << L" min_level=" << static_cast<unsigned>(storage.min_hevc_level.Level)
                   << L" min_tier=" << static_cast<unsigned>(storage.min_hevc_level.Tier)
                   << L" max_level=" << static_cast<unsigned>(storage.max_hevc_level.Level)
                   << L" max_tier=" << static_cast<unsigned>(storage.max_hevc_level.Tier) << L"\n";
    }

    D3D12_FEATURE_DATA_VIDEO_ENCODER_INPUT_FORMAT input{};
    input.NodeIndex = 0;
    input.Codec = test.codec;
    input.Profile = profile;
    input.Format = format;
    seh = false;
    const HRESULT input_hr = check_video_feature_safely(
        device, D3D12_FEATURE_VIDEO_ENCODER_INPUT_FORMAT, &input, sizeof(input), &seh);
    any_seh = any_seh || seh;
    std::wcout << L"event=d3d12_input_format codec=" << codec_name(test.codec)
               << L" profile=" << test.name << L" format=" << format_name(format)
               << L" query_hr=0x" << std::hex << static_cast<unsigned>(input_hr)
               << std::dec << L" supported="
               << (!seh && SUCCEEDED(input_hr) && input.IsSupported ? 1 : 0)
               << L" seh_fault_caught=" << (seh ? 1 : 0) << L"\n";
    return !seh && SUCCEEDED(level_hr) && level.IsSupported && SUCCEEDED(input_hr) && input.IsSupported;
}

void query_hevc_configuration(ID3D12VideoDevice* device, const ProfileCase& test,
                              DXGI_FORMAT format, bool& any_seh) {
    constexpr std::array<D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC, 5> candidates{{
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 3, 3},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 0, 0},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 2, 2},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 2, 2},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 4, 4}
    }};
    ProfileStorage profile_storage;
    profile_storage.hevc = static_cast<D3D12_VIDEO_ENCODER_PROFILE_HEVC>(test.profile_value);
    bool accepted = false;
    for (const auto& candidate : candidates) {
        auto requested = candidate;
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT codec_support_limits{};
        codec_support_limits.DataSize = sizeof(requested);
        codec_support_limits.pHEVCSupport = &requested;
        D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT config_support{};
        config_support.NodeIndex = 0;
        config_support.Codec = D3D12_VIDEO_ENCODER_CODEC_HEVC;
        config_support.Profile = profile_storage.descriptor(D3D12_VIDEO_ENCODER_CODEC_HEVC);
        config_support.CodecSupportLimits = codec_support_limits;
        bool seh = false;
        const HRESULT hr = check_video_feature_safely(device,
            D3D12_FEATURE_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT,
            &config_support, sizeof(config_support), &seh);
        any_seh = any_seh || seh;
        const bool supported = !seh && SUCCEEDED(hr) && config_support.IsSupported;
        std::wcout << L"event=d3d12_hevc_codec_config profile=" << test.name
                   << L" format=" << format_name(format)
                   << L" query_hr=0x" << std::hex << static_cast<unsigned>(hr) << std::dec
                   << L" supported=" << (supported ? 1 : 0)
                   << L" candidate_cu_min=" << static_cast<unsigned>(candidate.MinLumaCodingUnitSize)
                   << L" candidate_cu_max=" << static_cast<unsigned>(candidate.MaxLumaCodingUnitSize)
                   << L" candidate_hierarchy_inter=" << static_cast<unsigned>(candidate.max_transform_hierarchy_depth_inter)
                   << L" candidate_hierarchy_intra=" << static_cast<unsigned>(candidate.max_transform_hierarchy_depth_intra)
                   << L" output_support_flags=0x" << std::hex
                   << static_cast<unsigned>(requested.SupportFlags) << std::dec
                   << L" seh_fault_caught=" << (seh ? 1 : 0) << L"\n";
        if (supported) { accepted = true; break; }
    }
    std::wcout << L"event=d3d12_hevc_codec_config_summary profile=" << test.name
               << L" format=" << format_name(format)
               << L" candidate_accepted=" << (accepted ? 1 : 0) << L"\n";
}

void query_combined_encoder_support(ID3D12VideoDevice* device,
                                    const ProfileCase& profile_case,
                                    DXGI_FORMAT format,
                                    UINT frame_rate,
                                    bool& any_seh,
                                    const D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC* hevc_candidate = nullptr) {
    // Check whether the codec/input format, codec configuration, GOP, CBR
    // settings, subregion mode and 1080p resolution work together. The support
    // structure does not take a requested profile; SuggestedProfile is output.
    D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264 h264_config{};
    D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC hevc_config{};
    D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION codec_config{};
    if (profile_case.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
        h264_config.ConfigurationFlags =
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING;
        h264_config.DirectModeConfig = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_DIRECT_MODES_DISABLED;
        h264_config.DisableDeblockingFilterConfig =
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_SLICES_DEBLOCKING_MODE_0_ALL_LUMA_CHROMA_SLICE_BLOCK_EDGES_ALWAYS_FILTERED;
        codec_config.DataSize = sizeof(h264_config);
        codec_config.pH264Config = &h264_config;
    } else {
        // Keep combined support validation aligned with the candidate accepted
        // by the codec-configuration query. A previous probe hardcoded 64x64
        // CUs and hierarchy depth 2 here, even when that combination was not
        // supported by the adapter.
        if (hevc_candidate == nullptr) {
            return;
        }
        hevc_config.ConfigurationFlags = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_NONE;
        hevc_config.MinLumaCodingUnitSize = hevc_candidate->MinLumaCodingUnitSize;
        hevc_config.MaxLumaCodingUnitSize = hevc_candidate->MaxLumaCodingUnitSize;
        hevc_config.MinLumaTransformUnitSize = hevc_candidate->MinLumaTransformUnitSize;
        hevc_config.MaxLumaTransformUnitSize = hevc_candidate->MaxLumaTransformUnitSize;
        hevc_config.max_transform_hierarchy_depth_inter =
            hevc_candidate->max_transform_hierarchy_depth_inter;
        hevc_config.max_transform_hierarchy_depth_intra =
            hevc_candidate->max_transform_hierarchy_depth_intra;
        if (hevc_candidate->SupportFlags &
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_ASYMETRIC_MOTION_PARTITION_SUPPORT) {
            hevc_config.ConfigurationFlags |=
                D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_USE_ASYMETRIC_MOTION_PARTITION;
        }
        if (hevc_candidate->SupportFlags &
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_SAO_FILTER_SUPPORT) {
            hevc_config.ConfigurationFlags |=
                D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_ENABLE_SAO_FILTER;
        }
        if (hevc_candidate->SupportFlags &
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_DISABLING_LOOP_FILTER_ACROSS_SLICES_SUPPORT) {
            hevc_config.ConfigurationFlags |=
                D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_DISABLE_LOOP_FILTER_ACROSS_SLICES;
        }
        if (hevc_candidate->SupportFlags &
            D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_TRANSFORM_SKIP_SUPPORT) {
            hevc_config.ConfigurationFlags |=
                D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_ENABLE_TRANSFORM_SKIPPING;
        }
        codec_config.DataSize = sizeof(hevc_config);
        codec_config.pHEVCConfig = &hevc_config;
    }

    D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_H264 h264_gop{};
    D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_HEVC hevc_gop{};
    D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE gop{};
    if (profile_case.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
        h264_gop.GOPLength = frame_rate * 2;
        h264_gop.PPicturePeriod = 1;
        h264_gop.pic_order_cnt_type = 0;
        h264_gop.log2_max_frame_num_minus4 = 0;
        h264_gop.log2_max_pic_order_cnt_lsb_minus4 = 0;
        gop.DataSize = sizeof(h264_gop);
        gop.pH264GroupOfPictures = &h264_gop;
    } else {
        hevc_gop.GOPLength = frame_rate * 2;
        hevc_gop.PPicturePeriod = 1;
        hevc_gop.log2_max_pic_order_cnt_lsb_minus4 = 0;
        gop.DataSize = sizeof(hevc_gop);
        gop.pHEVCGroupOfPictures = &hevc_gop;
    }

    const UINT64 target_bitrate = profile_case.codec == D3D12_VIDEO_ENCODER_CODEC_H264
        ? (frame_rate == 30 ? 14'000'000ull : 17'000'000ull)
        : (frame_rate == 30 ? 8'000'000ull : 10'000'000ull);
    D3D12_VIDEO_ENCODER_RATE_CONTROL_CBR cbr{};
    cbr.TargetBitRate = target_bitrate;
    cbr.VBVCapacity = target_bitrate * 2;
    cbr.InitialVBVFullness = target_bitrate;
    D3D12_VIDEO_ENCODER_RATE_CONTROL rate_control{};
    rate_control.Mode = D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CBR;
    rate_control.Flags = D3D12_VIDEO_ENCODER_RATE_CONTROL_FLAG_NONE;
    rate_control.ConfigParams.DataSize = sizeof(cbr);
    rate_control.ConfigParams.pConfiguration_CBR = &cbr;
    rate_control.TargetFrameRate = {frame_rate, 1};

    const D3D12_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC resolution{1920, 1080};
    D3D12_FEATURE_DATA_VIDEO_ENCODER_RESOLUTION_SUPPORT_LIMITS resolution_limits{};
    D3D12_FEATURE_DATA_VIDEO_ENCODER_SUPPORT support{};
    support.NodeIndex = 0;
    support.Codec = profile_case.codec;
    support.InputFormat = format;
    support.CodecConfiguration = codec_config;
    support.CodecGopSequence = gop;
    support.RateControl = rate_control;
    support.IntraRefresh = D3D12_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE;
    support.SubregionFrameEncoding = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;
    support.ResolutionsListCount = 1;
    support.pResolutionList = &resolution;
    support.MaxReferenceFramesInDPB = 2;
    support.pResolutionDependentSupport = &resolution_limits;

    // These are output descriptors, but their tagged unions still need valid
    // backing storage before the driver writes the suggested values.
    ProfileStorage suggested_storage;
    auto suggested_profile = suggested_storage.descriptor(profile_case.codec);
    auto suggested_level = suggested_storage.level_descriptor(profile_case.codec, false);
    support.SuggestedProfile = suggested_profile;
    support.SuggestedLevel = suggested_level;

    bool seh = false;
    const HRESULT hr = check_video_feature_safely(
        device, D3D12_FEATURE_VIDEO_ENCODER_SUPPORT, &support, sizeof(support), &seh);
    any_seh = any_seh || seh;
    const bool general_support_ok =
        (support.SupportFlags & D3D12_VIDEO_ENCODER_SUPPORT_FLAG_GENERAL_SUPPORT_OK) != 0;
    const unsigned suggested_profile_value = profile_case.codec == D3D12_VIDEO_ENCODER_CODEC_H264
        ? static_cast<unsigned>(suggested_storage.h264)
        : static_cast<unsigned>(suggested_storage.hevc);
    const unsigned suggested_level_value = profile_case.codec == D3D12_VIDEO_ENCODER_CODEC_H264
        ? static_cast<unsigned>(suggested_storage.min_h264_level)
        : static_cast<unsigned>(suggested_storage.min_hevc_level.Level);
    std::wcout << L"event=d3d12_encoder_combined_support codec=" << codec_name(profile_case.codec)
               << L" profile_context=" << profile_case.name
               << L" format=" << format_name(format)
               << L" resolution=1920x1080 fps=" << frame_rate
               << L" rate_control=cbr target_bps=" << target_bitrate
               << L" gop_frames=" << frame_rate * 2
               << (hevc_candidate
                   ? L" cu_min=" + std::to_wstring(static_cast<unsigned>(hevc_candidate->MinLumaCodingUnitSize))
                     + L" cu_max=" + std::to_wstring(static_cast<unsigned>(hevc_candidate->MaxLumaCodingUnitSize))
                     + L" tu_min=" + std::to_wstring(static_cast<unsigned>(hevc_candidate->MinLumaTransformUnitSize))
                     + L" tu_max=" + std::to_wstring(static_cast<unsigned>(hevc_candidate->MaxLumaTransformUnitSize))
                     + L" hierarchy_inter=" + std::to_wstring(hevc_candidate->max_transform_hierarchy_depth_inter)
                     + L" hierarchy_intra=" + std::to_wstring(hevc_candidate->max_transform_hierarchy_depth_intra)
                   : std::wstring{})
               << L" query_hr=0x" << std::hex << static_cast<unsigned>(hr) << std::dec
               << L" support_flags=0x" << std::hex << static_cast<unsigned>(support.SupportFlags)
               << L" validation_flags=0x" << static_cast<unsigned>(support.ValidationFlags) << std::dec
               << L" max_reference_frames=" << support.MaxReferenceFramesInDPB
               << L" suggested_profile_data_size=" << support.SuggestedProfile.DataSize
               << L" suggested_profile_value=" << suggested_profile_value
               << L" suggested_level_data_size=" << support.SuggestedLevel.DataSize
               << L" suggested_level_value=" << suggested_level_value
               << L" max_subregions=" << resolution_limits.MaxSubregionsNumber
               << L" general_support_ok=" << (general_support_ok ? 1 : 0)
               << L" supported=" << (!seh && SUCCEEDED(hr) && general_support_ok ? 1 : 0)
               << L" seh_fault_caught=" << (seh ? 1 : 0) << L"\n";

    if (frame_rate != 30 || seh || FAILED(hr) || !general_support_ok) {
        return;
    }

    D3D12_FEATURE_DATA_VIDEO_ENCODER_RESOURCE_REQUIREMENTS requirements{};
    requirements.NodeIndex = 0;
    requirements.Codec = profile_case.codec;
    requirements.Profile = support.SuggestedProfile;
    requirements.InputFormat = format;
    requirements.PictureTargetResolution = resolution;
    seh = false;
    const HRESULT requirements_hr = check_video_feature_safely(
        device, D3D12_FEATURE_VIDEO_ENCODER_RESOURCE_REQUIREMENTS,
        &requirements, sizeof(requirements), &seh);
    any_seh = any_seh || seh;
    std::wcout << L"event=d3d12_encoder_resource_requirements codec=" << codec_name(profile_case.codec)
               << L" format="
               << format_name(format) << L" resolution=1920x1080 query_hr=0x"
               << std::hex << static_cast<unsigned>(requirements_hr) << std::dec
               << L" supported=" << (!seh && SUCCEEDED(requirements_hr) && requirements.IsSupported ? 1 : 0)
               << L" bitstream_alignment=" << requirements.CompressedBitstreamBufferAccessAlignment
               << L" metadata_alignment=" << requirements.EncoderMetadataBufferAccessAlignment
               << L" max_metadata_bytes=" << requirements.MaxEncoderOutputMetadataBufferSize
               << L" seh_fault_caught=" << (seh ? 1 : 0) << L"\n";
    if (seh || FAILED(requirements_hr) || !requirements.IsSupported) {
        return;
    }

    ComPtr<ID3D12VideoDevice3> device3;
    const HRESULT device3_hr = device->QueryInterface(IID_PPV_ARGS(&device3));
    if (FAILED(device3_hr) || !device3) {
        std::wcout << L"event=d3d12_encoder_object_creation interface_hr=0x"
                   << std::hex << static_cast<unsigned>(device3_hr) << std::dec
                   << L" encoder_hr=0x" << std::hex << static_cast<unsigned>(E_NOINTERFACE)
                   << L" heap_hr=0x" << static_cast<unsigned>(E_NOINTERFACE) << std::dec
                   << L" created=0\n";
        return;
    }

    D3D12_VIDEO_ENCODER_DESC encoder_desc{};
    encoder_desc.NodeMask = 0;
    encoder_desc.Flags = D3D12_VIDEO_ENCODER_FLAG_NONE;
    encoder_desc.EncodeCodec = profile_case.codec;
    encoder_desc.EncodeProfile = support.SuggestedProfile;
    encoder_desc.InputFormat = format;
    encoder_desc.CodecConfiguration = codec_config;
    encoder_desc.MaxMotionEstimationPrecision = D3D12_VIDEO_ENCODER_MOTION_ESTIMATION_PRECISION_MODE_MAXIMUM;
    ComPtr<ID3D12VideoEncoder> encoder;
    const HRESULT encoder_hr = device3->CreateVideoEncoder(
        &encoder_desc, IID_PPV_ARGS(&encoder));

    D3D12_VIDEO_ENCODER_HEAP_DESC heap_desc{};
    heap_desc.NodeMask = 0;
    heap_desc.Flags = D3D12_VIDEO_ENCODER_HEAP_FLAG_NONE;
    heap_desc.EncodeCodec = profile_case.codec;
    heap_desc.EncodeProfile = support.SuggestedProfile;
    heap_desc.EncodeLevel = support.SuggestedLevel;
    heap_desc.ResolutionsListCount = 1;
    heap_desc.pResolutionList = &resolution;
    ComPtr<ID3D12VideoEncoderHeap> encoder_heap;
    HRESULT heap_hr = E_ABORT;
    if (SUCCEEDED(encoder_hr) && encoder) {
        heap_hr = device3->CreateVideoEncoderHeap(
            &heap_desc, IID_PPV_ARGS(&encoder_heap));
    }
    std::wcout << L"event=d3d12_encoder_object_creation codec=" << codec_name(profile_case.codec)
               << L" profile=" << suggested_profile_value << L" format=" << format_name(format)
               << L" resolution=1920x1080 fps=30 encoder_hr=0x" << std::hex
               << static_cast<unsigned>(encoder_hr) << L" heap_hr="
               << static_cast<unsigned>(heap_hr) << std::dec
               << L" encoder_created=" << (encoder ? 1 : 0)
               << L" heap_created=" << (encoder_heap ? 1 : 0) << L"\n";
}

void query_combined_hevc_configurations(ID3D12VideoDevice* device,
                                        const ProfileCase& profile_case,
                                        DXGI_FORMAT format,
                                        UINT frame_rate,
                                        bool& any_seh) {
    constexpr std::array<D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC, 5> candidates{{
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 3, 3},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 0, 0},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 2, 2},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 2, 2},
        {D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_NONE,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_64x64,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4,
         D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32, 4, 4}
    }};
    for (const auto& candidate : candidates) {
        auto candidate_with_caps = candidate;
        ProfileStorage profile_storage;
        profile_storage.hevc = static_cast<D3D12_VIDEO_ENCODER_PROFILE_HEVC>(
            profile_case.profile_value);
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT codec_support{};
        codec_support.DataSize = sizeof(candidate_with_caps);
        codec_support.pHEVCSupport = &candidate_with_caps;
        D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT config_support{};
        config_support.NodeIndex = 0;
        config_support.Codec = D3D12_VIDEO_ENCODER_CODEC_HEVC;
        config_support.Profile = profile_storage.descriptor(D3D12_VIDEO_ENCODER_CODEC_HEVC);
        config_support.CodecSupportLimits = codec_support;
        bool seh = false;
        const HRESULT config_hr = check_video_feature_safely(device,
            D3D12_FEATURE_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT,
            &config_support, sizeof(config_support), &seh);
        any_seh = any_seh || seh;
        if (seh || FAILED(config_hr) || !config_support.IsSupported) {
            continue;
        }
        query_combined_encoder_support(device, profile_case, format, frame_rate,
                                       any_seh, &candidate_with_caps);
    }
}


} // namespace

int wmain() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=com hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 1;
    }
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_hr)) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=mf hr=0x" << std::hex
                   << static_cast<unsigned>(mf_hr) << std::endl;
        CoUninitialize();
        return 1;
    }
    sr::ProbeResult baseline{};
    if (!sr::EncoderProbe::run(baseline) || !baseline.d3d_device) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=d3d11_adapter_discovery" << std::endl;
        MFShutdown(); CoUninitialize();
        return 2;
    }
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    hr = baseline.d3d_device.As(&dxgi_device);
    if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr) || !adapter) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=selected_adapter hr=0x"
                   << std::hex << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 3;
    }
    ComPtr<ID3D12Device> d3d12_device;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                           IID_PPV_ARGS(&d3d12_device));
    if (FAILED(hr) || !d3d12_device) {
        std::wcout << L"event=d3d12_probe_unavailable adapter=" << baseline.adapter_name
                   << L" hr=0x" << std::hex << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 0;
    }
    ComPtr<ID3D12VideoDevice> video_device;
    hr = d3d12_device.As(&video_device);
    if (FAILED(hr) || !video_device) {
        std::wcout << L"event=d3d12_video_interface_unavailable adapter="
                   << baseline.adapter_name << L" hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 0;
    }

    std::wcout << L"event=d3d12_video_adapter adapter=" << baseline.adapter_name
               << L" device_creation=ok video_interface=ok\n";
    constexpr std::array<ProfileCase, 4> profiles{{
        {D3D12_VIDEO_ENCODER_CODEC_H264, L"main", D3D12_VIDEO_ENCODER_PROFILE_H264_MAIN},
        {D3D12_VIDEO_ENCODER_CODEC_H264, L"high", D3D12_VIDEO_ENCODER_PROFILE_H264_HIGH},
        {D3D12_VIDEO_ENCODER_CODEC_HEVC, L"main", D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN},
        {D3D12_VIDEO_ENCODER_CODEC_HEVC, L"main10", D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN10}
    }};
    constexpr std::array<DXGI_FORMAT, 2> formats{DXGI_FORMAT_NV12, DXGI_FORMAT_P010};
    bool any_seh = false;
    for (const auto& profile : profiles) {
        for (const auto format : formats) {
            const bool supported = query_profile_format(video_device.Get(), profile, format, any_seh);
            if (supported) {
                if (profile.codec == D3D12_VIDEO_ENCODER_CODEC_HEVC) {
                    query_hevc_configuration(video_device.Get(), profile, format, any_seh);
                }
            }
        }
    }
    constexpr std::array<UINT, 2> frame_rates{30, 60};
    for (const UINT frame_rate : frame_rates) {
        query_combined_encoder_support(video_device.Get(), profiles[0], DXGI_FORMAT_NV12,
                                       frame_rate, any_seh);
        query_combined_encoder_support(video_device.Get(), profiles[1], DXGI_FORMAT_NV12,
                                       frame_rate, any_seh);
        query_combined_hevc_configurations(video_device.Get(), profiles[2], DXGI_FORMAT_NV12,
                                           frame_rate, any_seh);
        query_combined_hevc_configurations(video_device.Get(), profiles[3], DXGI_FORMAT_P010,
                                           frame_rate, any_seh);
    }
    MFShutdown();
    CoUninitialize();
    return any_seh ? 4 : 0;
}
