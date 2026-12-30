// Fedora Screen Recorder: C++23 + GTK4 + xdg-desktop-portal + PipeWire/GStreamer.
// Wayland source selection remains owned by GNOME's ScreenCast portal.

#include <adwaita.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/audio/audio.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/gstvideometa.h>
#include <gst/video/video-event.h>
#include <gst/video/video-info-dma.h>
#include <libportal/portal.h>
#include <libportal-gtk4/portal-gtk4.h>

#include "profile_policy.h"
#include "audio_pipeline_builder.h"
#include "audio_continuity.h"
#include "camera_devices.h"
#include "telemetry.h"
#include "recovery_actions.h"
#include "camera_preview_policy.h"
#include "recording_faults.h"
#include "encoder_policy.h"
#include "camera_composition_policy.h"
#include "camera_pipeline_builder.h"
#include "recording_clock.h"
#include "pipeline_memory_trace.h"
#include "pipewire_capture_policy.h"
#include "pipeline_queue_trace.h"
#include "encoded_queue_policy.h"
#include "portal_restore_token.h"
#include "disk_space_policy.h"
#include "stream_output_policy.h"
#include "recording_segments.h"
#include "recording_commit_worker.h"
#ifdef SR_HAVE_FFMPEG_STREAMING
#include "streaming/gst_rtmp_publisher.h"
#include "streaming/gst_enhanced_rtmp_sink.h"
#endif

#include <chrono>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <format>
#include <limits>
#include <optional>
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace {

constexpr char kAppId[] = "io.github.screenrecorder.Fedora";
constexpr guint kFinalizationTimeoutSeconds = 30;

struct AppSettings {
    bool system_audio{true};
    bool microphone{};
    bool preserve_original_microphone{true};
    bool independent_voice_backup{true};
    bool high_quality{};
    bool battery_saver{};
    bool hevc_local{true};
    bool hevc_quality_based{true};
    bool camera{};
    bool camera_preview{true};
    bool camera_horizontal_flip{true};
    bool audio_only_mode{};
    bool remember_capture_source{};
    std::string camera_device;
    int fps{30};
    std::string output_dir;
};

std::filesystem::path settings_path() {
    return std::filesystem::path(g_get_user_config_dir()) / "fedora-screen-recorder" / "settings.ini";
}

std::filesystem::path portal_restore_token_path() {
    return std::filesystem::path(g_get_user_state_dir()) /
           "fedora-screen-recorder" / "portal-restore.token";
}

AppSettings load_settings() {
    AppSettings settings;
    GKeyFile* key_file = g_key_file_new();
    GError* error = nullptr;
    const auto path = settings_path().string();
    if (g_key_file_load_from_file(key_file, path.c_str(), G_KEY_FILE_NONE, &error)) {
        settings.system_audio = g_key_file_get_boolean(key_file, "Recording", "system_audio", nullptr);
        settings.microphone = g_key_file_get_boolean(key_file, "Recording", "microphone", nullptr);
        GError* original_mic_error = nullptr;
        const bool preserve_original_microphone = g_key_file_get_boolean(
            key_file, "Recording", "preserve_original_microphone", &original_mic_error);
        if (!original_mic_error) settings.preserve_original_microphone = preserve_original_microphone;
        g_clear_error(&original_mic_error);
        GError* voice_backup_error = nullptr;
        const bool independent_voice_backup = g_key_file_get_boolean(
            key_file, "Recording", "independent_voice_backup", &voice_backup_error);
        if (!voice_backup_error) settings.independent_voice_backup = independent_voice_backup;
        g_clear_error(&voice_backup_error);
        settings.high_quality = g_key_file_get_boolean(key_file, "Video", "high_quality", nullptr);
        settings.battery_saver = g_key_file_get_boolean(key_file, "Video", "battery_saver", nullptr);
        GError* hevc_error = nullptr;
        const bool hevc_local = g_key_file_get_boolean(key_file, "Video", "hevc_local", &hevc_error);
        if (!hevc_error) settings.hevc_local = hevc_local;
        g_clear_error(&hevc_error);
        GError* hevc_quality_error = nullptr;
        const bool hevc_quality_based = g_key_file_get_boolean(
            key_file, "Video", "hevc_quality_based", &hevc_quality_error);
        if (!hevc_quality_error) settings.hevc_quality_based = hevc_quality_based;
        g_clear_error(&hevc_quality_error);
        settings.camera = g_key_file_get_boolean(key_file, "Camera", "enabled", nullptr);
        GError* restore_error = nullptr;
        const bool remember_capture_source = g_key_file_get_boolean(
            key_file, "ScreenCapture", "remember_source", &restore_error);
        if (!restore_error) settings.remember_capture_source = remember_capture_source;
        g_clear_error(&restore_error);
        GError* preview_error = nullptr;
        const bool camera_preview = g_key_file_get_boolean(key_file, "Camera", "preview", &preview_error);
        if (!preview_error) settings.camera_preview = camera_preview;
        g_clear_error(&preview_error);
        GError* flip_error = nullptr;
        const bool camera_horizontal_flip = g_key_file_get_boolean(
            key_file, "Camera", "horizontal_flip", &flip_error);
        if (!flip_error) settings.camera_horizontal_flip = camera_horizontal_flip;
        g_clear_error(&flip_error);
        GError* audio_mode_error = nullptr;
        const bool audio_only_mode = g_key_file_get_boolean(
            key_file, "Recording", "audio_only_mode", &audio_mode_error);
        if (!audio_mode_error) settings.audio_only_mode = audio_only_mode;
        g_clear_error(&audio_mode_error);
        gchar* camera_device = g_key_file_get_string(key_file, "Camera", "device", nullptr);
        if (camera_device) settings.camera_device = camera_device;
        g_free(camera_device);
        settings.fps = g_key_file_get_integer(key_file, "Video", "fps", nullptr);
        gchar* output = g_key_file_get_string(key_file, "Storage", "output_dir", nullptr);
        if (output) settings.output_dir = output;
        g_free(output);
    }
    g_clear_error(&error);
    g_key_file_unref(key_file);
    return settings;
}

void save_settings(const AppSettings& settings) {
    std::error_code error;
    std::filesystem::create_directories(settings_path().parent_path(), error);
    if (error) return;
    GKeyFile* key_file = g_key_file_new();
    g_key_file_set_boolean(key_file, "Recording", "system_audio", settings.system_audio);
    g_key_file_set_boolean(key_file, "Recording", "microphone", settings.microphone);
    g_key_file_set_boolean(key_file, "Recording", "preserve_original_microphone",
                           settings.preserve_original_microphone);
    g_key_file_set_boolean(key_file, "Recording", "independent_voice_backup",
                           settings.independent_voice_backup);
    g_key_file_set_boolean(key_file, "Recording", "audio_only_mode", settings.audio_only_mode);
    g_key_file_set_boolean(key_file, "Video", "high_quality", settings.high_quality);
    g_key_file_set_boolean(key_file, "Video", "battery_saver", settings.battery_saver);
    g_key_file_set_boolean(key_file, "Video", "hevc_local", settings.hevc_local);
    g_key_file_set_boolean(key_file, "Video", "hevc_quality_based", settings.hevc_quality_based);
    g_key_file_set_boolean(key_file, "Camera", "enabled", settings.camera);
    g_key_file_set_boolean(key_file, "ScreenCapture", "remember_source", settings.remember_capture_source);
    g_key_file_set_boolean(key_file, "Camera", "preview", settings.camera_preview);
    g_key_file_set_boolean(key_file, "Camera", "horizontal_flip", settings.camera_horizontal_flip);
    g_key_file_set_string(key_file, "Camera", "device", settings.camera_device.c_str());
    g_key_file_set_integer(key_file, "Video", "fps", settings.fps);
    g_key_file_set_string(key_file, "Storage", "output_dir", settings.output_dir.c_str());
    gsize length = 0;
    gchar* data = g_key_file_to_data(key_file, &length, nullptr);
    const auto path = settings_path().string();
    g_file_set_contents(path.c_str(), data, static_cast<gssize>(length), nullptr);
    g_free(data);
    g_key_file_unref(key_file);
}

std::string default_output_directory() {
    const char* videos = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    return (std::filesystem::path(videos ? videos : g_get_home_dir()) / "Screen Recordings").string();
}

std::string output_path(const std::string& configured_output_dir, bool audio_only = false) {
    const auto directory = std::filesystem::path(configured_output_dir.empty() ? default_output_directory() : configured_output_dir);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) return {};
    const auto now = std::chrono::system_clock::now();
    const auto stamp = std::format("{:%Y-%m-%d_%H-%M-%S}", now);
    const std::string stem = audio_only ? "Voice Recording" : "Screen Recording";
    const std::string suffix = audio_only ? ".partial.mka" : ".partial.mp4";
    auto candidate = sr::fedora::segmented_location_pattern(
        directory / std::format("{} {}{}", stem, stamp, suffix));
    const auto first_segment_path = [](const std::filesystem::path& pattern) {
        auto value = pattern.filename().string();
        if (const auto marker = value.find(sr::fedora::kSegmentIndexPattern);
            marker != std::string::npos) value.replace(marker, sr::fedora::kSegmentIndexPattern.size(), "00000");
        return pattern.parent_path() / value;
    };
    auto segment_collision = [&]() -> std::optional<bool> {
        const auto first_partial = first_segment_path(candidate);
        std::error_code status_error;
        const auto partial_status = std::filesystem::symlink_status(first_partial, status_error);
        if (status_error && status_error != std::errc::no_such_file_or_directory) return std::nullopt;
        if (!status_error && partial_status.type() != std::filesystem::file_type::not_found) return true;
        status_error.clear();
        const auto final_status = std::filesystem::symlink_status(
            sr::fedora::finalized_segment_path(first_partial), status_error);
        if (status_error && status_error != std::errc::no_such_file_or_directory) return std::nullopt;
        return !status_error && final_status.type() != std::filesystem::file_type::not_found;
    };
    for (unsigned index = 2;; ++index) {
        const auto collision = segment_collision();
        if (!collision) return {};
        if (!*collision) break;
        candidate = sr::fedora::segmented_location_pattern(
            directory / std::format("{} {} ({}){}", stem, stamp, index, suffix));
    }
    return candidate.string();
}

bool has_element(const char* name) {
    GstElementFactory* factory = gst_element_factory_find(name);
    if (!factory) return false;
    gst_object_unref(factory);
    return true;
}

using sr::fedora::RecordingProfile;

struct EncoderChoice {
    sr::fedora::EncoderKind kind{sr::fedora::EncoderKind::OpenH264};
    std::string element;
    std::string name;
    bool hardware;
    bool hevc{};
};

bool is_on_ac_power() {
    // UPower is present on Fedora Workstation. Treat lookup failures as AC so a
    // desktop machine never receives an unexpected quality reduction.
    GError* error = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
    if (!bus) {
        g_clear_error(&error);
        return true;
    }
    GVariant* reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.UPower", "/org/freedesktop/UPower",
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.freedesktop.UPower", "OnBattery"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &error);
    g_object_unref(bus);
    if (!reply) {
        g_clear_error(&error);
        return true;
    }
    GVariant* boxed = nullptr;
    g_variant_get(reply, "(@v)", &boxed);
    GVariant* value = g_variant_get_variant(boxed);
    const bool on_battery = g_variant_get_boolean(value);
    g_variant_unref(value);
    g_variant_unref(boxed);
    g_variant_unref(reply);
    return !on_battery;
}

RecordingProfile selected_profile(bool high_quality, bool battery_saver, int fps) {
    return sr::fedora::profile_for(high_quality, battery_saver, is_on_ac_power(), fps);
}

std::vector<EncoderChoice> choose_encoders(const RecordingProfile& profile,
                                           bool prefer_h265 = true,
                                           bool quality_based_hevc = false) {
    // Prefer Intel VA low-power H.265 and retain H.264 candidates as startup
    // fallbacks and as an explicit compatibility mode.
    // The no-camera hardware branch uses VA
    // post-processing and requests VA-backed NV12 encoder input. The portal's
    // source-FD import/copy behavior is measured separately by the opt-in trace.
    // OpenH264 is a portable fallback only.
    std::vector<EncoderChoice> candidates;
    const auto available = sr::fedora::encoder_candidates({
        has_element("vah264lpenc"), has_element("qsvh264enc"), has_element("vah264enc"),
        has_element("openh264enc"), has_element("vah265lpenc")}, prefer_h265);
    for (const auto kind : available) {
        switch (kind) {
            case sr::fedora::EncoderKind::VaH265LowPower:
                candidates.push_back({kind,
                    sr::fedora::encoder_pipeline_fragment(kind,
                        profile.bitrate_kbps * 4 / 5, profile.fps,
                        quality_based_hevc),
                    "Intel VA-API low-power H.265", true, true});
                break;
            case sr::fedora::EncoderKind::VaLowPower:
                candidates.push_back({kind, sr::fedora::encoder_pipeline_fragment(kind, profile.bitrate_kbps, profile.fps), "Intel VA-API low-power H.264", true, false});
                break;
            case sr::fedora::EncoderKind::QuickSync:
                candidates.push_back({kind, sr::fedora::encoder_pipeline_fragment(kind, profile.bitrate_kbps, profile.fps), "Intel Quick Sync H.264", true, false});
                break;
            case sr::fedora::EncoderKind::VaApi:
                candidates.push_back({kind, sr::fedora::encoder_pipeline_fragment(kind, profile.bitrate_kbps, profile.fps), "VA-API H.264", true, false});
                break;
            case sr::fedora::EncoderKind::OpenH264:
                candidates.push_back({kind, sr::fedora::encoder_pipeline_fragment(kind, profile.bitrate_kbps, profile.fps), "OpenH264 software fallback", false, false});
                break;
        }
    }
    return candidates;
}

bool pipeline_memory_trace_enabled() {
    const char* value = g_getenv("SCREEN_RECORDER_TRACE_MEMORY");
    return value && (g_strcmp0(value, "1") == 0 || g_ascii_strcasecmp(value, "true") == 0);
}

bool pipeline_queue_trace_enabled() {
    const char* value = g_getenv("SCREEN_RECORDER_TRACE_QUEUES");
    return value && (g_strcmp0(value, "1") == 0 || g_ascii_strcasecmp(value, "true") == 0);
}

void attach_pipeline_queue_trace(GstElement* pipeline, const char* queue_name, std::string stage,
                                 bool log_saturation_events = true) {
    GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline), queue_name);
    if (!queue) return;
    sr::fedora::attach_pipeline_queue_trace(queue, std::move(stage), log_saturation_events);
    gst_object_unref(queue);
}

void attach_pipeline_queue_traces(GstElement* pipeline) {
    attach_pipeline_queue_trace(pipeline, "raw_video_queue", "raw-video");
    attach_pipeline_queue_trace(pipeline, "encoded_video_queue", "encoded-video");
    attach_pipeline_queue_trace(pipeline, "screen_gpu_queue", "camera-screen-gpu");
    attach_pipeline_queue_trace(pipeline, "camera_record_gpu_queue", "camera-record-gpu");
    attach_pipeline_queue_trace(pipeline, "camera_source_queue", "camera-source");
    attach_pipeline_queue_trace(pipeline, "camera_record_queue", "camera-record");
    attach_pipeline_queue_trace(pipeline, "camera_record_input_queue", "camera-record-input");
    attach_pipeline_queue_trace(pipeline, "camera_preview_queue", "camera-preview");
    attach_pipeline_queue_trace(pipeline, "aac_packet_queue", "aac-packets");
    attach_pipeline_queue_trace(pipeline, "voice_packet_queue", "voice-packets");
    attach_pipeline_queue_trace(pipeline, "system_audio_input_queue", "system-audio-input");
    attach_pipeline_queue_trace(pipeline, "microphone_input_queue", "microphone-input");
    attach_pipeline_queue_trace(pipeline, "original_microphone_queue", "microphone-original");
    attach_pipeline_queue_trace(pipeline, "original_microphone_packet_queue", "microphone-original-packets");
    attach_pipeline_queue_trace(pipeline, "rtmp_video_queue", "rtmps-video-boundary");
    attach_pipeline_queue_trace(pipeline, "rtmp_audio_queue", "rtmps-audio-boundary");
}

void attach_audio_queue_overrun_counters(GstElement* pipeline) {
    attach_pipeline_queue_trace(pipeline, "voice_packet_queue", "voice-packets", false);
    attach_pipeline_queue_trace(pipeline, "system_audio_input_queue", "system-audio-input", false);
    attach_pipeline_queue_trace(pipeline, "microphone_input_queue", "microphone-input", false);
    attach_pipeline_queue_trace(pipeline, "original_microphone_queue", "microphone-original", false);
    attach_pipeline_queue_trace(pipeline, "original_microphone_packet_queue", "microphone-original-packets", false);
}

struct AudioContinuityProbeContext {
    std::shared_ptr<sr::fedora::AudioContinuityTracker> tracker;
    GstAudioInfo audio_info;
    bool has_audio_info{};
};

GstPadProbeReturn trace_audio_continuity(GstPad*, GstPadProbeInfo* info,
                                         gpointer user_data) {
    auto* context = static_cast<AudioContinuityProbeContext*>(user_data);
    if (!context || !context->tracker) return GST_PAD_PROBE_OK;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
        if (event && GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            gst_audio_info_init(&context->audio_info);
            context->has_audio_info =
                caps && gst_audio_info_from_caps(&context->audio_info, caps) &&
                GST_AUDIO_INFO_BPF(&context->audio_info) > 0;
        }
        return GST_PAD_PROBE_OK;
    }
    GstBuffer* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buffer) return GST_PAD_PROBE_OK;
    constexpr auto unknown = (std::numeric_limits<std::uint64_t>::max)();
    const auto pts = GST_BUFFER_PTS(buffer);
    const auto duration = GST_BUFFER_DURATION(buffer);
    std::uint64_t pcm_samples = 0;
    std::uint32_t sample_rate = 0;
    if (context->has_audio_info) {
        sample_rate = static_cast<std::uint32_t>(GST_AUDIO_INFO_RATE(&context->audio_info));
        pcm_samples = gst_buffer_get_size(buffer) /
            static_cast<std::uint64_t>(GST_AUDIO_INFO_BPF(&context->audio_info));
    }
    context->tracker->observe(
        GST_CLOCK_TIME_IS_VALID(pts) ? pts : unknown,
        GST_CLOCK_TIME_IS_VALID(duration) ? duration : 0,
        GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DISCONT),
        pcm_samples, sample_rate);
    return GST_PAD_PROBE_OK;
}

std::array<std::shared_ptr<sr::fedora::AudioContinuityTracker>, 6>
attach_audio_continuity_probes(GstElement* pipeline) {
    constexpr std::array<const char*, 6> names{
        "microphone_input_queue", "system_audio_input_queue",
        "voice_packet_queue", "aac_packet_queue", "original_microphone_queue",
        "original_microphone_packet_queue"};
    std::array<std::shared_ptr<sr::fedora::AudioContinuityTracker>, 6> result{};
    for (std::size_t index = 0; index < names.size(); ++index) {
        GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline), names[index]);
        if (!queue) continue;
        GstPad* source = gst_element_get_static_pad(queue, "src");
        gst_object_unref(queue);
        if (!source) continue;
        auto tracker = std::make_shared<sr::fedora::AudioContinuityTracker>();
        auto* context = new AudioContinuityProbeContext{tracker, {}, false};
        gst_audio_info_init(&context->audio_info);
        const auto probe = gst_pad_add_probe(
            source,
            static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER |
                                         GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
            trace_audio_continuity, context,
            [](gpointer data) { delete static_cast<AudioContinuityProbeContext*>(data); });
        gst_object_unref(source);
        if (probe == 0) {
            delete context;
            continue;
        }
        result[index] = std::move(tracker);
    }
    return result;
}

struct PipelineTraceProbe {
    PipelineTraceProbe(std::string stage_name, std::string diagnostics)
        : stage(std::move(stage_name)), diagnostics_path(std::move(diagnostics)) {}

