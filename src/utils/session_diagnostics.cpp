#include "utils/session_diagnostics.h"
#include "utils/logging.h"

#include <cstdio>
#include <filesystem>
#include <limits>
#include <sstream>
#include <system_error>

#include <windows.h>
#include <objbase.h>

namespace sr {

namespace {
std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}

std::string json_string(const std::wstring& value) {
    const auto bytes = utf8(value);
    std::string result = "\"";
    for (unsigned char ch : bytes) {
        switch (ch) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (ch < 0x20) {
                    constexpr char hex[] = "0123456789abcdef";
                    result += "\\u00";
                    result += hex[ch >> 4];
                    result += hex[ch & 0x0f];
                } else result += static_cast<char>(ch);
        }
    }
    result += '"';
    return result;
}

std::string json_string_ascii(const std::string& value) {
    std::string result = "\"";
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (ch < 0x20) {
                    constexpr char hex[] = "0123456789abcdef";
                    result += "\\u00";
                    result += hex[ch >> 4];
                    result += hex[ch & 0x0f];
                } else {
                    result += static_cast<char>(ch);
                }
        }
    }
    result += '"';
    return result;
}
}

std::wstring SessionDiagnostics::path_for_output(const std::wstring& output_path) {
    const std::filesystem::path output(output_path);
    const std::wstring filename = output.stem().wstring() + L".diagnostics.txt";
    return (output.parent_path() / L"_diagnostics" / filename).wstring();
}

std::wstring SessionDiagnostics::format_start_summary(const StartInfo& info) {
    wchar_t buf[2048]{};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"event=session_start build_commit=%s output=%s adapter=%s probed_encoder=%s "
                 L"encoder_mode=%s power=%s quality=%s profile=%ux%u@%ufps %ubps",
                 info.build_commit.empty() ? L"unknown" : info.build_commit.c_str(),
                 info.output_path.c_str(),
                 info.adapter_name.empty() ? L"unknown" : info.adapter_name.c_str(),
                 info.probed_encoder_name.empty() ? L"not available" : info.probed_encoder_name.c_str(),
                 info.encoder_mode.empty() ? L"unknown" : info.encoder_mode.c_str(),
                 info.power_state.empty() ? L"unknown" : info.power_state.c_str(),
                 info.high_quality ? L"HQ" : L"Base",
                 info.width,
                 info.height,
                 info.fps,
                 info.bitrate_bps);
    return buf;
}

namespace {
void append_power_json(std::ostringstream& json, const char* key,
                       const PowerStateSnapshot& power, bool comma) {
    json << "  \"" << key << "\": {\"source\": "
         << json_string(power_source_name(power.source))
         << ", \"energy_saver\": " << json_string(energy_saver_name(power.energy_saver))
         << ", \"provenance\": " << json_string(power_provenance_name(power.provenance))
         << ", \"reconciliation_provenance\": " << json_string(power_provenance_name(power.reconciliation_provenance))
         << ", \"api_sample_valid\": " << (power.api_sample_valid ? "true" : "false")
         << ", \"api_error\": " << power.api_error
         << ", \"battery_available\": " << (power.battery_available ? "true" : "false")
         << ", \"battery_percent_available\": " << (power.battery_percent_available ? "true" : "false")
         << ", \"battery_percent\": " << static_cast<unsigned>(power.battery_percent)
         << ", \"observed_qpc\": " << power.observed_qpc
         << ", \"last_valid_observation_qpc\": " << power.last_valid_observation_qpc
         << ", \"notification_to_observation_qpc\": " << power.notification_to_observation_qpc
         << ", \"active_scheme_guid\": " << json_string(power.active_scheme_guid)
         << ", \"scheme_error\": " << power.scheme_error
         << ", \"source_notification_registered\": " << (power.source_notification_registered ? "true" : "false")
         << ", \"saver_notification_registered\": " << (power.saver_notification_registered ? "true" : "false")
         << ", \"scheme_notification_registered\": " << (power.scheme_notification_registered ? "true" : "false")
         << ", \"notification_count\": " << power.notification_count
         << ", \"duplicate_notification_count\": " << power.duplicate_notification_count
         << ", \"notification_queue_dropped_count\": " << power.notification_queue_dropped_count
         << ", \"transition_history_dropped_count\": " << power.transition_history_dropped_count << "}"
         << (comma ? ",\n" : "\n");
}
}

