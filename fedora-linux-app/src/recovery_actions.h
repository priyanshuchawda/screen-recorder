#pragma once

#include <algorithm>
#include <filesystem>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace sr::fedora {

enum class OrphanInspection { UnfinishedFile, Missing, Invalid, Failed };
enum class DeleteOrphanResult { ConfirmationRequired, Deleted, Missing, Invalid, Failed };

inline bool is_partial_recording_path(const std::filesystem::path& path) {
    const auto value = path.filename().string();
    constexpr std::string_view video_suffix = ".partial.mp4";
    constexpr std::string_view audio_suffix = ".partial.mka";
    return (value.size() > video_suffix.size() && value.ends_with(video_suffix)) ||
           (value.size() > audio_suffix.size() && value.ends_with(audio_suffix));
}

inline OrphanInspection inspect_orphan_partial(const std::filesystem::path& partial) {
    if (!is_partial_recording_path(partial)) return OrphanInspection::Invalid;

    std::error_code error;
    const auto status = std::filesystem::symlink_status(partial, error);
    if (error == std::errc::no_such_file_or_directory ||
        status.type() == std::filesystem::file_type::not_found) {
        return OrphanInspection::Missing;
    }
    if (error) return OrphanInspection::Failed;
    if (!std::filesystem::is_regular_file(status)) return OrphanInspection::Invalid;
    return OrphanInspection::UnfinishedFile;
}

inline std::filesystem::path diagnostics_path_for_partial_segment(
    const std::filesystem::path& partial) {
    auto value = partial.string();
    const auto suffix = value.ends_with(".partial.mp4") ? std::string_view{".partial.mp4"}
                      : value.ends_with(".partial.mka") ? std::string_view{".partial.mka"}
                                                        : std::string_view{};
    if (!suffix.empty()) {
        const auto suffix_start = value.size() - suffix.size();
        const auto dash = value.rfind('-', suffix_start);
        if (dash != std::string::npos && dash + 1 < suffix_start) {
            const std::string_view digits{value.data() + dash + 1, suffix_start - dash - 1};
            if (digits.size() >= 5 && std::all_of(digits.begin(), digits.end(),
                    [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
                value.erase(dash, suffix_start - dash);
            }
        }
    }
    return value + ".diagnostics.txt";
}

inline bool is_segmented_partial(const std::filesystem::path& partial) {
    const auto value = partial.filename().string();
    const auto suffix = value.ends_with(".partial.mp4") ? std::string_view{".partial.mp4"}
                      : value.ends_with(".partial.mka") ? std::string_view{".partial.mka"}
                                                        : std::string_view{};
    if (suffix.empty()) return false;
    const auto suffix_start = value.size() - suffix.size();
    const auto dash = value.rfind('-', suffix_start);
    if (dash == std::string::npos || dash + 1 >= suffix_start) return false;
    const std::string_view digits{value.data() + dash + 1, suffix_start - dash - 1};
    return digits.size() >= 5 && std::all_of(digits.begin(), digits.end(),
        [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

inline bool is_first_partial_segment(const std::filesystem::path& partial) {
    if (!is_segmented_partial(partial)) return false;
    const auto value = partial.filename().string();
    const auto suffix_start = value.ends_with(".partial.mp4")
        ? value.size() - std::string_view{".partial.mp4"}.size()
        : value.size() - std::string_view{".partial.mka"}.size();
    const auto dash = value.rfind('-', suffix_start);
    const std::string_view digits{value.data() + dash + 1, suffix_start - dash - 1};
    return std::all_of(digits.begin(), digits.end(), [](char ch) { return ch == '0'; });
}

inline std::vector<std::filesystem::path> related_partial_segments(
    const std::filesystem::path& partial, std::error_code& error) {
    const auto filename = partial.filename().string();
    const auto suffix = filename.ends_with(".partial.mp4") ? std::string_view{".partial.mp4"}
                      : filename.ends_with(".partial.mka") ? std::string_view{".partial.mka"}
                                                           : std::string_view{};
    if (suffix.empty()) { error.clear(); return {}; }
    const auto suffix_start = filename.size() - suffix.size();
    const auto dash = filename.rfind('-', suffix_start);
    if (dash == std::string::npos || dash + 1 >= suffix_start) {
        error.clear();
        return std::filesystem::is_regular_file(partial, error)
            ? std::vector<std::filesystem::path>{partial} : std::vector<std::filesystem::path>{};
    }
    const std::string_view digits{filename.data() + dash + 1, suffix_start - dash - 1};
    if (digits.size() < 5 || !std::all_of(digits.begin(), digits.end(),
            [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
        error.clear();
        return std::filesystem::is_regular_file(partial, error)
            ? std::vector<std::filesystem::path>{partial} : std::vector<std::filesystem::path>{};
    }
    const auto prefix = filename.substr(0, dash + 1);
    const auto parent = partial.parent_path().empty() ? std::filesystem::path{"."} : partial.parent_path();
    std::vector<std::filesystem::path> matches;
    for (std::filesystem::directory_iterator entry(parent, error), end;
         !error && entry != end; entry.increment(error)) {
        if (!entry->is_regular_file(error)) { if (error) break; continue; }
        const auto candidate = entry->path().filename().string();
        if (!candidate.starts_with(prefix) || !candidate.ends_with(suffix) ||
            candidate.size() < prefix.size() + suffix.size()) continue;
        const std::string_view candidate_digits{candidate.data() + prefix.size(),
            candidate.size() - prefix.size() - suffix.size()};
        if (candidate_digits.size() >= 5 && std::all_of(candidate_digits.begin(), candidate_digits.end(),
                [](unsigned char ch) { return std::isdigit(ch) != 0; })) matches.push_back(entry->path());
    }
    std::sort(matches.begin(), matches.end());
    return matches;
}

inline DeleteOrphanResult delete_orphan_partial(
    const std::filesystem::path& partial, bool explicitly_confirmed = false) {
    const auto inspection = inspect_orphan_partial(partial);
    if (inspection == OrphanInspection::Missing) return DeleteOrphanResult::Missing;
    if (inspection == OrphanInspection::Invalid) return DeleteOrphanResult::Invalid;
    if (inspection == OrphanInspection::Failed) return DeleteOrphanResult::Failed;
    if (!explicitly_confirmed) return DeleteOrphanResult::ConfirmationRequired;

    std::error_code error;
    const auto matches = related_partial_segments(partial, error);
    if (error) return DeleteOrphanResult::Failed;
    bool removed = false;
    for (const auto& match : matches) {
        error.clear();
        removed = std::filesystem::remove(match, error) || removed;
        if (error) return DeleteOrphanResult::Failed;
    }
    if (!removed) return DeleteOrphanResult::Missing;

    // Diagnostics are useful evidence when the recording is kept. Once the
    // user confirms deletion of the recording, remove its sidecar as well.
    const auto diagnostics = diagnostics_path_for_partial_segment(partial);
    error.clear();
    std::filesystem::remove(diagnostics, error);
    return DeleteOrphanResult::Deleted;
}

}  // namespace sr::fedora
