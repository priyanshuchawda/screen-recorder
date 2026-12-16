#pragma once

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sr {

class TranscriptionJob {
public:
    enum class Outcome : uint8_t { NotStarted, Running, Completed, Failed, Cancelled };
    using Status = std::function<void(const std::wstring&)>;

    ~TranscriptionJob();
    TranscriptionJob(const TranscriptionJob&) = delete;
    TranscriptionJob& operator=(const TranscriptionJob&) = delete;
    explicit TranscriptionJob(
        std::chrono::milliseconds worker_startup_timeout = std::chrono::minutes(15)) noexcept
        : worker_startup_timeout_(worker_startup_timeout) {}

    bool start(const std::filesystem::path& audio_path, Status status);
    bool retry_last(Status status);
    bool retry_available() const noexcept;
    void cancel() noexcept;
    void shutdown() noexcept;
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    Outcome outcome() const noexcept { return outcome_.load(std::memory_order_acquire); }
    bool wait_for(std::chrono::milliseconds timeout) const noexcept;

private:
    void run(std::filesystem::path audio_path, Status status);
    static std::wstring environment(const wchar_t* name);

    std::thread thread_;
    mutable std::mutex mutex_;
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_requested_{false};
    std::atomic<Outcome> outcome_{Outcome::NotStarted};
    std::filesystem::path last_audio_path_;
    const std::chrono::milliseconds worker_startup_timeout_;
};

} // namespace sr