    std::string stage;
    std::string diagnostics_path;
    std::atomic_bool caps_reported{};
    std::atomic_bool allocation_reported{};
    std::atomic_bool buffer_reported{};
};

std::mutex pipeline_memory_diagnostics_mutex;

std::string diagnostic_single_line(std::string_view value) {
    std::string result;
    result.reserve(std::min<std::size_t>(value.size(), 512));
    for (const char character : value) {
        if (result.size() == 512) break;
        result.push_back(character == '\n' || character == '\r' || character == '\t'
                             ? ' ' : character);
    }
    return result;
}

void append_pipeline_memory_diagnostic(std::string_view diagnostics_path,
                                       std::string_view kind,
                                       std::string_view detail) {
    const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
    std::ofstream file(std::string{diagnostics_path}, std::ios::app);
    if (file) file << "pipeline_memory kind=" << kind << ' ' << detail << '\n';
}

std::string allocation_query_summary(GstQuery* query) {
    std::string result = std::format(
        "pools={} allocator_params={}",
        gst_query_get_n_allocation_pools(query),
        gst_query_get_n_allocation_params(query));

    const guint pool_count = gst_query_get_n_allocation_pools(query);
    for (guint index = 0; index < pool_count; ++index) {
        GstBufferPool* pool = nullptr;
        guint size = 0;
        guint minimum = 0;
        guint maximum = 0;
        gst_query_parse_nth_allocation_pool(query, index, &pool, &size, &minimum, &maximum);
        const char* pool_name = pool ? GST_OBJECT_NAME(pool) : "default";
        result += std::format(" pool[{}]={}:size={},min={},max={}",
                              index, pool_name, size, minimum, maximum);
    }

    const guint allocator_count = gst_query_get_n_allocation_params(query);
    for (guint index = 0; index < allocator_count; ++index) {
        GstAllocator* allocator = nullptr;
        GstAllocationParams params{};
        gst_query_parse_nth_allocation_param(query, index, &allocator, &params);
        const char* allocator_type = allocator ? allocator->mem_type : "default";
        result += std::format(" allocator[{}]={}", index, allocator_type);
    }
    return result;
}

GstPadProbeReturn trace_pipeline_pad(GstPad* pad, GstPadProbeInfo* info, gpointer data) {
    auto* context = static_cast<PipelineTraceProbe*>(data);
    const auto probe_type = GST_PAD_PROBE_INFO_TYPE(info);

    if ((probe_type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) != 0) {
        GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
        if (event && GST_EVENT_TYPE(event) == GST_EVENT_CAPS &&
            !context->caps_reported.exchange(true, std::memory_order_relaxed)) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            const auto caps_summary = sr::fedora::pipeline_caps_to_string(caps);
            g_message("pipeline-memory caps stage=%s pad=%s caps=%s",
                      context->stage.c_str(), GST_PAD_NAME(pad), caps_summary.c_str());
            append_pipeline_memory_diagnostic(
                context->diagnostics_path, "caps",
                std::format("stage={} pad={} caps={}", context->stage,
                            GST_PAD_NAME(pad), caps_summary));
        }
    }

    if ((probe_type & (GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM | GST_PAD_PROBE_TYPE_QUERY_UPSTREAM)) != 0) {
        GstQuery* query = GST_PAD_PROBE_INFO_QUERY(info);
        if (query && GST_QUERY_TYPE(query) == GST_QUERY_ALLOCATION &&
            !context->allocation_reported.exchange(true, std::memory_order_relaxed)) {
            const auto summary = allocation_query_summary(query);
            g_message("pipeline-memory allocation stage=%s pad=%s %s",
                      context->stage.c_str(), GST_PAD_NAME(pad), summary.c_str());
            append_pipeline_memory_diagnostic(
                context->diagnostics_path, "allocation",
                std::format("stage={} pad={} {}", context->stage,
                            GST_PAD_NAME(pad), summary));
        }
    }

    if ((probe_type & GST_PAD_PROBE_TYPE_BUFFER) != 0 &&
        !context->buffer_reported.exchange(true, std::memory_order_relaxed)) {
        GstBuffer* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
        GstCaps* caps = gst_pad_get_current_caps(pad);
        const auto observation = sr::fedora::observe_pipeline_memory(
            context->stage, caps, buffer);
        const auto summary = sr::fedora::format_pipeline_memory_observation(observation);
        g_message("pipeline-memory buffer pad=%s %s", GST_PAD_NAME(pad), summary.c_str());
        append_pipeline_memory_diagnostic(
            context->diagnostics_path, "buffer",
            std::format("pad={} {}", GST_PAD_NAME(pad), summary));
        if (caps) gst_caps_unref(caps);
    }
    return GST_PAD_PROBE_OK;
}

void destroy_pipeline_trace_probe(gpointer data) {
    delete static_cast<PipelineTraceProbe*>(data);
}

void attach_pipeline_trace_probe(GstElement* pipeline, const char* element_name,
                                 const char* pad_name, std::string stage,
                                 const std::string& diagnostics_path) {
    GstElement* element = gst_bin_get_by_name(GST_BIN(pipeline), element_name);
    if (!element) return;
    GstPad* pad = gst_element_get_static_pad(element, pad_name);
    gst_object_unref(element);
    if (!pad) return;

    const auto probe_types = static_cast<GstPadProbeType>(
        GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
        GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM | GST_PAD_PROBE_TYPE_QUERY_UPSTREAM);
    auto* context = new PipelineTraceProbe(std::move(stage), diagnostics_path);
    if (gst_pad_add_probe(pad, probe_types, trace_pipeline_pad,
                          context, destroy_pipeline_trace_probe) == 0) {
        delete context;
    }
    gst_object_unref(pad);
}

void attach_pipeline_memory_trace(GstElement* pipeline, const std::string& diagnostics_path) {
    attach_pipeline_trace_probe(pipeline, "screen_capture_source", "src", "pipewire-source", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "video_vpp", "sink", "vpp-input", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "video_vpp", "src", "vpp-output", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "screen_vpp", "sink", "camera-screen-vpp-input", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "screen_vpp", "src", "camera-screen-vpp-output", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "camera_vpp", "sink", "camera-vpp-input", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "camera_vpp", "src", "camera-vpp-output", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "camera_compositor", "src", "camera-compositor-output", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "video_encoder", "sink", "encoder-input", diagnostics_path);
    attach_pipeline_trace_probe(pipeline, "video_encoder", "src", "encoder-output", diagnostics_path);
}

class RecorderWindow {
public:
    explicit RecorderWindow(AdwApplication* application)
        : portal_(xdp_portal_new()), settings_(load_settings()) {
        // AdwApplicationWindow intentionally owns its title bar. A GTK
        // application window is required here because this app supplies a
        // draggable header with explicit window controls.
        window_ = GTK_WINDOW(gtk_application_window_new(GTK_APPLICATION(application)));
        gtk_window_set_title(window_, "Fedora Screen Recorder");
        gtk_window_set_default_size(window_, 560, 620);
        g_signal_connect(window_, "close-request", G_CALLBACK(on_close), this);
        build_ui();
    }

    ~RecorderWindow() {
        if (recording_commit_poll_timer_) {
            g_source_remove(recording_commit_poll_timer_);
            recording_commit_poll_timer_ = 0;
        }
        stop_device_monitor();
        stop_camera_preview();
        cleanup_pipeline();
        if (voice_backup_active_ && !voice_backup_partial_path_.empty()) {
            cleanup_voice_backup_pipeline();
            recording_commit_worker_.enqueue_session_finish(
                voice_backup_session_id_, voice_backup_partial_path_, false);
            voice_backup_active_ = false;
        } else {
            cleanup_voice_backup_pipeline();
        }
        recording_commit_worker_.stop();
#ifdef SR_HAVE_FFMPEG_STREAMING
        if (stream_reaper_timer_) {
            g_source_remove(stream_reaper_timer_);
            stream_reaper_timer_ = 0;
        }
        for (auto& publisher : retiring_publishers_) publisher->abort();
        retiring_publishers_.clear();
#endif
        if (session_) {
            xdp_session_close(session_);
            g_object_unref(session_);
        }
        g_clear_object(&settings_dialog_);
        g_clear_object(&portal_);
    }

    void present() {
        gtk_window_present(window_);
        open_configured_camera_preview();
        start_device_monitor();
        if (g_strcmp0(g_getenv("SCREEN_RECORDER_UI_SMOKE"), "preferences") == 0) {
            adw_dialog_present(ADW_DIALOG(settings_dialog_), GTK_WIDGET(window_));
        }
    }

    void start_device_monitor() {
        if (device_monitor_) return;
        device_monitor_ = gst_device_monitor_new();
        gst_device_monitor_add_filter(device_monitor_, "Video/Source", nullptr);
        gst_device_monitor_add_filter(device_monitor_, "Audio/Source", nullptr);
        GstBus* bus = gst_device_monitor_get_bus(device_monitor_);
        device_monitor_bus_watch_ = gst_bus_add_watch(
            bus, on_device_monitor_message, this);
        gst_object_unref(bus);
        if (!gst_device_monitor_start(device_monitor_)) {
            g_warning("GStreamer device monitor could not start; camera path scanning remains active");
            stop_device_monitor();
        }
    }

    void stop_device_monitor() {
        if (device_monitor_bus_watch_) {
            g_source_remove(device_monitor_bus_watch_);
            device_monitor_bus_watch_ = 0;
        }
        if (device_monitor_) {
            gst_device_monitor_stop(device_monitor_);
            g_clear_object(&device_monitor_);
        }
    }

    void refresh_camera_devices() {
        auto discovered = sr::fedora::discover_camera_device_paths();
        if (discovered == camera_devices_) return;

        const auto previous = selected_camera_device();
        camera_devices_ = std::move(discovered);
        auto* model = GTK_STRING_LIST(gtk_drop_down_get_model(camera_device_dropdown_));
        const auto old_count = g_list_model_get_n_items(G_LIST_MODEL(model));
        gtk_string_list_splice(model, 0, old_count, nullptr);
        for (const auto& device : camera_devices_)
            gtk_string_list_append(model, device.c_str());

        auto selected = std::find(camera_devices_.begin(), camera_devices_.end(), previous);
        if (selected == camera_devices_.end())
            selected = std::find(camera_devices_.begin(), camera_devices_.end(), settings_.camera_device);
        const bool have_camera = !camera_devices_.empty();
        if (have_camera && selected == camera_devices_.end()) selected = camera_devices_.begin();
        gtk_drop_down_set_selected(camera_device_dropdown_,
            have_camera ? static_cast<guint>(selected - camera_devices_.begin())
                        : GTK_INVALID_LIST_POSITION);

        const bool available_for_settings = !recording_ && have_camera;
        gtk_widget_set_sensitive(GTK_WIDGET(camera_switch_), available_for_settings);
        gtk_widget_set_sensitive(GTK_WIDGET(camera_device_dropdown_), available_for_settings);
        gtk_widget_set_sensitive(GTK_WIDGET(camera_preview_switch_), available_for_settings);
        gtk_widget_set_sensitive(GTK_WIDGET(camera_horizontal_flip_switch_), available_for_settings);
        gtk_widget_set_sensitive(GTK_WIDGET(preview_camera_button_), available_for_settings);

        if (!have_camera || previous != selected_camera_device()) stop_camera_preview();
        if (!recording_ && have_camera) open_configured_camera_preview();
        if (!have_camera)
            set_status("No camera is currently available. Screen and audio recording remain available.");
    }

    static gboolean on_device_monitor_message(GstBus*, GstMessage* message, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        switch (GST_MESSAGE_TYPE(message)) {
        case GST_MESSAGE_DEVICE_MONITOR_STARTED: {
            gboolean success = FALSE;
            gst_message_parse_device_monitor_started(message, &success);
            if (!success) g_warning("GStreamer device providers did not all start");
            break;
        }
        case GST_MESSAGE_DEVICE_ADDED:
        case GST_MESSAGE_DEVICE_REMOVED: {
            GstDevice* device = nullptr;
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_DEVICE_ADDED)
                gst_message_parse_device_added(message, &device);
            else
                gst_message_parse_device_removed(message, &device);
            gchar* device_class = device ? gst_device_get_device_class(device) : nullptr;
            if (!device_class || g_str_has_prefix(device_class, "Video/Source"))
                self->refresh_camera_devices();
            else if (g_str_has_prefix(device_class, "Audio/Source"))
                self->set_status("Audio devices changed. The current recording keeps its active PipeWire source; the next recording uses the current default.");
            g_free(device_class);
            if (device) gst_object_unref(device);
            break;
        }
        default:
            break;
        }
        return G_SOURCE_CONTINUE;
    }

private:
    GtkWindow* window_{};
    XdpPortal* portal_{};
    XdpSession* session_{};
    GstElement* pipeline_{};
    GstElement* voice_backup_pipeline_{};
    GstElement* camera_preview_pipeline_{};
    GstDeviceMonitor* device_monitor_{};
    GtkWindow* camera_preview_window_{};
    guint bus_watch_{};
    guint voice_backup_bus_watch_{};
    guint camera_preview_bus_watch_{};
    int camera_preview_route_{-1};
    guint device_monitor_bus_watch_{};
    guint timer_{};
    guint disk_check_{};
    guint power_check_{};
    guint finalization_timeout_{};
    guint voice_backup_finalize_timeout_{};
    guint voice_backup_timer_{};
    guint recording_commit_poll_timer_{};
#ifdef SR_HAVE_FFMPEG_STREAMING
    guint stream_reaper_timer_{};
#endif
    int remote_fd_{-1};
    std::string partial_path_;
    std::string pending_rtmp_url_;
#ifdef SR_HAVE_FFMPEG_STREAMING
    std::unique_ptr<sr::fedora::GstRtmpPublisher> stream_publisher_;
    std::vector<std::unique_ptr<sr::fedora::GstRtmpPublisher>> retiring_publishers_;
#endif
    sr::fedora::RecordingClock recording_clock_;
    sr::fedora::RecordingClock voice_backup_clock_;
    sr::fedora::RecordingCommitWorker recording_commit_worker_;
    std::array<std::shared_ptr<sr::fedora::AudioContinuityTracker>, 6>
        audio_continuity_trackers_{};
    std::array<std::shared_ptr<sr::fedora::AudioContinuityTracker>, 6>
        voice_backup_audio_trackers_{};
    std::uint64_t recording_commit_session_id_{};
    std::uint64_t voice_backup_session_id_{};
    std::string voice_backup_partial_path_;
    bool storage_finalize_pending_{};
    bool voice_backup_active_{};
    bool voice_backup_stop_requested_{};
    bool voice_backup_commit_pending_{};
    std::string pending_recording_failure_message_;
    bool recording_{};
    bool stopping_{};
    bool muted_{};
    // True when the visible preview is a branch of pipeline_ rather than its
    // own V4L2 pipeline. Closing that window must not stop the recording.
    bool camera_preview_from_recording_{};
    bool restore_token_attempted_{};
    bool remember_capture_source_for_session_{};
    bool recovery_prompt_open_{};
    bool pipewire_dmabuf_probe_enabled_{};
    bool active_pipewire_dmabuf_probe_{};
    bool pipewire_dmabuf_probe_fell_back_{};
    std::string pipewire_dmabuf_probe_fallback_reason_;
    std::string pipewire_dmabuf_probe_fallback_detail_;
    bool va_camera_compositor_enabled_{};
    bool active_va_camera_compositor_{};
    bool va_camera_compositor_fell_back_{};
    AppSettings settings_;
    RecordingProfile active_profile_{848, 480, 30, 4000, false, false, true};
    std::optional<EncoderChoice> active_encoder_;
    std::size_t active_candidate_index_{};
    std::size_t active_candidate_count_{};
    bool active_system_audio_{};
    bool active_microphone_{};
    bool active_camera_{};
    bool audio_only_recording_{};
#ifdef SR_HAVE_FFMPEG_STREAMING
    bool stream_failure_reported_{};
    std::atomic_uint64_t rtmp_video_sink_dropped_seen_{};
    std::atomic_uint64_t rtmp_audio_sink_dropped_seen_{};
