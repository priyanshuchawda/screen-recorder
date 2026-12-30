#pragma once

#include "recording_segments.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace sr::fedora {

struct RecordingCommitResult {
    enum class Kind { Begin, Fragment, Session } kind{Kind::Fragment};
    std::uint64_t session_id{};
    bool completed_requested{};
    bool success{};
    bool has_finalized_segments{};
    std::string error;
    std::filesystem::path location_pattern;
};

// Serializes durable file and manifest operations away from GTK's bus-watch
// thread. Fragment jobs stay ordered before their session-finish job.
class RecordingCommitWorker final {
public:
    static constexpr std::size_t kMaxQueuedJobs = 256;

    RecordingCommitWorker()
        : thread_([this](std::stop_token token) { run(token); }) {}

    ~RecordingCommitWorker() {
        stop();
    }

    void stop() noexcept {
        thread_.request_stop();
        changed_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    RecordingCommitWorker(const RecordingCommitWorker&) = delete;
    RecordingCommitWorker& operator=(const RecordingCommitWorker&) = delete;

    bool enqueue_fragment(std::uint64_t session_id,
                          std::filesystem::path location_pattern,
                          std::filesystem::path fragment) {
        Job job{RecordingCommitResult::Kind::Fragment, session_id,
                std::move(location_pattern), std::move(fragment), false};
        return enqueue(std::move(job));
    }

    bool enqueue_session_begin(std::uint64_t session_id,
                               std::filesystem::path location_pattern) {
        Job job{RecordingCommitResult::Kind::Begin, session_id,
                std::move(location_pattern), {}, false};
        return enqueue(std::move(job));
    }

    bool enqueue_session_finish(std::uint64_t session_id,
                                std::filesystem::path location_pattern,
                                bool completed) {
        Job job{RecordingCommitResult::Kind::Session, session_id,
                std::move(location_pattern), {}, completed};
        return enqueue(std::move(job));
    }

    std::vector<RecordingCommitResult> take_results() {
        std::lock_guard lock{mutex_};
        std::vector<RecordingCommitResult> results;
        results.reserve(results_.size());
        while (!results_.empty()) {
            results.push_back(std::move(results_.front()));
            results_.pop_front();
        }
        return results;
    }

    bool has_pending_work() const {
        std::lock_guard lock{mutex_};
        return active_ || !jobs_.empty() || !results_.empty();
    }

private:
    struct Job {
        RecordingCommitResult::Kind kind;
        std::uint64_t session_id;
        std::filesystem::path location_pattern;
        std::filesystem::path fragment;
        bool completed;
    };

    bool enqueue(Job job) {
        {
            std::lock_guard lock{mutex_};
            if (jobs_.size() >= kMaxQueuedJobs) return false;
            jobs_.push_back(std::move(job));
        }
        changed_.notify_one();
        return true;
    }

    static RecordingCommitResult process(const Job& job) {
        RecordingCommitResult result{job.kind, job.session_id, job.completed,
                                     false, false, {}, job.location_pattern};
        if (job.kind == RecordingCommitResult::Kind::Begin) {
            std::error_code error;
            const auto finalized = find_recording_segments(
                finalized_location_pattern(job.location_pattern), error);
            if (error) {
                result.error = error.message();
                return result;
            }
            result.has_finalized_segments = !finalized.empty();
            result.success = write_recording_session_manifest(
                job.location_pattern, "recording", finalized, &result.error);
            return result;
        }
        if (job.kind == RecordingCommitResult::Kind::Fragment) {
            if (!is_recording_segment_path(job.location_pattern, job.fragment)) {
                result.error = "closed fragment did not belong to the active recording session";
                return result;
            }
            if (!finalize_recording_segment(job.fragment, &result.error)) return result;
            std::error_code error;
            const auto finalized = find_recording_segments(
                finalized_location_pattern(job.location_pattern), error);
            if (error) {
                result.error = error.message();
                return result;
            }
            result.has_finalized_segments = !finalized.empty();
            result.success = write_recording_session_manifest(
                job.location_pattern, "recording", finalized, &result.error);
            return result;
        }

        bool partials_finalized = true;
        if (job.completed && recording_segments_exist(job.location_pattern))
            partials_finalized = finalize_recording_segments(
                job.location_pattern, &result.error);

        std::error_code error;
        const auto finalized = find_recording_segments(
            finalized_location_pattern(job.location_pattern), error);
        if (error) {
            result.error = error.message();
            return result;
        }
        result.has_finalized_segments = !finalized.empty();
        if (job.completed && partials_finalized && !finalized.empty()) {
            if (!write_recording_session_manifest(
                    job.location_pattern, "completed", finalized, &result.error))
                return result;
            const auto partial_diagnostics = recording_diagnostics_path(job.location_pattern);
            const auto final_diagnostics = recording_diagnostics_path(
                finalized_location_pattern(job.location_pattern));
            std::error_code rename_error;
            std::filesystem::rename(partial_diagnostics, final_diagnostics, rename_error);
            if (rename_error && rename_error != std::errc::no_such_file_or_directory)
                result.error = "recording was saved, but diagnostics could not be renamed: " +
                               rename_error.message();
            result.success = true;
            return result;
        }

        std::error_code partial_error;
        const auto partials = find_recording_segments(job.location_pattern, partial_error);
        if (partial_error) {
            result.error = partial_error.message();
            return result;
        }
        if (!finalized.empty() || !partials.empty()) {
            std::string manifest_error;
            if (!write_recording_session_manifest(
                    job.location_pattern, "partial", finalized, &manifest_error)) {
                result.error = manifest_error;
                return result;
            }
        }
        if (job.completed && result.error.empty())
            result.error = partials_finalized
                ? "recording stopped before any finalized segment was available"
                : "one or more partial segments could not be committed";
        result.success = !job.completed || (partials_finalized && partials.empty());
        return result;
    }

    void run(std::stop_token token) {
        for (;;) {
            std::optional<Job> job;
            {
                std::unique_lock lock{mutex_};
                changed_.wait(lock, token, [this] { return !jobs_.empty(); });
                if (jobs_.empty()) {
                    if (token.stop_requested()) return;
                    continue;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
                active_ = true;
            }
            auto result = process(*job);
            {
                std::lock_guard lock{mutex_};
                results_.push_back(std::move(result));
                active_ = false;
            }
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<Job> jobs_;
    std::deque<RecordingCommitResult> results_;
    bool active_{};
    std::jthread thread_;
};

} // namespace sr::fedora
