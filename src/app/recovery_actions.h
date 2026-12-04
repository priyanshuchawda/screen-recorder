#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "storage/storage_manager.h"

namespace sr {

struct RecoveryActionResult {
    bool succeeded = false;
    DWORD error_code = 0;
    std::wstring final_path;
};

struct RecoveryInspectionResult {
    bool succeeded = false;
    bool regular_file = false;
    bool media_validated = false;
    uint64_t file_size_bytes = 0;
    DWORD error_code = 0;
};

namespace detail {

inline bool is_orphan_partial_path(const std::wstring& path) {
    constexpr wchar_t suffix[] = L".partial.mp4";
    constexpr size_t suffix_length = _countof(suffix) - 1;
    return path.size() > suffix_length &&
           _wcsicmp(path.c_str() + path.size() - suffix_length, suffix) == 0;
}

inline DWORD validate_partial_path_attributes(DWORD attributes) {
    if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError();
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return ERROR_INVALID_DATA;
    }
    return ERROR_SUCCESS;
}

} // namespace detail

inline RecoveryInspectionResult inspect_orphan_partial(
    const std::wstring& partial_path) {
    RecoveryInspectionResult result;

    if (!detail::is_orphan_partial_path(partial_path)) {
        result.error_code = ERROR_INVALID_NAME;
        return result;
    }

    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(partial_path.c_str(), GetFileExInfoStandard, &data)) {
        result.error_code = GetLastError();
        return result;
    }

    result.error_code = detail::validate_partial_path_attributes(data.dwFileAttributes);
    if (result.error_code != ERROR_SUCCESS) return result;

    result.succeeded = true;
    result.regular_file = true;
    result.file_size_bytes =
        (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    // Inspection only reports filesystem metadata; it does not parse or decode media.
    result.media_validated = false;
    return result;
}

// Media validation/repair is not implemented yet. Never promote an orphan
// merely by renaming it, and never replace a finalized recording.
inline RecoveryActionResult recover_orphan_partial(const std::wstring& partial_path) {
    RecoveryActionResult result;
    result.final_path = StorageManager::partialToFinal(partial_path);
    result.error_code = detail::is_orphan_partial_path(partial_path)
        ? ERROR_NOT_SUPPORTED
        : ERROR_INVALID_NAME;
    return result;
}

inline RecoveryActionResult delete_orphan_partial(
    const std::wstring& partial_path, bool explicitly_confirmed = false) {
    RecoveryActionResult result;

    if (!explicitly_confirmed) {
        result.error_code = ERROR_CANCELLED;
        return result;
    }

    if (!detail::is_orphan_partial_path(partial_path)) {
        result.error_code = ERROR_INVALID_NAME;
        return result;
    }

    // Open exclusively and keep the handle through delete disposition. This
    // prevents deleting a file that is still open for recording and avoids a
    // check-then-delete race. Reparse points are rejected, not followed.
    HANDLE file = CreateFileW(partial_path.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                              0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error_code = GetLastError();
        return result;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info)) {
        result.error_code = GetLastError();
        CloseHandle(file);
        return result;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        result.error_code = ERROR_INVALID_DATA;
        CloseHandle(file);
        return result;
    }

    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;
    if (!SetFileInformationByHandle(file, FileDispositionInfo,
                                    &disposition, sizeof(disposition))) {
        result.error_code = GetLastError();
        CloseHandle(file);
        return result;
    }

    CloseHandle(file);
    result.succeeded = true;
    return result;
}

} // namespace sr