#endif
    std::atomic_uint64_t captured_frames_{};
    std::atomic_uint64_t encoded_frames_{};
    std::atomic_uint64_t audio_buffers_{};
    std::atomic_uint keyframe_request_count_{};
    std::atomic_uint64_t qos_drops_{};

    GtkButton* record_button_{};
    GtkButton* pause_button_{};
    GtkButton* stop_button_{};
    GtkButton* mute_button_{};
    GtkLabel* status_label_{};
    GtkLabel* time_label_{};
    GtkSwitch* audio_switch_{};
    GtkSwitch* microphone_switch_{};
    GtkSwitch* original_microphone_switch_{};
    GtkSwitch* independent_voice_backup_switch_{};
    GtkEntry* rtmp_url_entry_{};
    GtkSwitch* high_quality_switch_{};
    GtkSwitch* battery_saver_switch_{};
    GtkSwitch* hevc_local_switch_{};
    GtkSwitch* hevc_quality_based_switch_{};
    GtkSwitch* camera_switch_{};
    GtkSwitch* camera_preview_switch_{};
    GtkSwitch* camera_horizontal_flip_switch_{};
    GtkSwitch* remember_capture_source_switch_{};
    GtkDropDown* camera_device_dropdown_{};
    GtkDropDown* fps_dropdown_{};
    GtkDropDown* recording_mode_dropdown_{};
    GtkLabel* profile_label_{};
    GtkLabel* output_label_{};
    GtkLabel* telemetry_label_{};
    GtkButton* recovery_button_{};
    GtkButton* preferences_button_{};
    GtkButton* preview_camera_button_{};
    GtkButton* choose_folder_button_{};
    GtkButton* forget_capture_source_button_{};
    GtkButton* maximize_window_button_{};
    GtkButton* camera_preview_maximize_button_{};
    AdwPreferencesDialog* settings_dialog_{};
    AdwActionRow* settings_output_row_{};
    std::vector<std::filesystem::path> orphaned_recordings_;
    std::vector<std::string> camera_devices_;

    static void append(GtkBox* box, GtkWidget* child) { gtk_box_append(box, child); }

    static AdwActionRow* make_action_row(const char* title, const char* subtitle) {
        auto* row = ADW_ACTION_ROW(adw_action_row_new());
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
        adw_action_row_set_subtitle(row, subtitle);
        adw_action_row_set_subtitle_lines(row, 2);
        return row;
    }

    static AdwPreferencesGroup* make_preferences_group(const char* title, const char* description = nullptr) {
        auto* group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
        adw_preferences_group_set_title(group, title);
        if (description) adw_preferences_group_set_description(group, description);
        return group;
    }

    GtkSwitch* add_switch_row(AdwPreferencesGroup* group, const char* title, const char* subtitle, bool active) {
        auto* row = make_action_row(title, subtitle);
        auto* toggle = GTK_SWITCH(gtk_switch_new());
        gtk_switch_set_active(toggle, active);
        gtk_widget_set_valign(GTK_WIDGET(toggle), GTK_ALIGN_CENTER);
        adw_action_row_add_suffix(row, GTK_WIDGET(toggle));
        adw_action_row_set_activatable_widget(row, GTK_WIDGET(toggle));
        adw_preferences_group_add(group, GTK_WIDGET(row));
        return toggle;
    }

    void build_ui() {
        auto* header = GTK_HEADER_BAR(gtk_header_bar_new());
        gtk_header_bar_set_show_title_buttons(header, FALSE);
        auto* header_title = adw_window_title_new("Fedora Screen Recorder", "Power-aware PipeWire capture");
        gtk_header_bar_set_title_widget(header, header_title);

        auto* minimize = gtk_button_new_from_icon_name("window-minimize-symbolic");
        gtk_widget_set_tooltip_text(minimize, "Minimize");
        g_signal_connect(minimize, "clicked", G_CALLBACK(on_minimize_window), this);
        gtk_header_bar_pack_end(header, minimize);

        maximize_window_button_ = GTK_BUTTON(gtk_button_new_from_icon_name("window-maximize-symbolic"));
        gtk_widget_set_tooltip_text(GTK_WIDGET(maximize_window_button_), "Maximize");
        g_signal_connect(maximize_window_button_, "clicked", G_CALLBACK(on_toggle_maximize_window), this);
        gtk_header_bar_pack_end(header, GTK_WIDGET(maximize_window_button_));

        auto* close = gtk_button_new_from_icon_name("window-close-symbolic");
        gtk_widget_set_tooltip_text(close, "Close");
        g_signal_connect(close, "clicked", G_CALLBACK(on_close_window_button), this);
        gtk_header_bar_pack_end(header, close);
        gtk_window_set_titlebar(window_, GTK_WIDGET(header));
        g_signal_connect(window_, "notify::maximized", G_CALLBACK(on_window_maximized_changed), this);

        auto* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
        gtk_widget_set_margin_start(content, 24);
        gtk_widget_set_margin_end(content, 24);
        gtk_widget_set_margin_top(content, 24);
        gtk_widget_set_margin_bottom(content, 24);

        auto* title = gtk_label_new("Screen Recorder");
        gtk_widget_add_css_class(title, "title-1");
        gtk_label_set_xalign(GTK_LABEL(title), 0.0F);
        append(GTK_BOX(content), title);

        auto* detail = gtk_label_new("A compact dashboard for secure Wayland recording.");
        gtk_label_set_wrap(GTK_LABEL(detail), TRUE);
        gtk_label_set_xalign(GTK_LABEL(detail), 0.0F);
        gtk_widget_add_css_class(detail, "dim-label");
        append(GTK_BOX(content), detail);

        auto* duration_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        auto* duration = gtk_label_new("Duration");
        gtk_widget_set_hexpand(duration, TRUE);
        gtk_label_set_xalign(GTK_LABEL(duration), 0.0F);
        time_label_ = GTK_LABEL(gtk_label_new("00:00:00"));
        gtk_widget_add_css_class(GTK_WIDGET(time_label_), "title-3");
        append(GTK_BOX(duration_row), duration);
        append(GTK_BOX(duration_row), GTK_WIDGET(time_label_));
        append(GTK_BOX(content), duration_row);

        auto* output_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        auto* output_title = gtk_label_new("Recording folder");
        gtk_label_set_xalign(GTK_LABEL(output_title), 0.0F);
        output_label_ = GTK_LABEL(gtk_label_new(output_directory().c_str()));
        gtk_label_set_xalign(output_label_, 0.0F);
        gtk_label_set_ellipsize(output_label_, PANGO_ELLIPSIZE_MIDDLE);
        gtk_widget_add_css_class(GTK_WIDGET(output_label_), "dim-label");
        append(GTK_BOX(output_box), output_title);
        append(GTK_BOX(output_box), GTK_WIDGET(output_label_));
        append(GTK_BOX(content), output_box);

        profile_label_ = GTK_LABEL(gtk_label_new(""));
        gtk_label_set_xalign(profile_label_, 0.0F);
        gtk_widget_add_css_class(GTK_WIDGET(profile_label_), "dim-label");
        append(GTK_BOX(content), GTK_WIDGET(profile_label_));

        telemetry_label_ = GTK_LABEL(gtk_label_new("Captured: 0  Encoded: 0  Audio: 0  QoS drops: 0"));
        gtk_label_set_xalign(telemetry_label_, 0.0F);
        gtk_widget_add_css_class(GTK_WIDGET(telemetry_label_), "dim-label");
        append(GTK_BOX(content), GTK_WIDGET(telemetry_label_));

        status_label_ = GTK_LABEL(gtk_label_new("Ready — secure portal capture, MP4 finalization, and diagnostics enabled"));
        gtk_label_set_xalign(status_label_, 0.0F);
        gtk_label_set_wrap(status_label_, TRUE);
        gtk_widget_add_css_class(GTK_WIDGET(status_label_), "dim-label");
        append(GTK_BOX(content), GTK_WIDGET(status_label_));

        recovery_button_ = GTK_BUTTON(gtk_button_new_with_label("Review unfinished recordings"));
        gtk_widget_set_halign(GTK_WIDGET(recovery_button_), GTK_ALIGN_START);
        g_signal_connect(recovery_button_, "clicked", G_CALLBACK(on_review_orphans), this);
        append(GTK_BOX(content), GTK_WIDGET(recovery_button_));

        auto* controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
        record_button_ = GTK_BUTTON(gtk_button_new_with_label("Record"));
        gtk_widget_add_css_class(GTK_WIDGET(record_button_), "suggested-action");
        pause_button_ = GTK_BUTTON(gtk_button_new_with_label("Pause"));
        mute_button_ = GTK_BUTTON(gtk_button_new_with_label("Mute"));
        stop_button_ = GTK_BUTTON(gtk_button_new_with_label("Stop"));
        gtk_widget_add_css_class(GTK_WIDGET(stop_button_), "destructive-action");
        gtk_widget_set_sensitive(GTK_WIDGET(pause_button_), FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(mute_button_), FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(stop_button_), FALSE);
        g_signal_connect(record_button_, "clicked", G_CALLBACK(on_record), this);
        g_signal_connect(pause_button_, "clicked", G_CALLBACK(on_pause), this);
        g_signal_connect(mute_button_, "clicked", G_CALLBACK(on_mute), this);
        g_signal_connect(stop_button_, "clicked", G_CALLBACK(on_stop), this);
        append(GTK_BOX(controls), GTK_WIDGET(record_button_));
        append(GTK_BOX(controls), GTK_WIDGET(pause_button_));
        append(GTK_BOX(controls), GTK_WIDGET(mute_button_));
        append(GTK_BOX(controls), GTK_WIDGET(stop_button_));
        append(GTK_BOX(content), controls);

        preferences_button_ = GTK_BUTTON(gtk_button_new_with_label("Recording settings"));
        gtk_widget_set_halign(GTK_WIDGET(preferences_button_), GTK_ALIGN_CENTER);
        g_signal_connect(preferences_button_, "clicked", G_CALLBACK(on_open_preferences), this);
        append(GTK_BOX(content), GTK_WIDGET(preferences_button_));
        gtk_window_set_child(window_, content);

        build_preferences_dialog();
        refresh_profile_label();
        report_orphaned_recordings();
    }

    void build_preferences_dialog() {
        // Keep the dialog and its settings widgets alive while it is closed
        // during a recording. Portal callbacks update the Forget button and
        // may finish after the dialog has been dismissed.
        settings_dialog_ = ADW_PREFERENCES_DIALOG(
            g_object_ref_sink(adw_preferences_dialog_new()));
        adw_dialog_set_title(ADW_DIALOG(settings_dialog_), "Recording settings");
        adw_dialog_set_content_width(ADW_DIALOG(settings_dialog_), 620);
        adw_dialog_set_content_height(ADW_DIALOG(settings_dialog_), 620);
        adw_preferences_dialog_set_search_enabled(settings_dialog_, FALSE);

        auto* screen_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
        adw_preferences_page_set_title(screen_page, "Screen capture");
        adw_preferences_page_set_icon_name(screen_page, "video-display-symbolic");
        auto* screen_group = make_preferences_group(
            "GNOME screen permission", "The portal controls which screen or window this app can capture.");
        remember_capture_source_switch_ = add_switch_row(
            screen_group, "Remember screen/window selection",
            "Let GNOME restore this approved source on later recordings. Revoke the permission in GNOME Settings.",
            settings_.remember_capture_source);
        auto* forget_row = make_action_row(
            "Saved source token", "Remove this app's token so GNOME asks for a source again next time.");
        forget_capture_source_button_ = GTK_BUTTON(gtk_button_new_with_label("Forget"));
        gtk_widget_set_sensitive(GTK_WIDGET(forget_capture_source_button_),
            sr::fedora::load_portal_restore_token(portal_restore_token_path()).has_value());
        adw_action_row_add_suffix(forget_row, GTK_WIDGET(forget_capture_source_button_));
        adw_action_row_set_activatable_widget(forget_row, GTK_WIDGET(forget_capture_source_button_));
        adw_preferences_group_add(screen_group, GTK_WIDGET(forget_row));
        adw_preferences_page_add(screen_page, screen_group);
        adw_preferences_dialog_add(settings_dialog_, screen_page);

        auto* recording_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
        adw_preferences_page_set_title(recording_page, "Recording");
        adw_preferences_page_set_icon_name(recording_page, "media-record-symbolic");
        auto* audio_group = make_preferences_group("Audio", "Audio-only mode records voice to a compact Opus/Matroska archive without starting screen capture or video processing.");
        auto* mode_row = make_action_row("Recording mode", "Voice archive bypasses the screen portal, camera, and video encoder.");
        const char* mode_options[] = {"Screen recording", "Voice archive (audio only)", nullptr};
        recording_mode_dropdown_ = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(mode_options));
        gtk_drop_down_set_selected(recording_mode_dropdown_, settings_.audio_only_mode ? 1U : 0U);
        adw_action_row_add_suffix(mode_row, GTK_WIDGET(recording_mode_dropdown_));
        adw_action_row_set_activatable_widget(mode_row, GTK_WIDGET(recording_mode_dropdown_));
        adw_preferences_group_add(audio_group, GTK_WIDGET(mode_row));
        audio_switch_ = add_switch_row(audio_group, "System audio", "Include current desktop output.", settings_.system_audio);
        microphone_switch_ = add_switch_row(audio_group, "Microphone", "Include the default microphone input.", settings_.microphone);
        original_microphone_switch_ = add_switch_row(
            audio_group, "Keep original microphone track",
            "In Voice Archive mode, save unprocessed microphone audio as a separate Opus track.",
            settings_.preserve_original_microphone);
        gtk_widget_set_sensitive(GTK_WIDGET(original_microphone_switch_),
                                 settings_.audio_only_mode && settings_.microphone);
        independent_voice_backup_switch_ = add_switch_row(
            audio_group, "Separate microphone backup",
            "During screen recording, keep a separate segmented Opus microphone archive if video or network recording fails.",
            settings_.independent_voice_backup);
        gtk_widget_set_sensitive(GTK_WIDGET(independent_voice_backup_switch_),
                                 !settings_.audio_only_mode && settings_.microphone);
        auto* stream_row = make_action_row(
            "YouTube RTMPS URL", "Optional experimental cloud output. Paste the complete RTMPS URL and stream key; it stays in memory only.");
        rtmp_url_entry_ = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_placeholder_text(rtmp_url_entry_, "rtmps://… (leave blank for local recording)");
        gtk_entry_set_visibility(rtmp_url_entry_, FALSE);
        gtk_entry_set_input_purpose(rtmp_url_entry_, GTK_INPUT_PURPOSE_PASSWORD);
        gtk_widget_set_hexpand(GTK_WIDGET(rtmp_url_entry_), TRUE);
        adw_action_row_add_suffix(stream_row, GTK_WIDGET(rtmp_url_entry_));
        adw_preferences_group_add(audio_group, GTK_WIDGET(stream_row));
        adw_preferences_page_add(recording_page, audio_group);
        adw_preferences_dialog_add(settings_dialog_, recording_page);

        auto* video_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
        adw_preferences_page_set_title(video_page, "Video & Power");
        adw_preferences_page_set_icon_name(video_page, "video-display-symbolic");
        auto* profile_group = make_preferences_group("Recording profile", "Hardware-first profiles preserve battery life by default.");
        high_quality_switch_ = add_switch_row(profile_group, "High quality mode", "1080p profile; remains opt-in on battery.", settings_.high_quality);
        battery_saver_switch_ = add_switch_row(profile_group, "Battery Saver", "640×360, 15 FPS, 1 Mbps. High Quality takes precedence.", settings_.battery_saver);
        hevc_local_switch_ = add_switch_row(profile_group, "Prefer H.265 (HEVC)",
            "Use Intel hardware H.265 for local and Enhanced RTMP output; fall back to H.264 for compatibility.",
            settings_.hevc_local);
        gtk_widget_set_sensitive(GTK_WIDGET(hevc_local_switch_), has_element("vah265lpenc"));
        hevc_quality_based_switch_ = add_switch_row(profile_group,
            "Quality-based local HEVC",
            "Use Intel VA QVBR at QP 20 for local files; streaming and compatibility paths keep CBR.",
            settings_.hevc_quality_based);
        gtk_widget_set_sensitive(GTK_WIDGET(hevc_quality_based_switch_),
                                 settings_.hevc_local && has_element("vah265lpenc"));
        auto* fps_row = make_action_row("Frame rate", "30 FPS is recommended for battery life; 60 FPS prioritizes motion.");
        const char* fps_options[] = {"30 FPS", "60 FPS", nullptr};
        fps_dropdown_ = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(fps_options));
        gtk_drop_down_set_selected(fps_dropdown_, settings_.fps == 60 ? 1 : 0);
        adw_action_row_add_suffix(fps_row, GTK_WIDGET(fps_dropdown_));
        adw_action_row_set_activatable_widget(fps_row, GTK_WIDGET(fps_dropdown_));
        adw_preferences_group_add(profile_group, GTK_WIDGET(fps_row));
        adw_preferences_page_add(video_page, profile_group);
        adw_preferences_dialog_add(settings_dialog_, video_page);

        auto* camera_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
        adw_preferences_page_set_title(camera_page, "Camera");
        adw_preferences_page_set_icon_name(camera_page, "camera-video-symbolic");
        auto* camera_group = make_preferences_group("Camera", "Preview and recorded picture-in-picture are controlled independently.");
        camera_switch_ = add_switch_row(camera_group, "Camera overlay", "Low-rate picture-in-picture recorded into the MP4.", settings_.camera);
        camera_devices_ = sr::fedora::discover_camera_device_paths();
        auto* camera_device_row = make_action_row("Camera device", "Choose the V4L2 camera used for preview and picture-in-picture.");
        auto* camera_device_model = gtk_string_list_new(nullptr);
        for (const auto& device : camera_devices_) gtk_string_list_append(camera_device_model, device.c_str());
        camera_device_dropdown_ = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(camera_device_model), nullptr));
        g_object_unref(camera_device_model);
        if (!camera_devices_.empty()) {
            const auto saved = std::find(camera_devices_.begin(), camera_devices_.end(), settings_.camera_device);
            gtk_drop_down_set_selected(camera_device_dropdown_, static_cast<guint>(saved == camera_devices_.end() ? 0 : saved - camera_devices_.begin()));
        }
        adw_action_row_add_suffix(camera_device_row, GTK_WIDGET(camera_device_dropdown_));
        adw_action_row_set_activatable_widget(camera_device_row, GTK_WIDGET(camera_device_dropdown_));
        adw_preferences_group_add(camera_group, GTK_WIDGET(camera_device_row));
        camera_preview_switch_ = add_switch_row(camera_group, "Live camera preview", "Opens by default and stays visible while recording.", settings_.camera_preview);
        camera_horizontal_flip_switch_ = add_switch_row(
            camera_group, "Show right hand on right", "Flip the camera left-to-right in preview and recorded PiP.",
            settings_.camera_horizontal_flip);
        auto* preview_row = make_action_row("Open live preview", "Show the selected camera now.");
        preview_camera_button_ = GTK_BUTTON(gtk_button_new_with_label("Open"));
        adw_action_row_add_suffix(preview_row, GTK_WIDGET(preview_camera_button_));
        adw_action_row_set_activatable_widget(preview_row, GTK_WIDGET(preview_camera_button_));
        adw_preferences_group_add(camera_group, GTK_WIDGET(preview_row));
        if (camera_devices_.empty()) {
            gtk_widget_set_sensitive(GTK_WIDGET(camera_switch_), FALSE);
            gtk_widget_set_sensitive(GTK_WIDGET(camera_device_dropdown_), FALSE);
            gtk_widget_set_sensitive(GTK_WIDGET(camera_preview_switch_), FALSE);
            gtk_widget_set_sensitive(GTK_WIDGET(camera_horizontal_flip_switch_), FALSE);
            gtk_widget_set_sensitive(GTK_WIDGET(preview_camera_button_), FALSE);
        }
        adw_preferences_page_add(camera_page, camera_group);
        adw_preferences_dialog_add(settings_dialog_, camera_page);

        auto* storage_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
        adw_preferences_page_set_title(storage_page, "Storage");
        adw_preferences_page_set_icon_name(storage_page, "folder-symbolic");
        auto* storage_group = make_preferences_group("Recording folder", "Completed recordings and diagnostics are stored here.");
        settings_output_row_ = make_action_row("Location", output_directory().c_str());
        adw_action_row_set_subtitle_selectable(settings_output_row_, TRUE);
        choose_folder_button_ = GTK_BUTTON(gtk_button_new_with_label("Choose…"));
        adw_action_row_add_suffix(settings_output_row_, GTK_WIDGET(choose_folder_button_));
        adw_action_row_set_activatable_widget(settings_output_row_, GTK_WIDGET(choose_folder_button_));
        adw_preferences_group_add(storage_group, GTK_WIDGET(settings_output_row_));
        adw_preferences_page_add(storage_page, storage_group);
        adw_preferences_dialog_add(settings_dialog_, storage_page);

        g_signal_connect(audio_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(microphone_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(original_microphone_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(recording_mode_dropdown_, "notify::selected", G_CALLBACK(on_recording_mode_changed), this);
        g_signal_connect(high_quality_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(battery_saver_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(hevc_local_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(hevc_quality_based_switch_, "notify::active",
                         G_CALLBACK(on_settings_changed), this);
        g_signal_connect(camera_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(remember_capture_source_switch_, "notify::active", G_CALLBACK(on_settings_changed), this);
        g_signal_connect(camera_preview_switch_, "notify::active", G_CALLBACK(on_camera_preview_changed), this);
        g_signal_connect(camera_horizontal_flip_switch_, "notify::active", G_CALLBACK(on_camera_flip_changed), this);
        g_signal_connect(camera_device_dropdown_, "notify::selected", G_CALLBACK(on_camera_device_changed), this);
        g_signal_connect(fps_dropdown_, "notify::selected", G_CALLBACK(on_fps_changed), this);
        g_signal_connect(preview_camera_button_, "clicked", G_CALLBACK(on_preview_camera), this);
        g_signal_connect(choose_folder_button_, "clicked", G_CALLBACK(on_choose_folder), this);
        g_signal_connect(forget_capture_source_button_, "clicked", G_CALLBACK(on_forget_capture_source), this);
    }

    static void on_forget_capture_source(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        sr::fedora::clear_portal_restore_token(portal_restore_token_path());
        gtk_widget_set_sensitive(GTK_WIDGET(self->forget_capture_source_button_), FALSE);
        self->set_status("Saved screen/window token removed. GNOME may still show its permission in Privacy settings.");
    }

    void set_status(const std::string& text) { gtk_label_set_text(status_label_, text.c_str()); }

    void report_orphaned_recordings() {
        std::error_code error;
        orphaned_recordings_.clear();
        for (const auto& entry : std::filesystem::directory_iterator(output_directory(), error)) {
            if (sr::fedora::inspect_orphan_partial(entry.path()) ==
                    sr::fedora::OrphanInspection::UnfinishedFile &&
                (!sr::fedora::is_segmented_partial(entry.path()) ||
                 sr::fedora::is_first_partial_segment(entry.path()))) {
                orphaned_recordings_.push_back(entry.path());
            }
        }
        gtk_widget_set_visible(GTK_WIDGET(recovery_button_), !orphaned_recordings_.empty());
        if (!orphaned_recordings_.empty()) {
            const auto count = orphaned_recordings_.size();
            set_status(std::format(
                "Found {} unfinished recording{}; an interrupted file may be unplayable. Review before deleting.",
                count, count == 1 ? "" : "s"));
        }
    }

    static void present_recovery_alert(RecorderWindow* self, const char* heading,
                                       const std::string& body, bool confirm_delete) {
        auto* dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(heading, body.c_str()));
        if (confirm_delete) {
            adw_alert_dialog_add_responses(dialog,
                "cancel", "Keep files", "delete", "Delete files", nullptr);
            adw_alert_dialog_set_response_appearance(dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
            adw_alert_dialog_set_default_response(dialog, "cancel");
            adw_alert_dialog_set_close_response(dialog, "cancel");
        } else {
            adw_alert_dialog_add_responses(dialog,
                "keep", "Keep files", "delete", "Delete…", nullptr);
            adw_alert_dialog_set_response_appearance(dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
            adw_alert_dialog_set_default_response(dialog, "keep");
            adw_alert_dialog_set_close_response(dialog, "keep");
        }

        if (auto* application = gtk_window_get_application(self->window_)) {
            g_application_hold(G_APPLICATION(application));
        }
        adw_alert_dialog_choose(dialog, GTK_WIDGET(self->window_), nullptr,
            confirm_delete ? on_delete_confirmation_response : on_orphan_review_response, self);
        g_object_unref(dialog);
    }

    static void on_review_orphans(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (self->recovery_prompt_open_ || self->orphaned_recordings_.empty()) return;
        self->recovery_prompt_open_ = true;
        const auto count = self->orphaned_recordings_.size();
        self->present_recovery_alert(
            self, "Unfinished recordings",
            std::format(
                "{} interrupted recording{} will be kept unchanged unless you confirm deletion. "
                "An interrupted file may be unplayable; renaming it does not repair missing metadata.",
                count, count == 1 ? "" : "s"), false);
    }

    static void on_orphan_review_response(GObject* source, GAsyncResult* result, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        const char* response = adw_alert_dialog_choose_finish(
            ADW_ALERT_DIALOG(source), result);
        if (g_strcmp0(response, "delete") == 0 && !self->orphaned_recordings_.empty()) {
            const auto count = self->orphaned_recordings_.size();
            self->present_recovery_alert(
                self, "Delete unfinished recordings?",
                std::format(
                    "Delete {} unfinished recording{} and the associated diagnostics files? "
                    "This cannot be undone. Finalized recordings will not be touched.",
                    count, count == 1 ? "" : "s"), true);
        } else {
            self->recovery_prompt_open_ = false;
            self->set_status(std::format("Kept {} unfinished recording{} unchanged.",
                self->orphaned_recordings_.size(),
                self->orphaned_recordings_.size() == 1 ? "" : "s"));
        }
        if (auto* application = gtk_window_get_application(self->window_)) {
            g_application_release(G_APPLICATION(application));
        }
    }

    static void on_delete_confirmation_response(GObject* source, GAsyncResult* result, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        const char* response = adw_alert_dialog_choose_finish(
            ADW_ALERT_DIALOG(source), result);
        unsigned deleted = 0;
        unsigned kept = 0;
        if (g_strcmp0(response, "delete") == 0) {
            for (const auto& partial : self->orphaned_recordings_) {
                if (sr::fedora::delete_orphan_partial(partial, true) ==
                    sr::fedora::DeleteOrphanResult::Deleted) {
                    ++deleted;
                } else {
                    ++kept;
                }
            }
        } else {
            kept = static_cast<unsigned>(self->orphaned_recordings_.size());
        }
        self->recovery_prompt_open_ = false;
        self->report_orphaned_recordings();
        if (deleted > 0 || kept > 0) {
            self->set_status(std::format(
                "Deleted {} confirmed unfinished recording{}; {} kept or skipped. No partial was renamed.",
                deleted, deleted == 1 ? "" : "s", kept));
        }
        if (auto* application = gtk_window_get_application(self->window_)) {
            g_application_release(G_APPLICATION(application));
        }
    }

    void set_controls(bool is_recording) {
        const bool available = !is_recording && !storage_finalize_pending_;
        gtk_widget_set_sensitive(GTK_WIDGET(record_button_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(pause_button_), is_recording);
        gtk_widget_set_sensitive(GTK_WIDGET(stop_button_), is_recording);
        gtk_widget_set_sensitive(GTK_WIDGET(preferences_button_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(mute_button_), is_recording &&
            (gtk_switch_get_active(audio_switch_) || gtk_switch_get_active(microphone_switch_)));
        gtk_widget_set_sensitive(GTK_WIDGET(audio_switch_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(microphone_switch_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(recording_mode_dropdown_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(high_quality_switch_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(battery_saver_switch_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(hevc_local_switch_), available && has_element("vah265lpenc"));
        gtk_widget_set_sensitive(GTK_WIDGET(hevc_quality_based_switch_),
            available && settings_.hevc_local && has_element("vah265lpenc"));
        gtk_widget_set_sensitive(GTK_WIDGET(camera_switch_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(camera_device_dropdown_), available && !camera_devices_.empty());
        gtk_widget_set_sensitive(GTK_WIDGET(camera_preview_switch_), available && !camera_devices_.empty());
        gtk_widget_set_sensitive(GTK_WIDGET(camera_horizontal_flip_switch_), available && !camera_devices_.empty());
        gtk_widget_set_sensitive(GTK_WIDGET(preview_camera_button_), available && !camera_devices_.empty());
        gtk_widget_set_sensitive(GTK_WIDGET(choose_folder_button_), available);
        gtk_widget_set_sensitive(GTK_WIDGET(recovery_button_),
            available && !recovery_prompt_open_ && !orphaned_recordings_.empty());
        gtk_widget_set_sensitive(GTK_WIDGET(fps_dropdown_), available);
        if (available) open_configured_camera_preview();
    }

    std::string output_directory() const {
        return settings_.output_dir.empty() ? default_output_directory() : settings_.output_dir;
    }

    std::string selected_camera_device() const {
        const auto index = gtk_drop_down_get_selected(camera_device_dropdown_);
        return index < camera_devices_.size() ? camera_devices_[index] : "";
    }

    RecordingProfile profile() const {
        return selected_profile(gtk_switch_get_active(high_quality_switch_),
                                gtk_switch_get_active(battery_saver_switch_), settings_.fps);
    }

    void refresh_profile_label() {
        if (settings_.audio_only_mode) {
            gtk_label_set_text(profile_label_,
                "Voice archive · Opus 64 kbps · optional original mic track · 48 kHz · no video/GPU pipeline");
            return;
        }
        const auto active = profile();
        const int displayed_bitrate_kbps = settings_.hevc_local
            ? active.bitrate_kbps * 4 / 5 : active.bitrate_kbps;
        gtk_label_set_text(profile_label_, std::format(
            "{} · {}×{} · {} FPS · {} Mbps · {} · {}{}",
            active.high_quality ? "High quality" : active.battery_saver ? "Battery Saver" : "Efficiency",
            active.width, active.height, active.fps, displayed_bitrate_kbps / 1000,
            active.on_ac ? "AC power" : "Battery saver",
            settings_.hevc_local ? "H.265 primary" : "H.264 compatibility",
            settings_.hevc_local && settings_.hevc_quality_based ? " · QVBR local" : "").c_str());
    }

    void sync_settings() {
        settings_.system_audio = gtk_switch_get_active(audio_switch_);
        settings_.microphone = gtk_switch_get_active(microphone_switch_);
        settings_.preserve_original_microphone =
            gtk_switch_get_active(original_microphone_switch_);
        settings_.independent_voice_backup =
            gtk_switch_get_active(independent_voice_backup_switch_);
        settings_.audio_only_mode = gtk_drop_down_get_selected(recording_mode_dropdown_) == 1;
        gtk_widget_set_sensitive(GTK_WIDGET(original_microphone_switch_),
                                 settings_.audio_only_mode && settings_.microphone);
        gtk_widget_set_sensitive(GTK_WIDGET(independent_voice_backup_switch_),
                                 !settings_.audio_only_mode && settings_.microphone);
        settings_.high_quality = gtk_switch_get_active(high_quality_switch_);
        settings_.battery_saver = gtk_switch_get_active(battery_saver_switch_);
        settings_.hevc_local = gtk_switch_get_active(hevc_local_switch_);
        settings_.hevc_quality_based =
            gtk_switch_get_active(hevc_quality_based_switch_);
        gtk_widget_set_sensitive(GTK_WIDGET(hevc_quality_based_switch_),
                                 settings_.hevc_local && has_element("vah265lpenc"));
        settings_.camera = gtk_switch_get_active(camera_switch_);
        settings_.camera_preview = gtk_switch_get_active(camera_preview_switch_);
        settings_.camera_horizontal_flip = gtk_switch_get_active(camera_horizontal_flip_switch_);
        settings_.remember_capture_source = gtk_switch_get_active(remember_capture_source_switch_);
        settings_.camera_device = selected_camera_device();
        settings_.fps = gtk_drop_down_get_selected(fps_dropdown_) == 1 ? 60 : 30;
        if (!settings_.remember_capture_source) {
            sr::fedora::clear_portal_restore_token(portal_restore_token_path());
        }
        gtk_widget_set_sensitive(GTK_WIDGET(forget_capture_source_button_),
            sr::fedora::load_portal_restore_token(portal_restore_token_path()).has_value());
        save_settings(settings_);
    }

    static void on_settings_changed(GtkSwitch*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        self->refresh_profile_label();
    }

    static void on_fps_changed(GtkDropDown*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        self->refresh_profile_label();
    }

    static void on_recording_mode_changed(GtkDropDown*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        if (self->settings_.audio_only_mode) self->stop_camera_preview();
        else self->open_configured_camera_preview();
        self->refresh_profile_label();
    }

    static void on_camera_device_changed(GtkDropDown*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        self->stop_camera_preview();
        self->open_configured_camera_preview();
    }

    static void on_camera_preview_changed(GtkSwitch*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        if (gtk_switch_get_active(self->camera_preview_switch_)) self->open_configured_camera_preview();
        else self->stop_camera_preview();
    }

    static void on_camera_flip_changed(GtkSwitch*, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        self->stop_camera_preview();
        self->open_configured_camera_preview();
    }

    static void on_preview_camera(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        gtk_switch_set_active(self->camera_preview_switch_, TRUE);
        self->open_configured_camera_preview();
    }

    static void on_open_preferences(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->recording_) adw_dialog_present(ADW_DIALOG(self->settings_dialog_), GTK_WIDGET(self->window_));
    }

    void open_configured_camera_preview() {
        if (settings_.audio_only_mode) {
            stop_camera_preview();
            return;
        }
        if (!sr::fedora::should_run_camera_preview(settings_.camera_preview, recording_, !camera_devices_.empty())) return;
        if (!camera_preview_pipeline_) start_camera_preview();
    }

    void start_camera_preview(int route = 0) {
        stop_camera_preview();
        const auto device = selected_camera_device();
        if (device.empty() || !std::filesystem::exists(device)) {
            set_status("Select an available V4L2 camera before opening preview.");
            return;
        }
        if (!has_element("gtk4paintablesink")) {
            set_status("GStreamer GTK4 video sink is unavailable; install gstreamer1-plugin-gtk4.");
            return;
        }
        const auto preview = sr::fedora::camera_preview_for(profile());
        gchar* escaped_device = g_strescape(device.c_str(), nullptr);
        if (route == 0 && !has_element("vajpegdec")) route = 1;
        if (route < 2 && !has_element("vapostproc")) route = 2;
        const bool use_software = route >= 2;
        const auto description = use_software
            ? sr::fedora::build_software_camera_preview_graph(
                escaped_device, preview.width, preview.height, preview.fps,
                settings_.camera_horizontal_flip,
                sr::fedora::kCameraPreviewQueueBuffers)
            : sr::fedora::build_va_camera_preview_graph(
                escaped_device, route == 0, preview.width, preview.height, preview.fps,
                settings_.camera_horizontal_flip,
                sr::fedora::kCameraPreviewQueueBuffers);
        g_free(escaped_device);
        GError* error = nullptr;
        camera_preview_pipeline_ = gst_parse_launch(description.c_str(), &error);
        if (!camera_preview_pipeline_) {
            const std::string detail = error ? error->message : "unknown error";
            g_clear_error(&error);
            if (route < 2) {
                g_warning("Camera preview route %d did not parse; trying the next compatible route: %s",
                          route,
                          detail.c_str());
                start_camera_preview(route + 1);
                return;
            }
            set_status(std::format("Could not start camera preview: {}", detail));
            return;
        }
        camera_preview_route_ = route;
        GstBus* preview_bus = gst_element_get_bus(camera_preview_pipeline_);
        camera_preview_bus_watch_ = gst_bus_add_watch(preview_bus, on_camera_preview_bus_message, this);
        gst_object_unref(preview_bus);
        GstElement* sink = gst_bin_get_by_name(GST_BIN(camera_preview_pipeline_), "camera_preview_sink");
        const bool preview_opened = sink && open_camera_preview_window(sink, false);
        if (sink) gst_object_unref(sink);
        if (!preview_opened) {
            stop_camera_preview();
            if (route < 2) {
                start_camera_preview(route + 1);
                return;
            }
            set_status("GStreamer could not create the GTK4 camera preview.");
            return;
        }
        if (gst_element_set_state(camera_preview_pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            stop_camera_preview();
            if (route < 2) {
                start_camera_preview(route + 1);
                return;
            }
            set_status("Camera preview could not acquire the selected device.");
            return;
        }
        const char* backend = route == 0 ? "VA MJPEG/DMA-BUF GPU" :
            route == 1 ? "VA YUY2/DMA-BUF GPU" : "Compatibility";
        set_status(std::format("{} camera preview: {}×{} at {} FPS", backend,
            preview.width, preview.height, preview.fps));
    }

    bool open_camera_preview_window(GstElement* sink, bool from_recording) {
        GdkPaintable* paintable = nullptr;
        g_object_get(sink, "paintable", &paintable, nullptr);
        if (!paintable) return false;

        GtkWidget* widget = gtk_picture_new_for_paintable(paintable);
        g_object_unref(paintable);
        gtk_picture_set_can_shrink(GTK_PICTURE(widget), TRUE);
        // A floating preview should stay useful at any user-selected size.
        // Cover avoids the large letterbox bands produced by contain fitting.
        gtk_picture_set_content_fit(GTK_PICTURE(widget), GTK_CONTENT_FIT_COVER);
        camera_preview_window_ = GTK_WINDOW(gtk_window_new());
        camera_preview_from_recording_ = from_recording;
        gtk_window_set_title(camera_preview_window_, "Camera Preview");
        gtk_window_set_default_size(camera_preview_window_, sr::fedora::kCameraPreviewDefaultWindowWidth,
                                    sr::fedora::kCameraPreviewDefaultWindowHeight);
        gtk_window_set_resizable(camera_preview_window_, TRUE);
        gtk_window_set_modal(camera_preview_window_, FALSE);
        install_camera_preview_chrome();
        gtk_window_set_child(camera_preview_window_, widget);
        g_signal_connect(camera_preview_window_, "close-request", G_CALLBACK(on_preview_close), this);
        gtk_window_present(camera_preview_window_);
        return true;
    }

    void install_camera_preview_chrome() {
        auto* header = GTK_HEADER_BAR(gtk_header_bar_new());
        gtk_header_bar_set_show_title_buttons(header, FALSE);
        auto* title = adw_window_title_new("Camera Preview", "Movable and resizable live view");
        gtk_header_bar_set_title_widget(header, title);

        auto* minimize = gtk_button_new_from_icon_name("window-minimize-symbolic");
        gtk_widget_set_tooltip_text(minimize, "Minimize preview");
        g_signal_connect(minimize, "clicked", G_CALLBACK(on_minimize_preview_window), this);
        gtk_header_bar_pack_end(header, minimize);

        camera_preview_maximize_button_ = GTK_BUTTON(gtk_button_new_from_icon_name("window-maximize-symbolic"));
        gtk_widget_set_tooltip_text(GTK_WIDGET(camera_preview_maximize_button_), "Maximize preview");
        g_signal_connect(camera_preview_maximize_button_, "clicked", G_CALLBACK(on_toggle_maximize_preview_window), this);
        gtk_header_bar_pack_end(header, GTK_WIDGET(camera_preview_maximize_button_));

        auto* close = gtk_button_new_from_icon_name("window-close-symbolic");
        gtk_widget_set_tooltip_text(close, "Close preview");
        g_signal_connect(close, "clicked", G_CALLBACK(on_close_preview_window), this);
        gtk_header_bar_pack_end(header, close);
        gtk_window_set_titlebar(camera_preview_window_, GTK_WIDGET(header));
        g_signal_connect(camera_preview_window_, "notify::maximized", G_CALLBACK(on_preview_window_maximized_changed), this);
    }

    static gboolean on_preview_close(GtkWindow* preview_window, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (self->camera_preview_window_ != preview_window) return FALSE;
        self->camera_preview_window_ = nullptr;
        const bool from_recording = self->camera_preview_from_recording_;
        self->camera_preview_from_recording_ = false;
        if (from_recording) {
            // The preview is only one tee branch of the recording pipeline.
            // Let the window close without interrupting the MP4 capture.
            gtk_switch_set_active(self->camera_preview_switch_, FALSE);
            self->set_status("Live camera preview closed; recording continues.");
            return FALSE;
        }
        self->stop_camera_preview();
        gtk_switch_set_active(self->camera_preview_switch_, FALSE);
        self->set_status("Live camera preview closed.");
        return FALSE;
    }

    static gboolean on_camera_preview_bus_message(GstBus*, GstMessage* message, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (GST_MESSAGE_TYPE(message) != GST_MESSAGE_ERROR && GST_MESSAGE_TYPE(message) != GST_MESSAGE_EOS) {
            return G_SOURCE_CONTINUE;
        }
        self->camera_preview_bus_watch_ = 0;
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
            self->stop_camera_preview();
            gtk_switch_set_active(self->camera_preview_switch_, FALSE);
            self->set_status("Camera preview ended. Turn on Live camera preview to reopen it.");
            return G_SOURCE_REMOVE;
        }
        GError* error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &error, &debug);
        const auto* source = GST_OBJECT_NAME(GST_MESSAGE_SRC(message));
        const auto fault = sr::fedora::classify_recording_fault(source ? source : "unknown");
        const auto detail = std::string{error ? error->message : "unknown error"};
        g_clear_error(&error);
        g_free(debug);
        const int failed_route = self->camera_preview_route_;
        self->stop_camera_preview();
        if (failed_route >= 0 && failed_route < 2) {
            g_warning("Camera preview route %d failed at runtime; trying the next compatible route: %s",
                      failed_route,
                      detail.c_str());
            self->start_camera_preview(failed_route + 1);
            return G_SOURCE_REMOVE;
        }
        gtk_switch_set_active(self->camera_preview_switch_, FALSE);
        self->set_status(std::format("Camera preview stopped: {} ({})", fault.user_message, detail));
        return G_SOURCE_REMOVE;
    }

    static void on_minimize_window(GtkButton*, gpointer data) {
        gtk_window_minimize(static_cast<RecorderWindow*>(data)->window_);
    }

    static void on_minimize_preview_window(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (self->camera_preview_window_) gtk_window_minimize(self->camera_preview_window_);
    }

    static void on_toggle_maximize_window(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (gtk_window_is_maximized(self->window_)) gtk_window_unmaximize(self->window_);
        else gtk_window_maximize(self->window_);
    }

    static void on_toggle_maximize_preview_window(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->camera_preview_window_) return;
        if (gtk_window_is_maximized(self->camera_preview_window_)) gtk_window_unmaximize(self->camera_preview_window_);
        else gtk_window_maximize(self->camera_preview_window_);
    }

    static void on_close_window_button(GtkButton*, gpointer data) {
        gtk_window_close(static_cast<RecorderWindow*>(data)->window_);
    }

    static void on_close_preview_window(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (self->camera_preview_window_) gtk_window_close(self->camera_preview_window_);
    }

    static void on_window_maximized_changed(GtkWindow* window, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        const bool maximized = gtk_window_is_maximized(window);
        gtk_button_set_icon_name(self->maximize_window_button_, maximized ? "window-restore-symbolic" : "window-maximize-symbolic");
        gtk_widget_set_tooltip_text(GTK_WIDGET(self->maximize_window_button_), maximized ? "Restore" : "Maximize");
    }

    static void on_preview_window_maximized_changed(GtkWindow* window, GParamSpec*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        const bool maximized = gtk_window_is_maximized(window);
        gtk_button_set_icon_name(self->camera_preview_maximize_button_, maximized ? "window-restore-symbolic" : "window-maximize-symbolic");
        gtk_widget_set_tooltip_text(GTK_WIDGET(self->camera_preview_maximize_button_), maximized ? "Restore preview" : "Maximize preview");
    }

    void stop_camera_preview() {
        if (camera_preview_bus_watch_) {
            g_source_remove(camera_preview_bus_watch_);
            camera_preview_bus_watch_ = 0;
        }
        if (camera_preview_pipeline_) {
            gst_element_set_state(camera_preview_pipeline_, GST_STATE_NULL);
            gst_object_unref(camera_preview_pipeline_);
            camera_preview_pipeline_ = nullptr;
        }
        if (camera_preview_window_) {
            auto* preview_window = camera_preview_window_;
            camera_preview_window_ = nullptr;
            gtk_window_destroy(preview_window);
        }
        camera_preview_from_recording_ = false;
        camera_preview_route_ = -1;
    }

    void close_recording_camera_preview() {
        if (!camera_preview_from_recording_) return;
        camera_preview_from_recording_ = false;
        if (camera_preview_window_) {
            auto* preview_window = camera_preview_window_;
            camera_preview_window_ = nullptr;
            gtk_window_destroy(preview_window);
        }
    }

    static void on_choose_folder(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        auto* dialog = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dialog, "Choose recording folder");
        GFile* initial = g_file_new_for_path(self->output_directory().c_str());
        gtk_file_dialog_set_initial_folder(dialog, initial);
        g_object_unref(initial);
        gtk_file_dialog_select_folder(dialog, self->window_, nullptr, on_folder_chosen, self);
        g_object_unref(dialog);
    }

    static void on_folder_chosen(GObject* source, GAsyncResult* result, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        GError* error = nullptr;
        GFile* folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, &error);
        if (!folder) {
            g_clear_error(&error);
            return;
        }
        gchar* path = g_file_get_path(folder);
        if (path) {
            self->settings_.output_dir = path;
            gtk_label_set_text(self->output_label_, path);
            adw_action_row_set_subtitle(self->settings_output_row_, path);
            self->sync_settings();
        }
        g_free(path);
        g_object_unref(folder);
    }

    static void on_record(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->sync_settings();
        self->pending_rtmp_url_ = gtk_editable_get_text(GTK_EDITABLE(self->rtmp_url_entry_));
        gtk_editable_set_text(GTK_EDITABLE(self->rtmp_url_entry_), "");
#ifndef SR_HAVE_FFMPEG_STREAMING
        if (!self->pending_rtmp_url_.empty()) {
            self->pending_rtmp_url_.clear();
            self->set_status("This build has no FFmpeg development support; local recording remains available.");
            return;
        }
#endif
        if (!self->pending_rtmp_url_.empty()) {
            if (!self->pending_rtmp_url_.starts_with("rtmps://")) {
                self->pending_rtmp_url_.clear();
                self->set_status("Cloud output needs a complete rtmps:// URL. Local recording was not started.");
                return;
            }
            if (self->settings_.audio_only_mode ||
                (!self->settings_.system_audio && !self->settings_.microphone)) {
                self->pending_rtmp_url_.clear();
                self->set_status("RTMPS needs screen video and an audio source. Enable the microphone or system audio.");
                return;
            }
        }
        if (self->settings_.audio_only_mode) {
            if (!self->settings_.system_audio && !self->settings_.microphone) {
                self->set_status("Enable the microphone or system audio before starting a voice archive.");
                return;
            }
            if (!has_element("opusenc") || !has_element("matroskamux")) {
                self->set_status("Opus/Matroska support is unavailable; install the GStreamer Opus and Matroska plugins.");
                return;
            }
            self->stop_camera_preview();
            adw_dialog_close(ADW_DIALOG(self->settings_dialog_));
            self->set_controls(true);
            self->start_audio_only_recording();
            return;
        }
        if (!self->portal_) {
            self->set_status("The xdg-desktop-portal service is unavailable.");
            return;
        }
        if (choose_encoders(self->profile(), self->settings_.hevc_local).empty()) {
            self->set_status("No supported H.265 or H.264 encoder was found.");
            return;
        }
        // If the recording includes a camera PiP, replace the standalone
        // preview with a tee branch from that same capture source. Otherwise
        // the standalone preview can keep running alongside screen capture.
        if (gtk_switch_get_active(self->camera_switch_)) self->stop_camera_preview();
        adw_dialog_close(ADW_DIALOG(self->settings_dialog_));
        self->set_controls(true);
        std::optional<std::string> restore_token;
        self->remember_capture_source_for_session_ =
            gtk_switch_get_active(self->remember_capture_source_switch_);
        if (self->remember_capture_source_for_session_) {
            restore_token = sr::fedora::load_portal_restore_token(portal_restore_token_path());
        } else {
            sr::fedora::clear_portal_restore_token(portal_restore_token_path());
        }
        self->restore_token_attempted_ = restore_token.has_value();
        self->set_status(restore_token
            ? "Restoring your saved GNOME screen/window choice…"
            : "Choose a display or window in the GNOME dialog…");
        xdp_portal_create_screencast_session(
            self->portal_, static_cast<XdpOutputType>(XDP_OUTPUT_MONITOR | XDP_OUTPUT_WINDOW),
            XDP_SCREENCAST_FLAG_NONE, XDP_CURSOR_MODE_EMBEDDED,
            self->remember_capture_source_for_session_
                ? XDP_PERSIST_MODE_PERSISTENT : XDP_PERSIST_MODE_NONE,
            restore_token ? restore_token->c_str() : nullptr, nullptr, on_session_created, self);
    }

    static void on_session_created(GObject* source, GAsyncResult* result, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        GError* error = nullptr;
        self->session_ = xdp_portal_create_screencast_session_finish(XDP_PORTAL(source), result, &error);
        if (!self->session_) {
            if (self->restore_token_attempted_) {
                sr::fedora::clear_portal_restore_token(portal_restore_token_path());
                gtk_widget_set_sensitive(GTK_WIDGET(self->forget_capture_source_button_), FALSE);
            }
            self->restore_token_attempted_ = false;
            self->pending_rtmp_url_.clear();
            self->set_status(std::format("Screen sharing was cancelled: {}", error ? error->message : "unknown error"));
            g_clear_error(&error);
            self->set_controls(false);
            return;
        }
        XdpParent* parent = xdp_parent_new_gtk(self->window_);
        xdp_session_start(self->session_, parent, nullptr, on_session_started, self);
        xdp_parent_free(parent);
    }

    static void on_session_started(GObject* source, GAsyncResult* result, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        GError* error = nullptr;
        if (!xdp_session_start_finish(XDP_SESSION(source), result, &error)) {
            if (self->restore_token_attempted_) {
                sr::fedora::clear_portal_restore_token(portal_restore_token_path());
                gtk_widget_set_sensitive(GTK_WIDGET(self->forget_capture_source_button_), FALSE);
            }
            self->restore_token_attempted_ = false;
            self->pending_rtmp_url_.clear();
            self->set_status(std::format("Screen sharing was cancelled: {}", error ? error->message : "unknown error"));
            g_clear_error(&error);
            self->close_session();
            self->set_controls(false);
            return;
        }
        self->restore_token_attempted_ = false;
        if (self->remember_capture_source_for_session_ &&
            xdp_session_get_persist_mode(self->session_) != XDP_PERSIST_MODE_NONE) {
            gchar* token = xdp_session_get_restore_token(self->session_);
            if (token && sr::fedora::save_portal_restore_token(portal_restore_token_path(), token)) {
                gtk_widget_set_sensitive(GTK_WIDGET(self->forget_capture_source_button_), TRUE);
            } else {
                sr::fedora::clear_portal_restore_token(portal_restore_token_path());
                gtk_widget_set_sensitive(GTK_WIDGET(self->forget_capture_source_button_), FALSE);
                g_warning("GNOME did not provide a reusable screen capture token; the next start may ask again");
            }
            g_free(token);
        } else if (self->remember_capture_source_for_session_) {
            g_message("GNOME did not grant reusable screen capture access; the next start will ask again");
        }
        if (!self->start_pipeline()) {
            self->close_session();
            self->set_controls(false);
        }
    }

    bool start_audio_only_recording() {
        recording_commit_session_id_ += 2;
        partial_path_ = output_path(output_directory(), true);
        if (partial_path_.empty()) {
            set_controls(false);
            set_status("Could not create the voice archive folder.");
            return false;
        }

        const auto audio_graph = sr::fedora::build_voice_archive_audio_graph(
            settings_.system_audio, settings_.microphone,
            settings_.preserve_original_microphone, true);
        gchar* escaped_path = g_strescape(partial_path_.c_str(), nullptr);
        const auto description = std::format(
            "splitmuxsink name=mux location=\"{}\" max-size-time=900000000000 "
            "async-finalize=true muxer-factory=matroskamux {}",
            escaped_path, audio_graph);
        g_free(escaped_path);

        GError* error = nullptr;
        pipeline_ = gst_parse_launch(description.c_str(), &error);
        if (!pipeline_) {
            const std::string detail = error ? error->message : "unknown GStreamer error";
            g_clear_error(&error);
            set_controls(false);
            set_status(std::format("Could not build the voice archive pipeline: {}", detail));
            return false;
        }
        if (error) {
            g_warning("voice archive pipeline parser warning: %s", error->message);
            g_clear_error(&error);
        }
        attach_audio_queue_overrun_counters(pipeline_);
        audio_continuity_trackers_ = attach_audio_continuity_probes(pipeline_);
        captured_frames_.store(0, std::memory_order_relaxed);
        encoded_frames_.store(0, std::memory_order_relaxed);
        audio_buffers_.store(0, std::memory_order_relaxed);
        qos_drops_.store(0, std::memory_order_relaxed);
        if (GstElement* counter = gst_bin_get_by_name(GST_BIN(pipeline_), "audio_counter")) {
            g_signal_connect(counter, "handoff", G_CALLBACK(on_audio_handoff), this);
            gst_object_unref(counter);
        }
        GstBus* bus = gst_element_get_bus(pipeline_);
        bus_watch_ = gst_bus_add_watch(bus, on_bus_message, this);
        gst_object_unref(bus);

        if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            cleanup_pipeline();
            set_controls(false);
            set_status("The microphone or system audio source could not start.");
            return false;
        }
        recording_clock_.start(std::chrono::steady_clock::now());
        recording_ = true;
        stopping_ = false;
        muted_ = false;
        audio_only_recording_ = true;
        active_system_audio_ = settings_.system_audio;
        active_microphone_ = settings_.microphone;
        active_camera_ = false;
        active_pipewire_dmabuf_probe_ = false;
        active_va_camera_compositor_ = false;
        active_encoder_.reset();
        enqueue_session_manifest_start();
        write_diagnostics("START", profile(), EncoderChoice{}, active_system_audio_,
                          active_microphone_, false);
        set_status(std::format("Voice archive · Opus 64 kbps · {}",
            sr::fedora::recording_display_name(partial_path_)));
        timer_ = g_timeout_add(250, update_timer, this);
        disk_check_ = g_timeout_add_seconds(10, check_disk_space, this);
        return true;
    }

    bool start_independent_voice_backup() {
        if (!settings_.independent_voice_backup || !settings_.microphone) return false;
        voice_backup_partial_path_ = output_path(output_directory(), true);
        if (voice_backup_partial_path_.empty()) {
            g_warning("Could not create a path for the independent microphone archive");
            return false;
        }
        voice_backup_session_id_ = recording_commit_session_id_ + 1;
        voice_backup_stop_requested_ = false;
        voice_backup_commit_pending_ = false;
        const auto graph = sr::fedora::build_voice_archive_audio_graph(
            false, true, settings_.preserve_original_microphone, true);
        gchar* escaped_path = g_strescape(voice_backup_partial_path_.c_str(), nullptr);
        const auto description = std::format(
            "splitmuxsink name=mux location=\"{}\" "
            "max-size-time=900000000000 async-finalize=true "
            "muxer-factory=matroskamux {}", escaped_path, graph);
        g_free(escaped_path);
        GError* error = nullptr;
        voice_backup_pipeline_ = gst_parse_launch(description.c_str(), &error);
        if (!voice_backup_pipeline_) {
            g_warning("Could not create independent microphone archive: %s",
                      error ? error->message : "unknown GStreamer error");
            g_clear_error(&error);
            return false;
        }
        if (error) {
            g_warning("Independent microphone archive parser warning: %s", error->message);
            g_clear_error(&error);
        }
        attach_audio_queue_overrun_counters(voice_backup_pipeline_);
        voice_backup_audio_trackers_ = attach_audio_continuity_probes(voice_backup_pipeline_);
        {
            const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
            std::ofstream diagnostics(
                sr::fedora::recording_diagnostics_path(voice_backup_partial_path_),
                std::ios::app);
            if (diagnostics)
                diagnostics << "START\nmode=independent_microphone_backup\n"
                            << "audio_codec=opus_64kbps_voice\n"
                            << "input_queue_policy=bounded_nonleaky\n"
                            << "screen_pipeline_independent=true\n";
        }
        GstBus* bus = gst_element_get_bus(voice_backup_pipeline_);
        voice_backup_bus_watch_ = gst_bus_add_watch(
            bus, on_voice_backup_bus_message, this);
        gst_object_unref(bus);
        if (gst_element_set_state(voice_backup_pipeline_, GST_STATE_PLAYING) ==
            GST_STATE_CHANGE_FAILURE) {
            cleanup_voice_backup_pipeline();
            g_warning("Independent microphone archive could not start; screen recording continues");
            return false;
        }
        voice_backup_active_ = true;
        voice_backup_clock_.start(std::chrono::steady_clock::now());
        if (!recording_commit_worker_.enqueue_session_begin(
                voice_backup_session_id_, voice_backup_partial_path_)) {
            request_voice_backup_stop();
            g_warning("Independent microphone archive could not queue its manifest; screen recording continues");
            return false;
        }
        ensure_recording_commit_poll();
        g_message("Independent microphone archive started at %s",
                  voice_backup_partial_path_.c_str());
        return true;
    }

    void cleanup_voice_backup_pipeline() {
        if (voice_backup_bus_watch_) {
            g_source_remove(voice_backup_bus_watch_);
            voice_backup_bus_watch_ = 0;
        }
        if (voice_backup_pipeline_) {
            gst_element_set_state(voice_backup_pipeline_, GST_STATE_NULL);
            gst_object_unref(voice_backup_pipeline_);
            voice_backup_pipeline_ = nullptr;
        }
        if (voice_backup_finalize_timeout_) {
            g_source_remove(voice_backup_finalize_timeout_);
            voice_backup_finalize_timeout_ = 0;
        }
    }

    void finish_voice_backup(bool completed) {
        {
            const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
            std::ofstream diagnostics(
                sr::fedora::recording_diagnostics_path(voice_backup_partial_path_),
                std::ios::app);
            if (diagnostics) {
                diagnostics << "STOP\nstatus=" << (completed ? "completed" : "partial") << '\n';
                constexpr std::array<const char*, 6> stages{
                    "microphone_input", "system_audio_input", "voice_packets", "aac_packets",
                    "microphone_original", "microphone_original_packets"};
                for (std::size_t index = 0; index < stages.size(); ++index) {
                    if (!voice_backup_audio_trackers_[index]) continue;
                    const auto state = voice_backup_audio_trackers_[index]->snapshot();
                    diagnostics << "audio_continuity_" << stages[index]
                                << "_buffers_seen=" << state.buffers_seen << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_timestamp_gaps=" << state.timestamp_gaps << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_missing_duration_ns=" << state.missing_duration_ns << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_pcm_buffers_seen=" << state.pcm_buffers_seen << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_pcm_buffers_without_sample_info="
                                << state.pcm_buffers_without_sample_info << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_pcm_samples_observed=" << state.pcm_samples_observed << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_estimated_missing_pcm_samples="
                                << state.estimated_missing_pcm_samples << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_pcm_sample_rate=" << state.pcm_sample_rate << '\n'
                                << "audio_continuity_" << stages[index]
                                << "_discontinuity_markers=" << state.discontinuity_markers << '\n';
                }
            }
        }
        cleanup_voice_backup_pipeline();
        voice_backup_active_ = false;
        voice_backup_stop_requested_ = false;
        voice_backup_commit_pending_ = true;
        if (!recording_) stopping_ = false;
        if (voice_backup_timer_) {
            g_source_remove(voice_backup_timer_);
            voice_backup_timer_ = 0;
        }
        if (!recording_commit_worker_.enqueue_session_finish(
                voice_backup_session_id_, voice_backup_partial_path_, completed)) {
            voice_backup_commit_pending_ = false;
            g_warning("Could not queue independent microphone archive finalization; partial files remain recoverable");
        }
        ensure_recording_commit_poll();
    }

    static gboolean on_voice_backup_finalize_timeout(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->voice_backup_finalize_timeout_ = 0;
        if (!self->voice_backup_active_) return G_SOURCE_REMOVE;
        g_warning("Independent microphone archive finalization timed out; preserving partial output");
        self->finish_voice_backup(false);
        return G_SOURCE_REMOVE;
    }

    void request_voice_backup_stop() {
        if (!voice_backup_pipeline_ || voice_backup_stop_requested_) return;
        voice_backup_stop_requested_ = true;
        if (!gst_element_send_event(voice_backup_pipeline_, gst_event_new_eos())) {
            g_warning("Independent microphone archive rejected EOS; preserving its partial output");
            finish_voice_backup(false);
            return;
        }
        voice_backup_finalize_timeout_ = g_timeout_add_seconds(
            kFinalizationTimeoutSeconds, on_voice_backup_finalize_timeout, this);
    }

    static gboolean on_voice_backup_bus_message(GstBus*, GstMessage* message, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT) {
            const auto* structure = gst_message_get_structure(message);
            if (structure && gst_structure_has_name(structure, "splitmuxsink-fragment-closed")) {
                const gchar* location = gst_structure_get_string(structure, "location");
                if (location) {
                    const std::filesystem::path fragment{location};
                    if (sr::fedora::is_recording_segment_path(
                            self->voice_backup_partial_path_, fragment) &&
                        !self->recording_commit_worker_.enqueue_fragment(
                            self->voice_backup_session_id_, self->voice_backup_partial_path_, fragment))
                        g_warning("Could not queue a closed microphone archive segment; recovery will inspect it later");
                    self->ensure_recording_commit_poll();
                }
            }
            return G_SOURCE_CONTINUE;
        }
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
            self->voice_backup_bus_watch_ = 0;
            self->finish_voice_backup(true);
            return G_SOURCE_REMOVE;
        }
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
            GError* error = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(message, &error, &debug);
            const std::string detail{error ? error->message : "unknown microphone archive error"};
            g_clear_error(&error);
            g_free(debug);
            self->voice_backup_bus_watch_ = 0;
            g_warning("Independent microphone archive stopped; screen recording continues: %s",
                      detail.c_str());
            self->finish_voice_backup(false);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    bool start_pipeline(std::size_t candidate_index = 0, bool reuse_output_path = false) {
        audio_only_recording_ = false;
        if (!reuse_output_path) {
            // The modifier-aware route is validated on the local Intel GPU.
            // Keep normal PipeWire negotiation as an explicit troubleshooting
            // override and as the automatic fallback for unsupported devices.
            const char* disable_dmabuf = g_getenv("SCREEN_RECORDER_DISABLE_PIPEWIRE_DMABUF");
            pipewire_dmabuf_probe_enabled_ =
                sr::fedora::pipewire_dmabuf_enabled_by_default(disable_dmabuf ? disable_dmabuf : "");
            pipewire_dmabuf_probe_fell_back_ = false;
            pipewire_dmabuf_probe_fallback_reason_.clear();
            pipewire_dmabuf_probe_fallback_detail_.clear();
            const char* disable_va_compositor = g_getenv("SCREEN_RECORDER_DISABLE_VA_CAMERA_COMPOSITOR");
            va_camera_compositor_enabled_ =
                sr::fedora::va_camera_compositor_enabled_by_default(
                    disable_va_compositor ? disable_va_compositor : "");
            va_camera_compositor_fell_back_ = false;
        }
        GVariant* streams = xdp_session_get_streams(session_);
        if (!streams || g_variant_n_children(streams) == 0) {
            set_status("The portal did not provide a video stream.");
            return false;
        }
        guint32 node_id = 0;
        GVariant* properties = nullptr;
        g_variant_get_child(streams, 0, "(u@a{sv})", &node_id, &properties);
        g_variant_unref(properties);
        if (remote_fd_ < 0) remote_fd_ = xdp_session_open_pipewire_remote(session_);
        if (remote_fd_ < 0) {
            set_status("Could not open the portal's PipeWire connection.");
            return false;
        }
        if (!reuse_output_path) {
            recording_commit_session_id_ += 2;
            partial_path_ = output_path(output_directory());
        }
        if (partial_path_.empty()) {
            set_status("Could not create the Videos/Screen Recordings folder.");
            return false;
        }
        const auto active_profile = profile();
        const bool cloud_requested = !pending_rtmp_url_.empty();
        const auto candidates = choose_encoders(
            active_profile, settings_.hevc_local,
            settings_.hevc_quality_based && !cloud_requested);
        if (candidate_index >= candidates.size()) {
            set_status(settings_.hevc_local
                ? "No supported H.265 or H.264 encoder is available."
                : "No supported H.264 encoder is available.");
            return false;
        }
        const auto& encoder = candidates[candidate_index];
        const bool with_system_audio = gtk_switch_get_active(audio_switch_);
        const bool with_microphone = gtk_switch_get_active(microphone_switch_);
        const bool with_camera = gtk_switch_get_active(camera_switch_);
        const bool stream_enabled = sr::fedora::stream_output_enabled(cloud_requested, encoder.hevc);
        active_va_camera_compositor_ = sr::fedora::should_use_va_camera_compositor(
            va_camera_compositor_enabled_ && !va_camera_compositor_fell_back_,
            with_camera, encoder.kind);
        active_pipewire_dmabuf_probe_ =
            pipewire_dmabuf_probe_enabled_ && encoder.hardware &&
            (!with_camera || active_va_camera_compositor_);
        const bool with_live_camera_preview = with_camera && settings_.camera_preview && has_element("gtk4paintablesink");
        const auto camera_device = selected_camera_device();
        if (with_camera && (camera_device.empty() || !std::filesystem::exists(camera_device))) {
            set_status("Camera overlay is enabled but the selected V4L2 camera is unavailable.");
            return false;
        }
        gchar* escaped_path = g_strescape(partial_path_.c_str(), nullptr);
        const auto capture_memory_caps = sr::fedora::pipewire_dmabuf_caps_fragment(
            active_pipewire_dmabuf_probe_);
        const auto source = std::format(
            "pipewiresrc name=screen_capture_source fd={} path={} do-timestamp=true ! {}identity name=captured_counter signal-handoffs=true "
            "! queue name=raw_video_queue max-size-buffers=3 max-size-time=2000000000 leaky=downstream ",
            remote_fd_, node_id, capture_memory_caps);
        if (active_pipewire_dmabuf_probe_) {
            g_message("modifier-aware PipeWire DMA-BUF caps requested; memory trace records the negotiated route");
        }
        const auto parser_fragment = sr::fedora::encoder_parser_fragment(encoder.kind);
        const int encoder_bitrate_kbps = encoder.hevc
            ? active_profile.bitrate_kbps * 4 / 5 : active_profile.bitrate_kbps;
        const auto selected_encoder_element = encoder.hevc
            ? sr::fedora::encoder_pipeline_fragment(encoder.kind, encoder_bitrate_kbps,
                                                     active_profile.fps)
            : encoder.element;
        const auto configured_encoder_element = [&] {
            const auto separator = selected_encoder_element.find(' ');
            if (separator == std::string::npos)
                return selected_encoder_element + " name=video_encoder";
            return selected_encoder_element.substr(0, separator) + " name=video_encoder" +
                   selected_encoder_element.substr(separator);
        }();
        std::string video;
        if (!with_camera && encoder.hardware) {
            // PipeWire can be idle for long periods on a static desktop. Keep
            // the recording cadence fixed by repeating the latest frame when
            // needed, matching the Windows fixed-frame-pacer behavior.
            // VA post-processing feeds Intel's low-power encoder on the GPU.
            if (active_pipewire_dmabuf_probe_) {
                // videorate cannot link to the imported DMA_DRM source on this
                // PipeWire build. Import and convert first, then repeat the
                // VA-backed NV12 surface without a CPU pixel conversion.
                video = std::format(
                    "{}! vapostproc name=video_vpp ! "
                    "video/x-raw(memory:VAMemory),format=NV12,width={},height={} "
                    "! videorate name=video_rate ! "
                    "video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 "
                    "! {} ! identity name=encoded_counter signal-handoffs=true ! {} {}",
                    source, active_profile.width, active_profile.height,
                    active_profile.width, active_profile.height, active_profile.fps,
                    configured_encoder_element, parser_fragment,
                    sr::fedora::video_output_fragment(stream_enabled, "mux.video"));
            } else {
                video = std::format(
                    "{}! videorate name=video_rate ! video/x-raw,framerate={}/1 "
                    "! vapostproc name=video_vpp ! video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 "
                    "! {} ! identity name=encoded_counter signal-handoffs=true ! {} {}",
                    source, active_profile.fps, active_profile.width, active_profile.height,
                    active_profile.fps, configured_encoder_element, parser_fragment,
                    sr::fedora::video_output_fragment(stream_enabled, "mux.video"));
            }
        } else if (with_camera && active_va_camera_compositor_) {
            const int camera_width = active_profile.high_quality ? 1280 : active_profile.battery_saver ? 160 : 320;
            const int camera_height = active_profile.high_quality ? 720 : active_profile.battery_saver ? 90 : 180;
            const int camera_fps = active_profile.high_quality ? 30 : active_profile.battery_saver ? 5 : 10;
            const auto live_preview = sr::fedora::camera_preview_for(active_profile);
            const std::string preview_branch = sr::fedora::build_va_camera_preview_branch(
                with_live_camera_preview, live_preview.width, live_preview.height,
                live_preview.fps, settings_.camera_horizontal_flip,
                sr::fedora::kCameraPreviewQueueBuffers);
            const auto camera_source = sr::fedora::build_camera_capture_source(
                camera_device, active_profile.high_quality);
            const auto encoded_output = std::format(
                "! {} ! identity name=encoded_counter signal-handoffs=true "
                "! {} "
                "{}", configured_encoder_element,
                parser_fragment, sr::fedora::video_output_fragment(stream_enabled, "mux.video"));
            video = sr::fedora::build_va_camera_composition_graph({
                source, camera_source, preview_branch, encoded_output,
                active_profile.width, active_profile.height, active_profile.fps,
                camera_width, camera_height, camera_fps, settings_.camera_horizontal_flip,
                active_pipewire_dmabuf_probe_});
        } else if (with_camera) {
            const int camera_width = active_profile.high_quality ? 1280 : active_profile.battery_saver ? 160 : 320;
            const int camera_height = active_profile.high_quality ? 720 : active_profile.battery_saver ? 90 : 180;
            const int camera_fps = active_profile.high_quality ? 30 : active_profile.battery_saver ? 5 : 10;
            const auto live_preview = sr::fedora::camera_preview_for(active_profile);
            const auto preview_flip = sr::fedora::camera_software_flip_fragment(
                settings_.camera_horizontal_flip);
            const std::string preview_branch = with_live_camera_preview ? std::format(
                "camera_tee. ! queue name=camera_preview_queue max-size-buffers={} max-size-bytes=0 max-size-time=0 leaky=downstream "
                "! videoconvert name=recording_camera_preview_convert ! videoscale ! videorate name=camera_preview_rate drop-only=true "
                "{}! video/x-raw,format=BGRA,width={},height={},framerate={}/1 "
                "! gtk4paintablesink name=recording_camera_preview_sink sync=false ",
                sr::fedora::kCameraPreviewQueueBuffers, preview_flip,
                live_preview.width, live_preview.height, live_preview.fps) : "";
            const auto recording_flip = sr::fedora::camera_software_flip_fragment(
                settings_.camera_horizontal_flip);
            video = std::format(
                "{}! videoconvert ! videoscale ! videorate name=video_rate ! video/x-raw,format=I420,width={},height={},framerate={}/1 "
                "! queue name=camera_record_queue max-size-buffers=3 leaky=downstream ! compositor name=mix sink_1::xpos=24 sink_1::ypos=24 "
                "! videoconvert ! {} ! identity name=encoded_counter signal-handoffs=true ! {} {}"
                "v4l2src device=\"{}\" do-timestamp=true ! queue name=camera_source_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
                "! videoconvert ! tee name=camera_tee "
                "camera_tee. ! queue name=camera_record_input_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
                "! videoscale {}! videorate name=camera_record_rate ! video/x-raw,format=I420,width={},height={},framerate={}/1 "
                "! mix. {}",
                source, active_profile.width, active_profile.height, active_profile.fps,
                configured_encoder_element, parser_fragment,
                sr::fedora::video_output_fragment(stream_enabled, "mux.video"),
                camera_device, recording_flip, camera_width, camera_height, camera_fps, preview_branch);
        } else {
            // Software fallback retains the same bounded, scaled pipeline.
            video = std::format(
                "{}! videoconvert ! videoscale ! videorate name=video_rate ! video/x-raw,format=I420,width={},height={},framerate={}/1 "
                "! {} ! identity name=encoded_counter signal-handoffs=true ! {} {}",
                source, active_profile.width, active_profile.height, active_profile.fps,
                configured_encoder_element, parser_fragment,
                sr::fedora::video_output_fragment(stream_enabled, "mux.video"));
        }
        std::string audio;
        if (with_system_audio || with_microphone) {
            audio = std::format("audiomixer name=audio_mix ! audioconvert ! audioresample ! "
                    "audio/x-raw,format=F32LE,rate=48000,channels=2 ! volume name=audio_volume ! "
                    "avenc_aac bitrate=128000 ! aacparse ! identity name=audio_counter signal-handoffs=true {}",
                    sr::fedora::audio_output_fragment(stream_enabled, "mux.audio_0"));
            if (with_system_audio) {
                // The Pulse compatibility monitor is the PipeWire desktop-output
                // loopback; the ordinary default source would be the microphone.
                audio += "pulsesrc device=@DEFAULT_MONITOR@ do-timestamp=true ! queue name=system_audio_input_queue max-size-buffers=12 "
                         "max-size-time=2000000000 leaky=downstream ! audioconvert ! audioresample ! audio_mix. ";
            }
            if (with_microphone) {
                audio += "pulsesrc do-timestamp=true ! queue name=microphone_input_queue max-size-buffers=12 max-size-time=2000000000 leaky=downstream "
                         "! audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,layout=interleaved "
                         "! webrtcdsp name=microphone_dsp echo-cancel=false noise-suppression=true "
                         "noise-suppression-level=low gain-control=true gain-control-mode=adaptive-digital "
                         "limiter=true target-level-dbfs=6 compression-gain-db=6 ! audio_mix. ";
            }
        }
        const std::string description = std::format(
            "splitmuxsink name=mux location=\"{}\" max-size-time=600000000000 "
            "send-keyframe-requests=true async-finalize=true muxer-factory=mp4mux {}{}",
            escaped_path, video, audio);
        g_free(escaped_path);
        GError* error = nullptr;
        pipeline_ = gst_parse_launch(description.c_str(), &error);
        if (!pipeline_) {
            const auto detail = std::string{error ? error->message : "unknown error"};
            g_clear_error(&error);
            if (active_va_camera_compositor_) {
                g_warning("VA camera compositor could not parse; retrying software composition error=%s",
                          detail.c_str());
                active_va_camera_compositor_ = false;
                va_camera_compositor_fell_back_ = true;
                set_status("GPU camera composition setup failed; retrying software composition.");
                return start_pipeline(candidate_index, true);
            }
            if (active_pipewire_dmabuf_probe_) {
                active_pipewire_dmabuf_probe_ = false;
                pipewire_dmabuf_probe_enabled_ = false;
                pipewire_dmabuf_probe_fell_back_ = true;
                pipewire_dmabuf_probe_fallback_reason_ = "pipeline-parse-error";
                pipewire_dmabuf_probe_fallback_detail_ = diagnostic_single_line(detail);
                set_status("DMA-BUF pipeline setup failed; retrying normal PipeWire negotiation.");
                return start_pipeline(candidate_index, true);
            }
            if (candidate_index + 1 < candidates.size()) {
                set_status(std::format("{} was unavailable; retrying {}…", encoder.name, candidates[candidate_index + 1].name));
                return start_pipeline(candidate_index + 1, true);
            }
            if (remote_fd_ >= 0) {
                close(remote_fd_);
                remote_fd_ = -1;
            }
            set_status(std::format("Could not create recording pipeline: {}", detail));
            return false;
        }
#ifdef SR_HAVE_FFMPEG_STREAMING
        if (stream_enabled) {
            try {
                keyframe_request_count_.store(0, std::memory_order_relaxed);
                if (encoder.hevc) {
                    stream_publisher_ = std::make_unique<sr::fedora::GstRtmpPublisher>(
                        std::make_unique<sr::fedora::GstEnhancedRtmpSink>(pending_rtmp_url_));
                } else {
                    stream_publisher_ = std::make_unique<sr::fedora::GstRtmpPublisher>(pending_rtmp_url_);
                }
            } catch (const std::exception& exception) {
                g_warning("Could not initialize RTMPS publisher: %s", exception.what());
                pending_rtmp_url_.clear();
                set_status("Cloud output could not start; local recording will continue.");
            }
            if (stream_publisher_) {
                for (const char* sink_name : {"rtmp_video_sink", "rtmp_audio_sink"}) {
                    if (GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline_), sink_name)) {
                        GstAppSinkCallbacks callbacks{};
                        callbacks.new_sample = on_rtmp_sample;
                        gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks,
                                                   this, nullptr);
                        gst_object_unref(sink);
                    }
                }
            }
        }
#endif
        if (pipeline_memory_trace_enabled()) {
            g_message("pipeline-memory tracing enabled; bounded caps/allocation/buffer observations per available video pad; "
                      "PipeWire SPA sync-timeline negotiation is not inspected by this GStreamer pad trace");
            attach_pipeline_memory_trace(
                pipeline_, sr::fedora::recording_diagnostics_path(partial_path_).string());
        }
        if (pipeline_queue_trace_enabled()) {
            g_message("pipeline-queue tracing enabled; logs queue saturation and sampled levels at most once per second");
            attach_pipeline_queue_traces(pipeline_);
        } else {
            attach_audio_queue_overrun_counters(pipeline_);
        }
        audio_continuity_trackers_ = attach_audio_continuity_probes(pipeline_);
        captured_frames_.store(0, std::memory_order_relaxed);
        encoded_frames_.store(0, std::memory_order_relaxed);
        audio_buffers_.store(0, std::memory_order_relaxed);
        qos_drops_.store(0, std::memory_order_relaxed);
#ifdef SR_HAVE_FFMPEG_STREAMING
        rtmp_video_sink_dropped_seen_.store(0, std::memory_order_relaxed);
        rtmp_audio_sink_dropped_seen_.store(0, std::memory_order_relaxed);
#endif
        if (GstElement* counter = gst_bin_get_by_name(GST_BIN(pipeline_), "captured_counter")) {
            g_signal_connect(counter, "handoff", G_CALLBACK(on_captured_handoff), this);
            gst_object_unref(counter);
        }
        if (GstElement* counter = gst_bin_get_by_name(GST_BIN(pipeline_), "encoded_counter")) {
            g_signal_connect(counter, "handoff", G_CALLBACK(on_encoded_handoff), this);
            gst_object_unref(counter);
        }
        if (GstElement* counter = gst_bin_get_by_name(GST_BIN(pipeline_), "audio_counter")) {
            g_signal_connect(counter, "handoff", G_CALLBACK(on_audio_handoff), this);
            gst_object_unref(counter);
        }
        GstBus* bus = gst_element_get_bus(pipeline_);
        bus_watch_ = gst_bus_add_watch(bus, on_bus_message, this);
        gst_object_unref(bus);
        if (with_live_camera_preview) {
            GstElement* preview_sink = gst_bin_get_by_name(
                GST_BIN(pipeline_), "recording_camera_preview_sink");
            const bool preview_opened = preview_sink && open_camera_preview_window(preview_sink, true);
            if (preview_sink) gst_object_unref(preview_sink);
            if (!preview_opened) {
                // Recording is still valid without a GTK paintable. Keep the
                // camera PiP path running and report the degraded UI state.
                set_status("Camera preview is unavailable; recording will continue with camera PiP.");
            }
        }
        if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            const auto failed_encoder = encoder.name;
            const bool has_fallback = candidate_index + 1 < candidates.size();
            GstBus* failed_bus = gst_element_get_bus(pipeline_);
            GstMessage* failed_message = gst_bus_pop_filtered(failed_bus, GST_MESSAGE_ERROR);
            std::string failed_source_name{"unknown"};
            std::string failed_detail{"state-change-failure-without-bus-error"};
            if (failed_message) {
                GError* failure = nullptr;
                gchar* debug = nullptr;
                gst_message_parse_error(failed_message, &failure, &debug);
                const auto* failed_source = GST_OBJECT_NAME(GST_MESSAGE_SRC(failed_message));
                failed_source_name = failed_source ? failed_source : "unknown";
                failed_detail = failure ? failure->message : "unknown";
                if (debug) failed_detail += std::format(" | {}", debug);
                g_warning("recording pipeline startup failed encoder=%s source=%s error=%s debug=%s",
                          failed_encoder.c_str(), failed_source ? failed_source : "unknown",
                          failure ? failure->message : "unknown",
                          debug ? debug : "unavailable");
                g_clear_error(&failure);
                g_free(debug);
                gst_message_unref(failed_message);
            } else {
                g_warning("encoder startup failed encoder=%s state-change-failure-without-bus-error",
                          failed_encoder.c_str());
            }
            gst_object_unref(failed_bus);
            const bool retry_software_camera_composition =
                sr::fedora::should_retry_software_camera_compositor(
                    active_va_camera_compositor_,
                    encoded_frames_.load(std::memory_order_relaxed),
                    failed_source_name);
            if (retry_software_camera_composition) {
                g_warning("VA camera compositor failed during startup; retrying software composition source=%s",
                          failed_source_name.c_str());
                cleanup_pipeline(false);
                active_va_camera_compositor_ = false;
                va_camera_compositor_fell_back_ = true;
                set_status("GPU camera composition failed during startup; retrying software composition.");
                return start_pipeline(candidate_index, true);
            }
            if (sr::fedora::should_retry_without_pipewire_dmabuf(
                    active_pipewire_dmabuf_probe_,
                    encoded_frames_.load(std::memory_order_relaxed),
                    failed_source_name)) {
                cleanup_pipeline(false);
                active_pipewire_dmabuf_probe_ = false;
                pipewire_dmabuf_probe_enabled_ = false;
                pipewire_dmabuf_probe_fell_back_ = true;
                pipewire_dmabuf_probe_fallback_reason_ =
                    std::format("startup-fault-source-{}", failed_source_name);
                pipewire_dmabuf_probe_fallback_detail_ = diagnostic_single_line(failed_detail);
                set_status("DMA-BUF capture setup failed; retrying normal PipeWire memory negotiation.");
                return start_pipeline(candidate_index, true);
            }
            cleanup_pipeline(!has_fallback);
            if (has_fallback) {
                set_status(std::format("{} could not start; retrying {}…", failed_encoder, candidates[candidate_index + 1].name));
                return start_pipeline(candidate_index + 1, true);
            }
            set_status("GStreamer could not start the recording pipeline.");
            return false;
        }
        pending_rtmp_url_.clear();
#ifdef SR_HAVE_FFMPEG_STREAMING
        stream_failure_reported_ = false;
#endif
        recording_clock_.start(std::chrono::steady_clock::now());
        recording_ = true;
        muted_ = false;
        active_profile_ = active_profile;
        active_encoder_ = encoder;
        active_candidate_index_ = candidate_index;
        active_candidate_count_ = candidates.size();
        active_system_audio_ = with_system_audio;
        active_microphone_ = with_microphone;
        active_camera_ = with_camera;
        enqueue_session_manifest_start();
        const bool independent_voice_started =
            with_microphone && start_independent_voice_backup();
        write_diagnostics("START", active_profile, encoder, with_system_audio,
                          with_microphone, with_camera);
        const std::string camera_composition_status = active_va_camera_compositor_
            ? " · GPU camera composition"
            : va_camera_compositor_fell_back_ ? " · software camera composition fallback" : "";
#ifdef SR_HAVE_FFMPEG_STREAMING
        const std::string cloud_output_status = stream_publisher_ ? " · RTMP(S) cloud output" : "";
#else
        const std::string cloud_output_status;
#endif
        const std::string voice_backup_status = with_microphone &&
            settings_.independent_voice_backup
                ? independent_voice_started ? " · separate microphone archive"
                                            : " · microphone archive unavailable"
                : "";
        set_status(std::format("Recording to {} ({}){}{}{}",
            sr::fedora::recording_display_name(partial_path_),
            encoder.name, camera_composition_status, voice_backup_status,
            cloud_output_status));
        timer_ = g_timeout_add(250, update_timer, this);
        disk_check_ = g_timeout_add_seconds(10, check_disk_space, this);
        power_check_ = g_timeout_add_seconds(10, check_power_state, this);
        return true;
    }

    void write_diagnostics(const char* phase, const RecordingProfile& active_profile,
                           const EncoderChoice& encoder, bool with_system_audio,
                           bool with_microphone, bool with_camera) const {
        const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
        std::ofstream file(sr::fedora::recording_diagnostics_path(partial_path_), std::ios::app);
        if (!file) return;
        file << phase << '\n'
             << "mode=" << (audio_only_recording_ ? "audio_only" : "screen") << '\n'
             << "encoder=" << (audio_only_recording_ ? "opus" : encoder.name)
             << (audio_only_recording_ ? " (software)" : encoder.hardware ? " (hardware)" : " (software)") << '\n'
             << "encoder_pipeline=" << encoder.element << '\n'
             << "power=" << (active_profile.on_ac ? "AC" : "battery") << '\n'
             << "profile=" << (active_profile.high_quality ? "high_quality" : active_profile.battery_saver ? "battery_saver" : "efficiency") << '\n'
             << "battery_saver=" << (active_profile.battery_saver ? "on" : "off") << '\n'
             << "video=";
        if (audio_only_recording_) file << "off\n";
        else file << active_profile.width << 'x' << active_profile.height << '@' << active_profile.fps
                  << " bitrate_kbps=" << (encoder.hevc
                        ? active_profile.bitrate_kbps * 4 / 5 : active_profile.bitrate_kbps) << '\n';
        const bool with_audio = with_system_audio || with_microphone;
        file << "video_codec=" << (audio_only_recording_ ? "off"
            : sr::fedora::encoder_codec_name(encoder.kind)) << '\n';
        file << "audio_codec=" << (audio_only_recording_ ? "opus_64kbps_voice"
                                      : with_audio ? "aac_lc_128kbps" : "off") << '\n'
             << "system_audio=" << (with_system_audio ? "on" : "off")
             << " microphone=" << (with_microphone ? "on" : "off")
             << " camera_overlay=" << (with_camera ? "on" : "off") << '\n';
        file << "pipeline_memory_trace=" << (pipeline_memory_trace_enabled() ? "enabled" : "disabled") << '\n';
        file << "pipewire_dmabuf_probe="
             << sr::fedora::pipewire_dmabuf_probe_status(
                    active_pipewire_dmabuf_probe_, pipewire_dmabuf_probe_fell_back_,
                    pipewire_dmabuf_probe_enabled_)
             << '\n';
        file << "pipewire_dmabuf_probe_fallback_reason="
             << (pipewire_dmabuf_probe_fallback_reason_.empty()
                     ? "none" : pipewire_dmabuf_probe_fallback_reason_)
             << '\n';
        file << "pipewire_dmabuf_probe_fallback_detail="
             << (pipewire_dmabuf_probe_fallback_detail_.empty()
                     ? "none" : pipewire_dmabuf_probe_fallback_detail_)
             << '\n';
        file << "camera_compositor="
             << (!with_camera ? "not-applicable" : active_va_camera_compositor_
                     ? "va" : "software") << '\n'
             << "camera_compositor_fell_back="
             << (va_camera_compositor_fell_back_ ? "true" : "false") << '\n';
        file << "camera_horizontal_flip="
             << (settings_.camera_horizontal_flip ? "true" : "false") << '\n';
        if (pipeline_) {
            for (const char* queue_name : {
                     "raw_video_queue", "encoded_video_queue", "camera_source_queue",
                     "camera_record_queue", "camera_record_input_queue", "camera_preview_queue",
                     "screen_gpu_queue", "camera_record_gpu_queue",
                     "aac_packet_queue", "voice_packet_queue", "system_audio_input_queue", "microphone_input_queue",
                     "original_microphone_queue", "original_microphone_packet_queue",
                     "rtmp_video_queue", "rtmp_audio_queue"}) {
                GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline_), queue_name);
                if (!queue) continue;
                guint max_buffers = 0;
                guint max_bytes = 0;
                guint64 max_time_ns = 0;
                g_object_get(queue,
                             "max-size-buffers", &max_buffers,
                             "max-size-bytes", &max_bytes,
                             "max-size-time", &max_time_ns,
                             nullptr);
                file << "queue_config " << sr::fedora::format_queue_limits(
                    {queue_name, max_buffers, max_bytes, max_time_ns}) << '\n';
                gst_object_unref(queue);
            }
        }
        if (with_camera) file << "camera_device=" << selected_camera_device() << '\n';
    }

    void write_stop_diagnostics(bool completed) const {
        const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
        std::ofstream file(sr::fedora::recording_diagnostics_path(partial_path_), std::ios::app);
        if (!file) return;
        const auto snapshot = telemetry_snapshot();
        file << "STOP\nmode=" << (audio_only_recording_ ? "audio_only" : "screen")
             << "\nstatus=" << (completed ? "completed" : "partial") << '\n'
             << "captured_frames=" << snapshot.captured_frames << '\n'
             << "encoded_frames=" << snapshot.encoded_frames << '\n'
             << "audio_buffers=" << snapshot.audio_buffers << '\n'
             << "qos_drops=" << snapshot.qos_drops << '\n'
             << "queue_overrun_trace="
             << (pipeline_queue_trace_enabled() ? "enabled" : "disabled") << '\n'
             << "audio_queue_overrun_counters=attached_when_queue_present\n";
        constexpr std::array<const char*, 6> audio_stages{
            "microphone_input", "system_audio_input", "voice_packets", "aac_packets",
            "microphone_original", "microphone_original_packets"};
        for (std::size_t index = 0; index < audio_stages.size(); ++index) {
            if (!audio_continuity_trackers_[index]) continue;
            const auto continuity = audio_continuity_trackers_[index]->snapshot();
            file << "audio_continuity_" << audio_stages[index] << "_buffers_seen="
                 << continuity.buffers_seen << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_timestamped_buffers="
                 << continuity.timestamped_buffers << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_discontinuity_markers="
                 << continuity.discontinuity_markers << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_timestamp_gaps="
                 << continuity.timestamp_gaps << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_missing_duration_ns="
                 << continuity.missing_duration_ns << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_pcm_buffers_seen="
                 << continuity.pcm_buffers_seen << '\n'
                 << "audio_continuity_" << audio_stages[index]
                 << "_pcm_buffers_without_sample_info="
                 << continuity.pcm_buffers_without_sample_info << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_pcm_samples_observed="
                 << continuity.pcm_samples_observed << '\n'
                 << "audio_continuity_" << audio_stages[index]
                 << "_estimated_missing_pcm_samples="
                 << continuity.estimated_missing_pcm_samples << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_pcm_sample_rate="
                 << continuity.pcm_sample_rate << '\n'
                 << "audio_continuity_" << audio_stages[index] << "_timestamp_overlaps="
                 << continuity.timestamp_overlaps << '\n';
        }
#ifdef SR_HAVE_FFMPEG_STREAMING
        const auto write_appsink = [&](const char* name,
                                       const sr::fedora::AppSinkTelemetry& stats) {
            file << name << "_in=" << stats.in << '\n'
                 << name << "_out=" << stats.out << '\n'
                 << name << "_dropped=" << stats.dropped << '\n'
                 << name << "_current_level_buffers=" << stats.current_buffers << '\n'
                 << name << "_current_level_bytes=" << stats.current_bytes << '\n'
                 << name << "_current_level_time_ns=" << stats.current_time_ns << '\n';
        };
        write_appsink("rtmp_video_sink", snapshot.cloud_video);
        write_appsink("rtmp_audio_sink", snapshot.cloud_audio);
        if (stream_publisher_) {
            const auto stream = stream_publisher_->snapshot();
            file << "rtmps_accepted_packets=" << stream.accepted_packets << '\n'
                 << "rtmps_submitted_packets=" << stream.submitted_packets << '\n'
                 << "rtmps_dropped_packets=" << stream.dropped_packets << '\n'
                 << "rtmps_video_discontinuities=" << stream.video_discontinuities << '\n'
                 << "rtmps_audio_discontinuities=" << stream.audio_discontinuities << '\n'
                 << "rtmps_video_missing_duration_100ns="
                 << stream.video_missing_duration_100ns << '\n'
                 << "rtmps_audio_missing_duration_100ns="
                 << stream.audio_missing_duration_100ns << '\n'
                 << "rtmps_sink_pending_bytes=" << stream.sink_pending_bytes << '\n'
                 << "rtmps_sink_pending_buffers=" << stream.sink_pending_buffers << '\n'
                 << "rtmps_sink_pending_time_ns=" << stream.sink_pending_time_ns << '\n'
                 << "rtmps_sink_pending_bytes_high_watermark="
                 << stream.sink_pending_bytes_high_watermark << '\n'
                 << "rtmps_sink_pending_packets_high_watermark="
                 << stream.sink_pending_packets_high_watermark << '\n'
                 << "rtmps_reconnect_attempts=" << stream.sink_reconnect_attempts << '\n'
                 << "rtmps_reconnect_successes=" << stream.sink_reconnect_successes << '\n'
                 << "rtmps_transport_stats_available=" << stream.transport_stats_available << '\n'
                 << "rtmps_transport_bytes_total=" << stream.transport_bytes_total << '\n'
                 << "rtmps_transport_bytes_acked=" << stream.transport_bytes_acked << '\n'
                 << "rtmps_keyframe_requests="
                 << keyframe_request_count_.load(std::memory_order_relaxed) << '\n'
                 << "rtmps_pending_packets=" << stream.pending_packets << '\n'
                 << "rtmps_pending_bytes=" << stream.pending_bytes << '\n';
        }
#endif
        if (pipeline_) {
            for (const char* queue_name : {
                     "raw_video_queue", "encoded_video_queue", "camera_source_queue",
                     "camera_record_queue", "camera_record_input_queue", "camera_preview_queue",
                     "screen_gpu_queue", "camera_record_gpu_queue",
                     "aac_packet_queue", "voice_packet_queue", "system_audio_input_queue", "microphone_input_queue",
                     "original_microphone_queue", "original_microphone_packet_queue",
                     "rtmp_video_queue", "rtmp_audio_queue"}) {
                GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline_), queue_name);
                if (!queue) continue;
                file << "queue_state " << sr::fedora::format_queue_snapshot(
                    sr::fedora::pipeline_queue_snapshot(
                        queue, true)) << '\n';
                gst_object_unref(queue);
            }
            for (const char* element_name : {"video_rate", "camera_record_rate", "camera_preview_rate"}) {
                GstElement* rate = gst_bin_get_by_name(GST_BIN(pipeline_), element_name);
                if (!rate) continue;
                guint64 input_frames = 0;
                guint64 output_frames = 0;
                guint64 dropped_frames = 0;
                guint64 duplicated_frames = 0;
                g_object_get(rate,
                             "in", &input_frames,
                             "out", &output_frames,
                             "drop", &dropped_frames,
                             "duplicate", &duplicated_frames,
                             nullptr);
                file << "videorate." << element_name
                     << ".in=" << input_frames
                     << " out=" << output_frames
                     << " drop=" << dropped_frames
                     << " duplicate=" << duplicated_frames << '\n';
                gst_object_unref(rate);
            }
        }
    }

    void write_fault_diagnostics(const sr::fedora::RecordingFault& fault, std::string_view source_name,
                                 std::string_view detail) const {
        const std::lock_guard lock{pipeline_memory_diagnostics_mutex};
        std::ofstream file(sr::fedora::recording_diagnostics_path(partial_path_), std::ios::app);
        if (!file) return;
        file << "FAULT\nkind=" << fault.diagnostic_name << '\n'
             << "source=" << source_name << '\n'
             << "detail=" << detail << '\n';
    }

    void ensure_recording_commit_poll() {
        if (!recording_commit_poll_timer_)
            recording_commit_poll_timer_ = g_timeout_add(50, poll_recording_commit_results, this);
    }

    void enqueue_session_manifest_start() {
        if (!recording_commit_worker_.enqueue_session_begin(
                recording_commit_session_id_, partial_path_)) {
            g_warning("Recording commit queue is full; initial session manifest was not queued");
            return;
        }
        ensure_recording_commit_poll();
    }

    static gboolean poll_recording_commit_results(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        for (const auto& result : self->recording_commit_worker_.take_results()) {
            if (result.kind == sr::fedora::RecordingCommitResult::Kind::Session &&
                result.session_id == self->voice_backup_session_id_) {
                self->voice_backup_commit_pending_ = false;
                if (!result.success)
                    g_warning("Independent microphone archive finalization failed: %s",
                              result.error.c_str());
                else
                    g_message("Independent microphone archive finalized%s",
                              result.completed_requested ? "" : " as a partial recording");
                if (!self->recording_ && !self->storage_finalize_pending_)
                    self->set_controls(false);
                continue;
            }
            if (result.kind != sr::fedora::RecordingCommitResult::Kind::Session) {
                if (!result.success)
                    g_warning("Recording commit worker could not update session data: %s",
                              result.error.c_str());
                continue;
            }
            if (result.session_id != self->recording_commit_session_id_) continue;
            self->storage_finalize_pending_ = false;
            if (!self->voice_backup_active_ && !self->voice_backup_commit_pending_)
                self->set_controls(false);
            const auto name = result.has_finalized_segments
                ? sr::fedora::recording_display_name(result.location_pattern)
                : sr::fedora::recording_partial_display_name(result.location_pattern);
            if (result.completed_requested && result.success) {
                self->set_status(result.has_finalized_segments
                    ? std::format("Saved recording segments: {}{}", name,
                        self->voice_backup_active_ || self->voice_backup_commit_pending_
                            ? " · microphone archive is finalizing" : "")
                    : "The recording stopped before any segment was written.");
            } else if (result.success) {
                const auto detail = self->pending_recording_failure_message_.empty()
                    ? std::string{"Recording stopped."}
                    : self->pending_recording_failure_message_;
                self->set_status(result.has_finalized_segments
                    ? std::format("{} Finalized segments preserved as {}.", detail, name)
                    : detail);
            } else {
                const auto detail = result.error.empty()
                    ? std::string{"Recording finalization did not complete."}
                    : result.error;
                self->set_status(result.has_finalized_segments
                    ? std::format("{} Finalized segments remain available as {}.", detail, name)
                    : detail);
            }
            self->pending_recording_failure_message_.clear();
        }
        if (!self->recording_commit_worker_.has_pending_work()) {
            self->recording_commit_poll_timer_ = 0;
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    void handle_closed_segment_message(const GstStructure* structure) {
        if (!structure || !recording_) return;
        const gchar* location = gst_structure_get_string(structure, "location");
        if (!location) return;
        const std::filesystem::path partial_segment{location};
        if (!sr::fedora::is_recording_segment_path(partial_path_, partial_segment)) {
            g_warning("Ignoring splitmuxsink closed-fragment message outside this recording session");
            return;
        }
        if (!recording_commit_worker_.enqueue_fragment(
                recording_commit_session_id_, partial_path_, partial_segment)) {
            g_warning("Recording commit queue is full; leaving closed fragment for session recovery");
            return;
        }
        ensure_recording_commit_poll();
    }

    static gboolean check_disk_space(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        std::error_code error;
        const auto space = std::filesystem::space(std::filesystem::path(self->partial_path_).parent_path(), error);
        const auto state = sr::fedora::disk_space_state(!error, space.available);
        if (state == sr::fedora::DiskSpaceState::low) {
            self->set_status("Less than 500 MB free — stopping safely to protect the recording.");
            on_stop(nullptr, self);
            return G_SOURCE_REMOVE;
        }
        if (state == sr::fedora::DiskSpaceState::unavailable) {
            self->set_status("Could not verify free space — stopping safely to protect the recording.");
            on_stop(nullptr, self);
            return G_SOURCE_REMOVE;
        }
        return self->recording_ ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
    }

    static gboolean check_power_state(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->recording_) return G_SOURCE_REMOVE;
        const auto updated = self->profile();
        if (updated.on_ac == self->active_profile_.on_ac) return G_SOURCE_CONTINUE;

        // The active portal stream keeps its negotiated resolution/FPS to avoid
        // an MP4 discontinuity. The encoder bitrate is mutable, so efficiency
        // mode immediately applies the battery cap; the next session receives
        // the full negotiated battery profile including 15 FPS.
        if (!updated.high_quality && self->pipeline_ && self->active_encoder_) {
            if (GstElement* encoder = gst_bin_get_by_name(GST_BIN(self->pipeline_), "video_encoder")) {
                int bitrate = self->active_encoder_->hardware
                    ? updated.bitrate_kbps : updated.bitrate_kbps * 1000;
                if (self->active_encoder_->hevc) bitrate = bitrate * 4 / 5;
                g_object_set(encoder, "bitrate", bitrate, nullptr);
                gst_object_unref(encoder);
            }
        }
        self->active_profile_ = updated;
        self->write_diagnostics("POWER_CHANGE", updated,
                                self->active_encoder_.value_or(EncoderChoice{}),
                                self->active_system_audio_, self->active_microphone_,
                                self->active_camera_);
        if (!self->audio_only_recording_) {
            self->set_status(std::format("Power changed to {}; active encoder bitrate is now {} Mbps.",
                updated.on_ac ? "AC" : "battery", updated.bitrate_kbps / 1000));
        }
        return G_SOURCE_CONTINUE;
    }

    static gboolean on_bus_message(GstBus*, GstMessage* message, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT) {
            const GstStructure* structure = gst_message_get_structure(message);
            if (structure && gst_structure_has_name(structure, "splitmuxsink-fragment-closed"))
                self->handle_closed_segment_message(structure);
            return G_SOURCE_CONTINUE;
        }
        switch (GST_MESSAGE_TYPE(message)) {
            case GST_MESSAGE_EOS:
                self->bus_watch_ = 0;
                self->finish_recording(true);
                return G_SOURCE_REMOVE;
            case GST_MESSAGE_ERROR: {
                GError* error = nullptr;
                gchar* debug = nullptr;
                gst_message_parse_error(message, &error, &debug);
                const auto* source = GST_OBJECT_NAME(GST_MESSAGE_SRC(message));
                const auto source_name = std::string{source ? source : "unknown"};
                const auto fault = sr::fedora::classify_recording_fault(source_name);
                const auto detail = std::string{error ? error->message : "unknown error"};
                const bool retry_software_camera_composition = !self->stopping_ &&
                    sr::fedora::should_retry_software_camera_compositor(
                        self->active_va_camera_compositor_,
                        self->encoded_frames_.load(std::memory_order_relaxed),
                        source_name);
                if (retry_software_camera_composition) {
                    self->write_fault_diagnostics(fault, source_name, detail);
                    g_warning("VA camera composition failed before encoded output; retrying software composition error=%s debug=%s",
                              detail.c_str(), debug ? debug : "unavailable");
                    g_clear_error(&error);
                    g_free(debug);
                    self->bus_watch_ = 0;
                    self->recording_ = false;
                    self->cleanup_pipeline(false);
                    self->active_va_camera_compositor_ = false;
                    self->va_camera_compositor_fell_back_ = true;
                    self->set_status("GPU camera composition failed before encoding; retrying software composition.");
                    if (!self->start_pipeline(self->active_candidate_index_, true)) {
                        self->close_session();
                        self->set_controls(false);
                    }
                    return G_SOURCE_REMOVE;
                }
                const bool retry_without_dmabuf = !self->stopping_ &&
                    sr::fedora::should_retry_without_pipewire_dmabuf(
                        self->active_pipewire_dmabuf_probe_,
                        self->encoded_frames_.load(std::memory_order_relaxed),
                        source_name);
                if (retry_without_dmabuf) {
                    self->write_fault_diagnostics(fault, source_name, detail);
                    auto probe_detail = detail;
                    if (debug) probe_detail += std::format(" | {}", debug);
                    g_warning("PipeWire DMA-BUF path failed before encoded output; retrying normal capture caps error=%s debug=%s",
                              detail.c_str(), debug ? debug : "unavailable");
                    g_clear_error(&error);
                    g_free(debug);
                    self->bus_watch_ = 0;
                    self->recording_ = false;
                    self->cleanup_pipeline(false);
                    self->active_pipewire_dmabuf_probe_ = false;
                    self->pipewire_dmabuf_probe_enabled_ = false;
                    self->pipewire_dmabuf_probe_fell_back_ = true;
                    self->pipewire_dmabuf_probe_fallback_reason_ =
                        std::format("runtime-fault-source-{}", source_name);
                    self->pipewire_dmabuf_probe_fallback_detail_ =
                        diagnostic_single_line(probe_detail);
                    self->set_status("DMA-BUF capture failed before encoding; retrying normal PipeWire memory negotiation.");
                    if (!self->start_pipeline(self->active_candidate_index_, true)) {
                        self->close_session();
                        self->set_controls(false);
                    }
                    return G_SOURCE_REMOVE;
                }
                const auto retry_encoder = source_name == "video_encoder" && !self->stopping_ &&
                    sr::fedora::should_retry_encoder_startup(
                        self->encoded_frames_.load(std::memory_order_relaxed),
                        self->active_candidate_index_, self->active_candidate_count_);
                if (retry_encoder) {
                    const auto next_index = self->active_candidate_index_ + 1;
                    const auto failed_encoder = self->active_encoder_.value_or(EncoderChoice{}).name;
                    g_warning("encoder runtime startup failed encoder=%s error=%s debug=%s",
                              failed_encoder.c_str(), detail.c_str(), debug ? debug : "unavailable");
                    g_clear_error(&error);
                    g_free(debug);
                    self->bus_watch_ = 0;
                    self->recording_ = false;
                    self->cleanup_pipeline(false);
                    self->set_status(std::format("{} failed before the first frame; trying the next compatible encoder…", failed_encoder));
                    if (!self->start_pipeline(next_index, true)) {
                        self->close_session();
                        self->set_controls(false);
                    }
                    return G_SOURCE_REMOVE;
                }
                self->write_fault_diagnostics(fault, source_name, detail);
                g_clear_error(&error);
                g_free(debug);
                self->bus_watch_ = 0;
                self->finish_recording(false, fault.user_message);
                return G_SOURCE_REMOVE;
            }
            case GST_MESSAGE_QOS: {
                const auto* qos_source = GST_OBJECT_NAME(GST_MESSAGE_SRC(message));
                guint64 processed = 0;
                guint64 dropped = 0;
                gst_message_parse_qos_stats(message, nullptr, &processed, &dropped);
                if (!sr::fedora::should_count_recording_qos(qos_source ? qos_source : "unknown")) {
                    return G_SOURCE_CONTINUE;
                }
                self->qos_drops_.store(dropped, std::memory_order_relaxed);
                return G_SOURCE_CONTINUE;
            }
            default:
                return G_SOURCE_CONTINUE;
        }
    }

    static gboolean update_timer(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->recording_) return G_SOURCE_REMOVE;
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
            self->recording_clock_.elapsed(std::chrono::steady_clock::now()));
        gtk_label_set_text(self->time_label_, std::format("{:02}:{:02}:{:02}", seconds.count() / 3600, (seconds.count() / 60) % 60, seconds.count() % 60).c_str());
        gtk_label_set_text(self->telemetry_label_, sr::fedora::format_telemetry(self->telemetry_snapshot()).c_str());