std::wstring SessionDiagnostics::format_stop_summary(const StopInfo& info) {
    wchar_t buf[2048]{};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"event=session_stop status=%s encoder_mode_end=%s "
                 L"frames_captured=%u frames_encoded=%u frames_dropped=%u "
                 L"video_scheduled_frame_drops=%llu video_unsubmitted_frames=%llu "
                 L"capture_resize_failures=%u capture_texture_acquisition_failures=%u "
                 L"queue_drops=%u video_write_failures=%u video_samples_not_written=%llu video_queue_rejections=%llu "
                 L"video_sink_write_failures=%llu audio_queue_drops=%u "
                 L"audio_resampler_failures=%u audio_write_failures=%u audio_sample_preparation_failures=%llu audio_samples_not_written=%llu "
                 L"audio_queue_rejections=%llu audio_sink_write_failures=%llu "
                 L"writer_discarded_packets=%llu writer_invalid_sample_rejections=%llu writer_drain_timed_out=%u terminal_pipeline_failures=%u "
                 L"audio_source_start_failures=%u audio_mixer_dropped_packets=%llu "
                 L"audio_mixer_rejected_packets=%llu audio_mixer_late_packet_frames=%llu "
                 L"audio_mixer_high_water_packets=%llu "
                 L"audio_mixer_high_water_bytes=%llu audio_mixer_high_water_duration_100ns=%llu "
                 L"audio_packets=%u "
                 L"encoder_drain_complete=%u encoder_pending_inputs=%llu "
                 L"encoder_deferred_inputs_pending=%llu encoder_deferred_inputs_high_watermark=%llu "
                 L"encoder_inputs_offered=%llu encoder_inputs_accepted=%llu encoder_outputs_produced=%llu "
                 L"encoder_drain_samples=%llu "
                 L"encoder_inputs_not_accepted=%llu encoder_input_backpressure_attempts=%llu "
                 L"encoder_input_backpressure_timeouts=%llu "
                 L"encoder_input_backpressure_recoveries=%llu encoder_input_backpressure_cancellations=%llu "
                 L"encoder_input_backpressure_failures=%llu "
                 L"encoder_input_backpressure_max_wait_us=%llu encoder_input_backpressure_p95_wait_us=%llu "
                 L"encoder_input_errors=%llu "
                 L"encoder_inputs_deferred=%llu encoder_inputs_abandoned=%llu encoder_inputs_retried=%llu "
                 L"encoder_timestamp_errors=%llu encoder_input_preparation_errors=%llu "
                 L"encoder_output_errors=%llu encoder_scheduler_errors=%llu "
                 L"encoder_input_accounting_errors=%llu encoder_drain_ms=%llu finalize_ms=%llu "
                 L"diagnostic_log_dropped=%llu",
                 info.status.empty() ? L"unknown" : info.status.c_str(),
                 info.encoder_mode.empty() ? L"unknown" : info.encoder_mode.c_str(),
                 info.frames_captured,
                 info.frames_encoded,
                 info.frames_dropped,
                 static_cast<unsigned long long>(info.video_scheduled_frame_drops),
                 static_cast<unsigned long long>(info.video_unsubmitted_frames),
                 info.capture_resize_failures,
                 info.capture_texture_acquisition_failures,
                 info.queue_drops,
                 info.video_write_failures,
                 static_cast<unsigned long long>(info.video_samples_not_written),
                 static_cast<unsigned long long>(info.video_queue_rejections),
                 static_cast<unsigned long long>(info.video_sink_write_failures),
                 info.audio_queue_drops,
                 info.audio_resampler_failures,
                 info.audio_write_failures,
                 static_cast<unsigned long long>(info.audio_sample_preparation_failures),
                 static_cast<unsigned long long>(info.audio_samples_not_written),
                 static_cast<unsigned long long>(info.audio_queue_rejections),
                 static_cast<unsigned long long>(info.audio_sink_write_failures),
                 static_cast<unsigned long long>(info.writer_discarded_packets),
                 static_cast<unsigned long long>(info.writer_invalid_sample_rejections),
                 info.writer_drain_timed_out ? 1u : 0u,
                 info.terminal_pipeline_failures,
                 info.audio_source_start_failures,
                 static_cast<unsigned long long>(info.audio_mixer_dropped_packets),
                 static_cast<unsigned long long>(info.audio_mixer_rejected_packets),
                 static_cast<unsigned long long>(info.audio_mixer_late_packet_frames),
                 static_cast<unsigned long long>(info.audio_mixer_high_water_packets),
                 static_cast<unsigned long long>(info.audio_mixer_high_water_bytes),
                 static_cast<unsigned long long>(info.audio_mixer_high_water_duration_100ns),
                 info.audio_packets,
                 info.encoder_drain_complete ? 1u : 0u,
                 static_cast<unsigned long long>(info.encoder_pending_inputs),
                 static_cast<unsigned long long>(info.encoder_deferred_inputs_pending),
                 static_cast<unsigned long long>(info.encoder_deferred_inputs_high_watermark),
                 static_cast<unsigned long long>(info.encoder_inputs_offered),
                 static_cast<unsigned long long>(info.encoder_inputs_accepted),
                 static_cast<unsigned long long>(info.encoder_outputs_produced),
                 static_cast<unsigned long long>(info.encoder_drain_samples),
                 static_cast<unsigned long long>(info.encoder_inputs_not_accepted),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_attempts),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_timeouts),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_recoveries),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_cancellations),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_failures),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_max_wait_us),
                 static_cast<unsigned long long>(info.encoder_input_backpressure_p95_wait_us),
                 static_cast<unsigned long long>(info.encoder_input_errors),
                 static_cast<unsigned long long>(info.encoder_inputs_deferred),
                 static_cast<unsigned long long>(info.encoder_inputs_abandoned),
                 static_cast<unsigned long long>(info.encoder_inputs_retried),
                 static_cast<unsigned long long>(info.encoder_timestamp_errors),
                 static_cast<unsigned long long>(info.encoder_input_preparation_errors),
                 static_cast<unsigned long long>(info.encoder_output_errors),
                 static_cast<unsigned long long>(info.encoder_scheduler_errors),
                 static_cast<unsigned long long>(info.encoder_input_accounting_errors),
                 static_cast<unsigned long long>(info.encoder_drain_ms),
                 static_cast<unsigned long long>(info.finalize_ms),
                 static_cast<unsigned long long>(info.diagnostic_log_dropped));
    return buf;
}

