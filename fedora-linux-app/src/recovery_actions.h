#pragma once

#include <filesystem>
#include <string_view>

namespace sr::fedora {

enum class OrphanInspection { UnfinishedFile, Missing, Invalid, Failed };
enum class DeleteOrphanResult { ConfirmationRequired, Deleted, Missing, Invalid, Failed };

inline bool is_partial_recording_path(const std::filesystem::path& path) {
    constexpr std::string_view suffix = ".partial.mp4";
    const auto value = path.filename().string();
    return value.size() > suffix.size() && value.ends_with(suffix);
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

inline DeleteOrphanResult delete_orphan_partial(
    const std::filesystem::path& partial, bool explicitly_confirmed = false) {
    const auto inspection = inspect_orphan_partial(partial);
    if (inspection == OrphanInspection::Missing) return DeleteOrphanResult::Missing;
    if (inspection == OrphanInspection::Invalid) return DeleteOrphanResult::Invalid;
    if (inspection == OrphanInspection::Failed) return DeleteOrphanResult::Failed;
    if (!explicitly_confirmed) return DeleteOrphanResult::ConfirmationRequired;

    std::error_code error;
    if (!std::filesystem::remove(partial, error)) {
        return error ? DeleteOrphanResult::Failed : DeleteOrphanResult::Missing;
    }

    // Diagnostics are useful evidence when the recording is kept. Once the
    // user confirms deletion of the recording, remove its sidecar as well.
    const auto diagnostics = std::filesystem::path(partial.string() + ".diagnostics.txt");
    error.clear();
    std::filesystem::remove(diagnostics, error);
    return DeleteOrphanResult::Deleted;
}

}  // namespace sr::fedora
