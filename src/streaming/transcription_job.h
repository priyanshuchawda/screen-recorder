#pragma once

#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sr {

class TranscriptionJob {
public:
    using Status = std::function<void(const std::wstring&)>;

    ~TranscriptionJob();
    TranscriptionJob(const TranscriptionJob&) = delete;
    TranscriptionJob& operator=(const TranscriptionJob&) = delete;
    TranscriptionJob() = default;

    bool start(const std::filesystem::path& audio_path, Status status);
    void cancel() noexcept;
    void shutdown() noexcept;
    bool wait_for(std::chrono::milliseconds timeout) const noexcept;

private:
    void run(std::filesystem::path audio_path, Status status);
    static std::wstring environment(const wchar_t* name);

    std::thread thread_;
    std::mutex mutex_;
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_requested_{false};
};

} // namespace sr