#ifdef SR_HAVE_FFMPEG_STREAMING
        if (self->stream_publisher_ && !self->stream_failure_reported_ &&
            self->stream_publisher_->snapshot().failed) {
            self->stream_failure_reported_ = true;
            const auto detail = self->stream_publisher_->last_error();
            self->set_status(detail.empty()
                ? "YouTube RTMPS failed; local recording continues."
                : std::format("YouTube RTMPS failed; local recording continues: {}", detail));
        }
#endif
        return G_SOURCE_CONTINUE;
    }

    static gboolean update_voice_backup_timer(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->voice_backup_active_) {
            self->voice_backup_timer_ = 0;
            return G_SOURCE_REMOVE;
        }
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
            self->voice_backup_clock_.elapsed(std::chrono::steady_clock::now()));
        gtk_label_set_text(self->time_label_, std::format(
            "{:02}:{:02}:{:02}", seconds.count() / 3600,
            (seconds.count() / 60) % 60, seconds.count() % 60).c_str());
        return G_SOURCE_CONTINUE;
    }

    sr::fedora::TelemetrySnapshot telemetry_snapshot() const {
        sr::fedora::TelemetrySnapshot snapshot{
            captured_frames_.load(std::memory_order_relaxed),
            encoded_frames_.load(std::memory_order_relaxed),
            audio_buffers_.load(std::memory_order_relaxed),
            qos_drops_.load(std::memory_order_relaxed), {}, {}};
#ifdef SR_HAVE_FFMPEG_STREAMING
        const auto read_appsink = [&](const char* name, sr::fedora::AppSinkTelemetry& stats) {
            GstElement* element = pipeline_
                ? gst_bin_get_by_name(GST_BIN(pipeline_), name) : nullptr;
            if (!element) return;
            g_object_get(element,
                         "in", &stats.in,
                         "out", &stats.out,
                         "dropped", &stats.dropped,
                         "current-level-buffers", &stats.current_buffers,
                         "current-level-bytes", &stats.current_bytes,
                         "current-level-time", &stats.current_time_ns,
                         nullptr);
            gst_object_unref(element);
        };
        read_appsink("rtmp_video_sink", snapshot.cloud_video);
        read_appsink("rtmp_audio_sink", snapshot.cloud_audio);
#endif
        return snapshot;
    }

    static void on_captured_handoff(GstElement*, GstBuffer*, gpointer data) {
        static_cast<RecorderWindow*>(data)->captured_frames_.fetch_add(1, std::memory_order_relaxed);
    }

    static void on_encoded_handoff(GstElement*, GstBuffer*, gpointer data) {
        static_cast<RecorderWindow*>(data)->encoded_frames_.fetch_add(1, std::memory_order_relaxed);
    }

    static void on_audio_handoff(GstElement*, GstBuffer*, gpointer data) {
        static_cast<RecorderWindow*>(data)->audio_buffers_.fetch_add(1, std::memory_order_relaxed);
    }

    static GstFlowReturn on_rtmp_sample(GstAppSink* sink, gpointer data) {
#ifdef SR_HAVE_FFMPEG_STREAMING
        auto* self = static_cast<RecorderWindow*>(data);
        GstSample* sample = gst_app_sink_pull_sample(sink);
        if (!sample) return GST_FLOW_EOS;
        if (self->stream_publisher_) {
            const auto* name = GST_OBJECT_NAME(sink);
            const auto kind = g_strcmp0(name, "rtmp_video_sink") == 0
                ? sr::EncodedTrackKind::Video : sr::EncodedTrackKind::Audio;
            guint64 dropped_total = 0;
            g_object_get(sink, "dropped", &dropped_total, nullptr);
            auto& dropped_seen = kind == sr::EncodedTrackKind::Video
                ? self->rtmp_video_sink_dropped_seen_
                : self->rtmp_audio_sink_dropped_seen_;
            const auto previous_dropped = dropped_seen.exchange(
                dropped_total, std::memory_order_relaxed);
            const bool appsink_dropped = dropped_total > previous_dropped;
            bool request_keyframe = false;
            self->stream_publisher_->submit_sample(
                sample, kind, &request_keyframe, appsink_dropped);
            if (request_keyframe && kind == sr::EncodedTrackKind::Video)
                self->request_cloud_keyframe();
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
#else
        (void)data;
        if (GstSample* sample = gst_app_sink_pull_sample(sink)) gst_sample_unref(sample);
        return GST_FLOW_OK;
#endif
    }

#ifdef SR_HAVE_FFMPEG_STREAMING
    struct CloudKeyframeRequest {
        GstElement* encoder{};
        guint count{};
    };

    static gboolean send_cloud_keyframe_request(gpointer data) {
        std::unique_ptr<CloudKeyframeRequest> request{
            static_cast<CloudKeyframeRequest*>(data)};
        const gboolean accepted = gst_element_send_event(request->encoder,
            gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, request->count));
        if (!accepted)
            g_message("RTMPS recovery keyframe request was not handled by the active encoder");
        gst_object_unref(request->encoder);
        return G_SOURCE_REMOVE;
    }

    void request_cloud_keyframe() {
        if (!pipeline_) return;
        GstElement* encoder = gst_bin_get_by_name(GST_BIN(pipeline_), "video_encoder");
        if (!encoder) return;
        auto* request = new CloudKeyframeRequest{
            encoder, keyframe_request_count_.fetch_add(1, std::memory_order_relaxed) + 1};
        g_main_context_invoke(nullptr, send_cloud_keyframe_request, request);
    }