bool SessionDiagnostics::open_for_output(const std::wstring& output_path) {
    path_ = path_for_output(output_path);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path_).parent_path(), ec);
    if (ec) {
        path_.clear();
        return false;
    }

    HANDLE file = CreateFileW(path_.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        path_.clear();
        return false;
    }
    CloseHandle(file);
    GUID session_guid{};
    if (SUCCEEDED(CoCreateGuid(&session_guid))) {
        wchar_t session_id[40]{};
        if (StringFromGUID2(session_guid, session_id, _countof(session_id)) > 0) {
            session_id_ = session_id;
        }
    }
    if (session_id_.empty()) session_id_ = L"unavailable";
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency)) qpc_frequency_ = frequency.QuadPart;
    set_persistent_log_path(path_, session_id_);
    append_line(L"event=diagnostics_open format=2");
    return true;
}

void SessionDiagnostics::write_start(const StartInfo& info) {
    power_state_at_start_ = info.power_state;
    power_snapshot_at_start_ = info.power_snapshot;
    append_line(format_start_summary(info));
    append_line(L"event=power_snapshot_start " + format_power_state_snapshot(info.power_snapshot));
    append_line(L"event=recording_configuration requested=" +
        std::to_wstring(info.requested_width) + L"x" + std::to_wstring(info.requested_height) +
        L"@" + std::to_wstring(info.requested_fps) + L"fps/" +
        std::to_wstring(info.requested_bitrate_bps) + L"bps effective=" +
        std::to_wstring(info.width) + L"x" + std::to_wstring(info.height) + L"@" +
        std::to_wstring(info.fps) + L"fps/" + std::to_wstring(info.bitrate_bps) + L"bps");
}

void SessionDiagnostics::write_stop(const StopInfo& info) {
    append_line(format_stop_summary(info));
}

void SessionDiagnostics::write_failure(const std::wstring& reason) {
    append_line(L"event=session_failure reason=" + (reason.empty() ? L"unknown" : reason));
}

void SessionDiagnostics::write_event(const std::wstring& event) {
    append_line(event.empty() ? L"event=unknown" : event);
}

