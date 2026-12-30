#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace sr::fedora {

inline constexpr std::string_view kSegmentIndexPattern = "%05d";

inline std::filesystem::path segmented_location_pattern(
    const std::filesystem::path& unsegmented_partial) {
    const auto value = unsegmented_partial.string();
    const auto suffix = value.ends_with(".partial.mp4") ? std::string_view{".partial.mp4"}
                      : value.ends_with(".partial.mka") ? std::string_view{".partial.mka"}
                                                        : std::string_view{};
    if (suffix.empty()) return unsegmented_partial;
    return value.substr(0, value.size() - suffix.size()) + "-%05d" + std::string{suffix};
}

inline std::filesystem::path finalized_segment_path(const std::filesystem::path& partial) {
    auto value = partial.string();
    constexpr std::string_view mp4_suffix = ".partial.mp4";
    constexpr std::string_view mka_suffix = ".partial.mka";
    if (value.ends_with(mp4_suffix)) {
        value.replace(value.size() - mp4_suffix.size(), mp4_suffix.size(), ".mp4");
    } else if (value.ends_with(mka_suffix)) {
        value.replace(value.size() - mka_suffix.size(), mka_suffix.size(), ".mka");
    }
    return value;
}

inline std::filesystem::path recording_diagnostics_path(
    const std::filesystem::path& location_pattern) {
    auto value = location_pattern.filename().string();
    constexpr std::string_view marker = "-%05d";
    const auto index = value.find(marker);
    if (index != std::string::npos) value.erase(index, marker.size());
    return location_pattern.parent_path() / (value + ".diagnostics.txt");
}

inline std::string recording_display_name(const std::filesystem::path& location_pattern) {
    auto value = finalized_segment_path(location_pattern).filename().string();
    constexpr std::string_view marker = "-%05d";
    const auto index = value.find(marker);
    if (index != std::string::npos) value.erase(index, marker.size());
    return value;
}

inline std::string recording_partial_display_name(const std::filesystem::path& location_pattern) {
    auto value = location_pattern.filename().string();
    constexpr std::string_view marker = "-%05d";
    const auto index = value.find(marker);
    if (index != std::string::npos) value.erase(index, marker.size());
    return value;
}

inline std::vector<std::filesystem::path> find_recording_segments(
    const std::filesystem::path& location_pattern, std::error_code& error) {
    const auto filename = location_pattern.filename().string();
    const auto index = filename.find(kSegmentIndexPattern);
    if (index == std::string::npos) {
        error.clear();
        if (std::filesystem::is_regular_file(location_pattern, error)) return {location_pattern};
        return {};
    }
    const auto prefix = filename.substr(0, index);
    const auto suffix = filename.substr(index + kSegmentIndexPattern.size());
    std::vector<std::filesystem::path> result;
    const auto parent = location_pattern.parent_path().empty()
        ? std::filesystem::path{"."} : location_pattern.parent_path();
    for (std::filesystem::directory_iterator entry(parent, error), end;
         !error && entry != end; entry.increment(error)) {
        if (!entry->is_regular_file(error)) {
            if (error) break;
            continue;
        }
        const auto candidate = entry->path().filename().string();
        if (candidate.size() < prefix.size() + suffix.size() ||
            !candidate.starts_with(prefix) || !candidate.ends_with(suffix)) continue;
        const auto digits = std::string_view{candidate}.substr(
            prefix.size(), candidate.size() - prefix.size() - suffix.size());
        if (digits.size() < 5 || !std::all_of(digits.begin(), digits.end(),
                [](unsigned char ch) { return std::isdigit(ch) != 0; })) continue;
        result.push_back(entry->path());
    }
    std::sort(result.begin(), result.end());
    return result;
}

inline bool recording_segments_exist(const std::filesystem::path& location_pattern) {
    std::error_code error;
    return !find_recording_segments(location_pattern, error).empty() && !error;
}

inline bool finalize_recording_segments(const std::filesystem::path& location_pattern,
                                        std::string* error_message = nullptr) {
    std::error_code error;
    const auto segments = find_recording_segments(location_pattern, error);
    if (error || segments.empty()) {
        if (error_message) *error_message = error ? error.message() : "no finalized recording segments found";
        return false;
    }
    for (const auto& segment : segments) {
        const auto final_path = finalized_segment_path(segment);
        if (std::filesystem::exists(final_path, error) || error) {
            if (error_message) *error_message = error ? error.message() : "a finalized segment already exists";
            return false;
        }
    }
    for (const auto& segment : segments) {
        std::filesystem::rename(segment, finalized_segment_path(segment), error);
        if (error) {
            if (error_message) *error_message = error.message();
            return false;
        }
    }
    return true;
}

}  // namespace sr::fedora