#endif

    static gboolean reap_stream_publishers(gpointer data) {
#ifdef SR_HAVE_FFMPEG_STREAMING
        auto* self = static_cast<RecorderWindow*>(data);
        for (auto publisher = self->retiring_publishers_.begin();
             publisher != self->retiring_publishers_.end();) {
            if (!(*publisher)->finished()) {
                ++publisher;
                continue;
            }
            if (!self->recording_) {
                const auto error = (*publisher)->last_error();
                self->set_status(error.empty()
                    ? "Local recording saved; RTMPS output finalized."
                    : std::format("Local recording saved; RTMPS ended with an error: {}", error));
            }
            publisher = self->retiring_publishers_.erase(publisher);
        }
        if (self->retiring_publishers_.empty()) {
            self->stream_reaper_timer_ = 0;
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
#else
        (void)data;
        return G_SOURCE_REMOVE;
#endif
    }

    static void on_pause(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (!self->pipeline_ && !self->voice_backup_pipeline_) return;
        if (!self->recording_clock_.paused()) {
            if (self->pipeline_) gst_element_set_state(self->pipeline_, GST_STATE_PAUSED);
            if (self->voice_backup_pipeline_)
                gst_element_set_state(self->voice_backup_pipeline_, GST_STATE_PAUSED);
            self->recording_clock_.pause(std::chrono::steady_clock::now());
            self->voice_backup_clock_.pause(std::chrono::steady_clock::now());
            gtk_button_set_label(self->pause_button_, "Resume");
            self->set_status("Recording paused");
        } else {
            self->recording_clock_.resume(std::chrono::steady_clock::now());
            if (self->pipeline_) gst_element_set_state(self->pipeline_, GST_STATE_PLAYING);
            if (self->voice_backup_pipeline_)
                gst_element_set_state(self->voice_backup_pipeline_, GST_STATE_PLAYING);
            self->voice_backup_clock_.resume(std::chrono::steady_clock::now());
            gtk_button_set_label(self->pause_button_, "Pause");
            self->set_status("Recording resumed");
        }
    }

    static void on_mute(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->muted_ = !self->muted_;
        if (self->pipeline_) {
            if (GstElement* volume = gst_bin_get_by_name(GST_BIN(self->pipeline_), "audio_volume")) {
                g_object_set(volume, "volume", self->muted_ ? 0.0 : 1.0, nullptr);
                gst_object_unref(volume);
            }
        }
        if (self->voice_backup_pipeline_) {
            if (GstElement* volume = gst_bin_get_by_name(
                    GST_BIN(self->voice_backup_pipeline_), "audio_volume")) {
                g_object_set(volume, "volume", self->muted_ ? 0.0 : 1.0, nullptr);
                gst_object_unref(volume);
            }
        }
        gtk_button_set_label(self->mute_button_, self->muted_ ? "Unmute" : "Mute");
    }

    static gboolean on_finalize_timeout(gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        self->finalization_timeout_ = 0;
        if (!self->stopping_) return G_SOURCE_REMOVE;
        g_warning("recording finalization timed out after %u seconds; preserving partial output",
                  kFinalizationTimeoutSeconds);
        self->finish_recording(false, self->audio_only_recording_
            ? "Voice archive finalization timed out." : "MP4 finalization timed out.");
        return G_SOURCE_REMOVE;
    }

    static void on_stop(GtkButton*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if ((!self->pipeline_ && !self->voice_backup_pipeline_) || self->stopping_) return;
        self->stopping_ = true;
        gtk_widget_set_sensitive(GTK_WIDGET(self->stop_button_), FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(self->pause_button_), FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(self->mute_button_), FALSE);
        self->set_status(self->audio_only_recording_ || !self->pipeline_
            ? "Finalizing voice archive…" : "Finalizing recording segments and voice backup…");
        if (self->voice_backup_pipeline_) self->request_voice_backup_stop();
        if (!self->pipeline_) return;
        if (!gst_element_send_event(self->pipeline_, gst_event_new_eos())) {
            g_warning("recording pipeline rejected EOS; preserving partial output");
            self->finish_recording(false, self->audio_only_recording_
                ? "Voice archive finalization could not start." : "MP4 finalization could not start.");
            return;
        }
        self->finalization_timeout_ = g_timeout_add_seconds(
            kFinalizationTimeoutSeconds, on_finalize_timeout, self);
    }

    void finish_recording(bool completed, std::string_view failure_message = {}) {
        const auto partial = partial_path_;
        const auto session_id = recording_commit_session_id_;
        if (voice_backup_active_ && (completed || stopping_))
            request_voice_backup_stop();
        write_stop_diagnostics(completed);
        // Set the GStreamer pipeline to NULL before touching the publisher so
        // all appsink callbacks have returned and cannot race its ownership.
        cleanup_pipeline(true, true);
#ifdef SR_HAVE_FFMPEG_STREAMING
        if (stream_publisher_) {
            if (completed) {
                stream_publisher_->finalize_async();
                retiring_publishers_.push_back(std::move(stream_publisher_));
                if (!stream_reaper_timer_)
                    stream_reaper_timer_ = g_timeout_add(250, reap_stream_publishers, this);
            } else {
                stream_publisher_->abort();
                stream_publisher_.reset();
            }
        }
#endif
        close_session();
        recording_ = false;
        stopping_ = false;
        gtk_label_set_text(time_label_, "00:00:00");
        pending_recording_failure_message_ = std::string{failure_message};
        storage_finalize_pending_ = true;
        set_controls(voice_backup_active_);
        if (voice_backup_active_ && !voice_backup_timer_)
            voice_backup_timer_ = g_timeout_add(250, update_voice_backup_timer, this);
        if (!recording_commit_worker_.enqueue_session_finish(
                session_id, partial, completed)) {
            storage_finalize_pending_ = false;
            set_controls(false);
            set_status("Storage finalization queue is full; partial recording files were preserved.");
        } else {
            set_status("Committing finalized recording segments…");
            ensure_recording_commit_poll();
        }
        audio_only_recording_ = false;
    }

    void cleanup_pipeline(bool close_remote_fd = true, bool preserve_publisher = false) {
        if (timer_) {
            g_source_remove(timer_);
            timer_ = 0;
        }
        if (disk_check_) {
            g_source_remove(disk_check_);
            disk_check_ = 0;
        }
        if (power_check_) {
            g_source_remove(power_check_);
            power_check_ = 0;
        }
        if (finalization_timeout_) {
            g_source_remove(finalization_timeout_);
            finalization_timeout_ = 0;
        }
        if (bus_watch_) {
            g_source_remove(bus_watch_);
            bus_watch_ = 0;
        }
        // The GTK paintable is owned by a sink in pipeline_. Destroy its
        // window before releasing the pipeline at the end of a recording.
        close_recording_camera_preview();
        if (pipeline_) {
            gst_element_set_state(pipeline_, GST_STATE_NULL);
            gst_object_unref(pipeline_);
            pipeline_ = nullptr;
        }
#ifdef SR_HAVE_FFMPEG_STREAMING
        if (!preserve_publisher && stream_publisher_) {
            stream_publisher_->abort();
            stream_publisher_.reset();
        }
#else
        (void)preserve_publisher;
#endif
        if (close_remote_fd && remote_fd_ >= 0) {
            close(remote_fd_);
            remote_fd_ = -1;
        }
    }

    void close_session() {
        if (session_) {
            xdp_session_close(session_);
            g_object_unref(session_);
            session_ = nullptr;
        }
    }

    static gboolean on_close(GtkWindow*, gpointer data) {
        auto* self = static_cast<RecorderWindow*>(data);
        if (self->recording_) {
            if (!self->stopping_) on_stop(nullptr, self);
            return TRUE;
        }
        return FALSE;
    }
};