bool SessionDiagnostics::write_recording_timing_sidecar(const RecordingTimingInfo& info) {
    if (path_.empty()) return false;
    std::filesystem::path sidecar(path_);
    sidecar.replace_extension(L".timing.json");
    std::ostringstream json;
    json << "{\n  \"schema_version\": 1,\n"
         << "  \"session_id\": " << json_string(session_id_) << ",\n"
         << "  \"timing\": {\"clock_anchor_qpc\": " << info.clock_anchor_qpc
         << ", \"clock_qpc_frequency\": " << info.clock_qpc_frequency
         << ", \"media_origin_session_pts\": " << info.media_origin_session_pts
         << ", \"media_stop_cutoff_pts\": " << info.media_stop_cutoff_pts << "},\n"
         << "  \"lifecycle\": {\"pause_intervals_qpc\": [";
    for (size_t i = 0; i < info.pause_intervals_qpc.size(); ++i) {
        if (i) json << ", ";
        json << "{\"start_qpc\": " << info.pause_intervals_qpc[i].first
             << ", \"end_qpc\": " << info.pause_intervals_qpc[i].second << "}";
    }
    json << "]},\n";
    append_power_json(json, "power_state_at_start", power_snapshot_at_start_, true);
    append_power_json(json, "power_state_at_end", info.power_snapshot_at_end, true);
    json << "  \"recording\": {\"mode\": " << json_string(info.encoder_mode)
         << ", \"power_state_at_start\": " << json_string(power_state_at_start_)
         << ", \"power_state_at_end\": " << json_string(info.power_state_at_end)
         << ", \"width\": " << info.width << ", \"height\": " << info.height
         << ", \"max_fps\": " << info.max_fps << ", \"bitrate_bps\": " << info.bitrate_bps
         << ", \"microphone_enabled\": " << (info.microphone_enabled ? "true" : "false")
         << ", \"loopback_enabled\": " << (info.loopback_enabled ? "true" : "false")
         << "},\n  \"build\": {\"commit\": " << json_string(info.build_commit)
         << ", \"working_tree\": " << json_string(info.build_tree)
         << ", \"configuration\": " << json_string(info.build_configuration) << "}\n}\n";
    const auto bytes = json.str();
    HANDLE file = CreateFileW(sidecar.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = bytes.size() <= MAXDWORD &&
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        static_cast<size_t>(written) == bytes.size();
    CloseHandle(file);
    if (ok) append_line(L"event=recording_timing_sidecar_written path=" + sidecar.wstring());
    return ok;
}

bool SessionDiagnostics::write_audio_path_trace_artifact(
    const std::vector<std::string>& records,
    const std::vector<TraceCategoryCount>& category_counts,
    uint32_t* error_code) const {
    if (error_code) *error_code = ERROR_SUCCESS;
    if (path_.empty()) {
        if (error_code) *error_code = ERROR_INVALID_NAME;
        return false;
    }

    uint64_t expected_records = 0;
    uint64_t recorded_records = 0;
    uint64_t dropped_records = 0;
    bool categories_complete = true;
    for (const auto& category : category_counts) {
        if (category.name.empty() ||
            expected_records > (std::numeric_limits<uint64_t>::max)() - category.expected ||
            recorded_records > (std::numeric_limits<uint64_t>::max)() - category.recorded ||
            dropped_records > (std::numeric_limits<uint64_t>::max)() - category.dropped ||
            category.recorded > (std::numeric_limits<uint64_t>::max)() - category.dropped) {
            if (error_code) *error_code = ERROR_ARITHMETIC_OVERFLOW;
            return false;
        }
        expected_records += category.expected;
        recorded_records += category.recorded;
        dropped_records += category.dropped;
        categories_complete = categories_complete &&
            category.expected == category.recorded + category.dropped;
    }

    std::ostringstream jsonl;
    jsonl << "{\"type\":\"summary\",\"schema_version\":1,\"session_id\":"
          << json_string(session_id_)
          << ",\"expected_records\":" << expected_records
          << ",\"recorded_records\":" << recorded_records
          << ",\"exported_records\":" << records.size()
          << ",\"dropped_records\":" << dropped_records
          << ",\"complete\":"
          << ((categories_complete && recorded_records == records.size() &&
               dropped_records == 0) ? "true" : "false")
          << ",\"categories\":[";
    for (size_t i = 0; i < category_counts.size(); ++i) {
        if (i) jsonl << ',';
        const auto& category = category_counts[i];
        jsonl << "{\"name\":" << json_string_ascii(category.name)
              << ",\"expected\":" << category.expected
              << ",\"recorded\":" << category.recorded
              << ",\"dropped\":" << category.dropped << '}';
    }
    jsonl << "]}\n";
    for (const auto& record : records) {
        if (record.empty() || record.front() != '{' || record.back() != '}' ||
            record.find_first_of("\r\n") != std::string::npos) {
            if (error_code) *error_code = ERROR_INVALID_DATA;
            return false;
        }
        jsonl << record << '\n';
    }

    std::filesystem::path artifact(path_);
    artifact.replace_extension(L".audio-path-trace.jsonl");
    std::filesystem::path temporary = artifact;
    temporary += L".tmp";
    const std::string bytes = jsonl.str();
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error_code) *error_code = GetLastError();
        return false;
    }

    size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        const DWORD request = static_cast<DWORD>((std::min)(
            bytes.size() - offset, static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + offset, request, &written, nullptr) || written != request) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok && !FlushFileBuffers(file)) ok = false;
    const DWORD write_error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temporary.c_str());
        if (error_code) *error_code = write_error;
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), artifact.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD move_error = GetLastError();
        DeleteFileW(temporary.c_str());
        if (error_code) *error_code = move_error;
        return false;
    }
    return true;
}

