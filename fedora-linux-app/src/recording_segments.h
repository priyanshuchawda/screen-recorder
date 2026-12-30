#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <filesystem>
#include <fcntl.h>
#include <format>
#include <linux/fs.h>
#include <sstream>
#include <sys/syscall.h>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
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

inline std::filesystem::path finalized_location_pattern(
    const std::filesystem::path& partial_pattern) {
    auto value = partial_pattern.string();
    constexpr std::string_view mp4_suffix = ".partial.mp4";
    constexpr std::string_view mka_suffix = ".partial.mka";
    if (value.ends_with(mp4_suffix)) {
        value.replace(value.size() - mp4_suffix.size(), mp4_suffix.size(), ".mp4");
    } else if (value.ends_with(mka_suffix)) {
        value.replace(value.size() - mka_suffix.size(), mka_suffix.size(), ".mka");
    }
    return value;
}

inline std::filesystem::path recording_manifest_path(
    const std::filesystem::path& location_pattern) {
    auto value = location_pattern.filename().string();
    const auto marker = value.find("-%05d");
    if (marker != std::string::npos) value.erase(marker, 5);
    for (const auto suffix : {std::string_view{".partial.mp4"}, std::string_view{".partial.mka"},
                              std::string_view{".mp4"}, std::string_view{".mka"}}) {
        if (value.ends_with(suffix)) {
            value.erase(value.size() - suffix.size());
            break;
        }
    }
    return location_pattern.parent_path() / (value + ".session.manifest");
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
        const auto status = std::filesystem::symlink_status(location_pattern, error);
        if (!error && std::filesystem::is_regular_file(status)) return {location_pattern};
        return {};
    }
    const auto prefix = filename.substr(0, index);
    const auto suffix = filename.substr(index + kSegmentIndexPattern.size());
    std::vector<std::filesystem::path> result;
    const auto parent = location_pattern.parent_path().empty()
        ? std::filesystem::path{"."} : location_pattern.parent_path();
    for (std::filesystem::directory_iterator entry(parent, error), end;
         !error && entry != end; entry.increment(error)) {
        const auto status = entry->symlink_status(error);
        if (error) break;
        if (!std::filesystem::is_regular_file(status)) {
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

inline bool is_recording_segment_path(const std::filesystem::path& location_pattern,
                                      const std::filesystem::path& segment) {
    if (location_pattern.parent_path() != segment.parent_path()) return false;
    const auto pattern_name = location_pattern.filename().string();
    const auto marker = pattern_name.find(kSegmentIndexPattern);
    if (marker == std::string::npos) return segment.filename() == location_pattern.filename();
    const auto prefix = pattern_name.substr(0, marker);
    const auto suffix = pattern_name.substr(marker + kSegmentIndexPattern.size());
    const auto name = segment.filename().string();
    if (name.size() < prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix)) return false;
    const std::string_view digits{name.data() + prefix.size(), name.size() - prefix.size() - suffix.size()};
    return digits.size() >= 5 && std::all_of(digits.begin(), digits.end(),
        [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

inline bool finalize_recording_segment(const std::filesystem::path& partial,
                                       std::string* error_message = nullptr) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(partial, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        if (error_message) *error_message = error ? error.message() : "segment is not a regular file";
        return false;
    }
    if (std::filesystem::file_size(partial, error) == 0 || error) {
        if (error_message) *error_message = error ? error.message() : "segment is empty";
        return false;
    }
    const int segment_fd = open(partial.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (segment_fd < 0) {
        if (error_message) *error_message = std::error_code(errno, std::generic_category()).message();
        return false;
    }
    if (fsync(segment_fd) != 0) {
        const int saved_errno = errno;
        close(segment_fd);
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    if (close(segment_fd) != 0) {
        if (error_message) *error_message = std::error_code(errno, std::generic_category()).message();
        return false;
    }
    const auto final_path = finalized_segment_path(partial);
    const auto final_status = std::filesystem::symlink_status(final_path, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        if (error_message) *error_message = error.message();
        return false;
    }
    if (!error && final_status.type() != std::filesystem::file_type::not_found) {
        if (error_message) *error_message = "a finalized segment already exists";
        return false;
    }
    if (syscall(SYS_renameat2, AT_FDCWD, partial.c_str(), AT_FDCWD,
                final_path.c_str(), RENAME_NOREPLACE) != 0) {
        if (error_message) *error_message = std::error_code(errno, std::generic_category()).message();
        return false;
    }
    const auto parent = final_path.parent_path().empty()
        ? std::filesystem::path{"."} : final_path.parent_path();
    const int directory_fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0 || fsync(directory_fd) != 0) {
        const int saved_errno = errno;
        if (directory_fd >= 0) close(directory_fd);
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    close(directory_fd);
    return true;
}

inline bool write_recording_session_manifest(
    const std::filesystem::path& location_pattern, std::string_view state,
    const std::vector<std::filesystem::path>& finalized_segments,
    std::string* error_message = nullptr) {
    const auto manifest = recording_manifest_path(location_pattern);
    auto temporary = manifest;
    static std::atomic_uint64_t temporary_sequence{};
    temporary += std::format(".tmp.{}.{}", getpid(),
        temporary_sequence.fetch_add(1, std::memory_order_relaxed));
    std::ostringstream content;
    content << "version=1\nstate=" << state << '\n';
    for (const auto& segment : finalized_segments)
        content << "segment=" << segment.filename().string() << '\n';
    const auto data = content.str();
    const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (error_message) *error_message = std::error_code(errno, std::generic_category()).message();
        return false;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto written = write(fd, data.data() + offset, data.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            const int saved_errno = written < 0 ? errno : EIO;
            close(fd);
            unlink(temporary.c_str());
            if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (fsync(fd) != 0) {
        const int saved_errno = errno;
        close(fd);
        unlink(temporary.c_str());
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    if (close(fd) != 0) {
        const int saved_errno = errno;
        unlink(temporary.c_str());
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    if (rename(temporary.c_str(), manifest.c_str()) != 0) {
        const int saved_errno = errno;
        unlink(temporary.c_str());
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    const auto parent = manifest.parent_path().empty() ? std::filesystem::path{"."} : manifest.parent_path();
    const int directory_fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0 || fsync(directory_fd) != 0) {
        const int saved_errno = errno;
        if (directory_fd >= 0) close(directory_fd);
        if (error_message) *error_message = std::error_code(saved_errno, std::generic_category()).message();
        return false;
    }
    close(directory_fd);
    return true;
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
        const auto status = std::filesystem::symlink_status(final_path, error);
        if ((error && error != std::errc::no_such_file_or_directory) ||
            (!error && status.type() != std::filesystem::file_type::not_found)) {
            if (error_message) *error_message = error ? error.message() : "a finalized segment already exists";
            return false;
        }
        error.clear();
    }
    for (const auto& segment : segments) {
        std::string detail;
        if (!finalize_recording_segment(segment, &detail)) {
            if (error_message) *error_message = detail;
            return false;
        }
    }
    return true;
}

}  // namespace sr::fedora