void activate(GApplication* application, gpointer) {
    if (auto* existing = static_cast<RecorderWindow*>(g_object_get_data(G_OBJECT(application), "recorder-window"))) {
        existing->present();
        return;
    }
    auto* window = new RecorderWindow(ADW_APPLICATION(application));
    g_object_set_data_full(G_OBJECT(application), "recorder-window", window,
                           [](gpointer data) { delete static_cast<RecorderWindow*>(data); });
    window->present();
}

}  // namespace

int main(int argc, char** argv) {
    // GStreamer's shared registry can predate a newly installed Intel media
    // driver. Keep a recorder-owned registry so hardware codec discovery is
    // deterministic and never depends on an unrelated desktop app's cache.
    if (!g_getenv("GST_REGISTRY")) {
        const auto registry_dir = std::filesystem::path(g_get_user_cache_dir()) / "fedora-screen-recorder";
        std::error_code error;
        std::filesystem::create_directories(registry_dir, error);
        if (!error) {
            g_setenv("GST_REGISTRY", (registry_dir / "gstreamer-registry.bin").c_str(), FALSE);
        }
    }
    gst_init(&argc, &argv);
    gst_update_registry();
    const auto application_flags = g_getenv("SCREEN_RECORDER_UI_SMOKE")
        ? G_APPLICATION_NON_UNIQUE
        : G_APPLICATION_DEFAULT_FLAGS;
    auto* application = adw_application_new(kAppId, application_flags);
    g_signal_connect(application, "activate", G_CALLBACK(activate), nullptr);
    const int result = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return result;
}