bool SessionDiagnostics::write_incident_trace_artifact(
    const std::vector<std::string>& records, uint64_t expected_records,
    uint64_t overwritten_records, uint64_t discarded_records,
    uint64_t microphone_overwritten_records, uint64_t loopback_overwritten_records,
    bool first_incident_captured,
    uint32_t* error_code) const {
    if (error_code) *error_code = ERROR_SUCCESS;
    if (path_.empty()) {
        if (error_code) *error_code = ERROR_INVALID_NAME;
        return false;
    }
    std::ostringstream jsonl;
    jsonl << "{\"type\":\"summary\",\"schema_version\":1,\"session_id\":"
          << json_string(session_id_) << ",\"expected_records\":" << expected_records
          << ",\"exported_records\":" << records.size()
          << ",\"overwritten_records\":" << overwritten_records
          << ",\"discarded_records\":" << discarded_records
          << ",\"audio_history_policy\":\"latest_events_per_source\""
          << ",\"microphone_history_capacity\":64"
          << ",\"loopback_history_capacity\":64"
          << ",\"microphone_overwritten_records\":" << microphone_overwritten_records
          << ",\"loopback_overwritten_records\":" << loopback_overwritten_records
          << ",\"first_incident_captured\":"
          << (first_incident_captured ? "true" : "false")
          << ",\"complete\":"
          << ((expected_records == records.size() + overwritten_records + discarded_records)
                ? "true" : "false")
          << "}\n";
    for (const auto& record : records) {
        if (record.empty() || record.front() != '{' || record.back() != '}' ||
            record.find_first_of("\r\n") != std::string::npos) {
            if (error_code) *error_code = ERROR_INVALID_DATA;
            return false;
        }
        jsonl << record << '\n';
    }

    std::filesystem::path artifact(path_);
    artifact.replace_extension(L".incident-trace.jsonl");
    std::filesystem::path temporary = artifact;
    temporary += L".tmp";
    const std::string bytes = jsonl.str();
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error_code) *error_code = GetLastError();
        return false;
    }
    size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        const DWORD request = static_cast<DWORD>((std::min)(
            bytes.size() - offset, static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + offset, request, &written, nullptr) || written != request) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok && !FlushFileBuffers(file)) ok = false;
    const DWORD write_error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temporary.c_str());
        if (error_code) *error_code = write_error;
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), artifact.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD move_error = GetLastError();
        DeleteFileW(temporary.c_str());
        if (error_code) *error_code = move_error;
        return false;
    }
    return true;
}

void SessionDiagnostics::append_line(const std::wstring& line) const {
    if (path_.empty()) return;
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    std::wstring correlated = line;
    correlated += L" session_id=";
    correlated += session_id_;
    correlated += L" event_qpc_ticks=";
    correlated += std::to_wstring(qpc.QuadPart);
    correlated += L" event_qpc_frequency=";
    correlated += std::to_wstring(qpc_frequency_);
    append_persistent_log_line(path_, correlated);
}

} // namespace sr
