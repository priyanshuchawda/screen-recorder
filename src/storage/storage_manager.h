#pragma once
// storage_manager.h — Manages output directory, unique filenames, disk space, and file locking

#include <windows.h>
#include <shlobj.h>
#include <expected>
#include <string>
#include <filesystem>
#include <system_error>
#include <ctime>
#include <cstdio>
#include <functional>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include "utils/logging.h"

namespace sr {

using DiskSpaceLowCallback = std::function<void()>;

class StorageManager {
public:
    StorageManager() {
        resolveDefaultDirectory();
    }

    ~StorageManager() {
        stopDiskSpacePolling();
    }

    // Resolve default output directory: %USERPROFILE%\Videos\Recordings
    bool resolveDefaultDirectory() {
        wchar_t* videos_path = nullptr;
        HRESULT hr = SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos_path);
        if (SUCCEEDED(hr) && videos_path) {
            output_dir_ = std::wstring(videos_path) + L"\\Recordings";
            CoTaskMemFree(videos_path);
        } else {
            // Fallback
            wchar_t profile[MAX_PATH];
            if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH)) {
                output_dir_ = std::wstring(profile) + L"\\Videos\\Recordings";
            } else {
                output_dir_ = L"C:\\Recordings";
            }
        }

        // Create directory if missing
        std::error_code ec;
        std::filesystem::create_directories(output_dir_, ec);
        if (ec) {
            SR_LOG_ERROR(L"Failed to create output dir: %s", output_dir_.c_str());
            return false;
        }
        SR_LOG_INFO(L"Output directory: %s", output_dir_.c_str());
        return true;
    }

    // Set custom output directory (validates and creates if needed)
    [[nodiscard]] std::expected<void, std::error_code> setOutputDirectory(
        const std::wstring& path) {
        if (path.empty()) {
            const auto error = std::make_error_code(std::errc::invalid_argument);
            SR_LOG_ERROR(L"Cannot set an empty output directory (error=%d)", error.value());
            return std::unexpected(error);
        }

        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        if (ec) {
            SR_LOG_ERROR(L"Cannot set output dir: %s (error=%d)", path.c_str(), ec.value());
            return std::unexpected(ec);
        }
        output_dir_ = path;
        SR_LOG_INFO(L"Output directory changed to: %s", output_dir_.c_str());
        return {};
    }

    // Generate unique filename: ScreenRec_YYYY-MM-DD_HH-mm-ss[_NNN].partial.mp4
    std::wstring generateFilename() const {
        std::time_t now = std::time(nullptr);
        std::tm tm_buf{};
        localtime_s(&tm_buf, &now);

        wchar_t ts[64];
        wcsftime(ts, _countof(ts), L"ScreenRec_%Y-%m-%d_%H-%M-%S", &tm_buf);

        std::wstring base = output_dir_ + L"\\" + ts;

        // Check for conflicts and add suffix if needed
        std::wstring partial = base + L".partial.mp4";
        std::wstring final_name = base + L".mp4";

        int suffix = 0;
        while (std::filesystem::exists(partial) || std::filesystem::exists(final_name)) {
            suffix++;
            wchar_t suffix_str[16];
            _snwprintf_s(suffix_str, _countof(suffix_str), _TRUNCATE, L"_%03d", suffix);
            partial = base + suffix_str + L".partial.mp4";
            final_name = base + suffix_str + L".mp4";
        }

        return partial;
    }

    // Get final path from partial path (remove ".partial" from name)
    static std::wstring partialToFinal(const std::wstring& partial_path) {
        std::wstring result = partial_path;
        size_t pos = result.rfind(L".partial.mp4");
        if (pos != std::wstring::npos && pos + 12 == result.size()) {
            result.replace(pos, 12, L".mp4");
        }
        return result;
    }

    // Check available disk space in bytes
    uint64_t getFreeDiskSpace() const {
        ULARGE_INTEGER free_bytes{};
        if (GetDiskFreeSpaceExW(output_dir_.c_str(), &free_bytes, nullptr, nullptr)) {
            return free_bytes.QuadPart;
        }
        return 0;
    }

    // Check if disk space is critically low (< threshold_bytes, default 500 MB)
    bool isDiskSpaceLow(uint64_t threshold_bytes = 500ULL * 1024 * 1024) const {
        return getFreeDiskSpace() < threshold_bytes;
    }

    // Scan for orphaned .partial.mp4 files
    std::vector<std::wstring> findOrphanedFiles() const {
        std::vector<std::wstring> orphans;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(output_dir_, ec)) {
            if (entry.is_regular_file()) {
                auto name = entry.path().filename().wstring();
                if (name.size() > 12 && name.substr(name.size() - 12) == L".partial.mp4") {
                    orphans.push_back(entry.path().wstring());
                }
            }
        }
        return orphans;
    }

    const std::wstring& outputDirectory() const { return output_dir_; }

    // -----------------------------------------------------------------------
    // T028 — Async disk space polling
    // Fires callback on main thread (or poll thread) when free space < threshold.
    // interval_ms: polling interval (default 10000 ms — disk space changes slowly)
    // threshold_bytes: low-disk threshold (default 500 MB; configurable for tests)
    // -----------------------------------------------------------------------
    void startDiskSpacePolling(DiskSpaceLowCallback callback,
                               std::chrono::milliseconds interval = std::chrono::milliseconds(10000),
                               uint64_t threshold_bytes = 500ULL * 1024 * 1024)
    {
        stopDiskSpacePolling(); // stop any existing poll thread
        auto state = std::make_shared<DiskPollState>();
        state->callback = std::move(callback);
        state->worker = std::thread([this, state, interval, threshold_bytes]() {
            {
                std::unique_lock wait_lock(state->wait_mutex);
                state->wait_cv.wait(wait_lock, [&state] {
                    return state->worker_published ||
                           !state->running.load(std::memory_order_acquire);
                });
            }
            while (state->running.load(std::memory_order_acquire)) {
                if (state->callback && isDiskSpaceLow(threshold_bytes)) {
                    SR_LOG_WARN(L"Disk space low! Free: %llu MB",
                                getFreeDiskSpace() / (1024 * 1024));
                    state->callback();
                    // A low-disk callback may stop and detach this worker.
                    // Do not access StorageManager again after that callback.
                    if (!state->running.load(std::memory_order_acquire)) return;
                }

                const auto deadline = std::chrono::steady_clock::now() + interval;
                std::unique_lock wait_lock(state->wait_mutex);
                state->wait_cv.wait_until(wait_lock, deadline, [&state] {
                    return !state->running.load(std::memory_order_acquire);
                });
            }
        });
        {
            std::lock_guard state_lock(poll_state_mutex_);
            poll_state_ = state;
        }
        {
            std::lock_guard wait_lock(state->wait_mutex);
            state->worker_published = true;
        }
        state->wait_cv.notify_all();
    }

    void stopDiskSpacePolling() {
        std::shared_ptr<DiskPollState> state;
        {
            std::lock_guard state_lock(poll_state_mutex_);
            state = poll_state_;
        }
        if (!state) return;

        {
            // Pair the predicate update with the wait mutex so Stop cannot
            // notify between the wait predicate check and blocking.
            std::lock_guard wait_lock(state->wait_mutex);
            state->running.store(false, std::memory_order_release);
        }
        state->wait_cv.notify_all();

        std::thread worker_to_join;
        {
            std::lock_guard thread_lock(state->thread_mutex);
            if (state->worker.joinable()) {
                if (state->worker.get_id() == std::this_thread::get_id()) {
                    // Re-entrant Stop runs on this worker. The shared state
                    // remains alive until the callback returns and the worker
                    // exits; the detached handle cannot race a concurrent join.
                    state->worker.detach();
                } else {
                    worker_to_join = std::move(state->worker);
                }
            }
        }
        if (worker_to_join.joinable()) worker_to_join.join();

        std::lock_guard state_lock(poll_state_mutex_);
        if (poll_state_ == state) poll_state_.reset();
    }

private:
    struct DiskPollState {
        std::atomic<bool> running{true};
        std::mutex wait_mutex;
        std::condition_variable wait_cv;
        std::mutex thread_mutex;
        std::thread worker;
        bool worker_published = false;
        DiskSpaceLowCallback callback;
    };

    std::wstring output_dir_;

    // T028 — polling state
    std::mutex poll_state_mutex_;
    std::shared_ptr<DiskPollState> poll_state_;
};

} // namespace sr
