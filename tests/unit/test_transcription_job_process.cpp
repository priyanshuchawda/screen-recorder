#include "streaming/transcription_job.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace sr {
namespace {

class ScopedEnvironmentVariable {
public:
    ScopedEnvironmentVariable(const wchar_t* name, const std::wstring& value)
        : name_(name) {
        const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
        if (required > 0) {
            std::wstring previous(required, L'\0');
            const DWORD length = GetEnvironmentVariableW(name, previous.data(), required);
            if (length > 0 && length < required) {
                previous.resize(length);
                previous_ = std::move(previous);
            }
        }
        EXPECT_TRUE(SetEnvironmentVariableW(name_.c_str(), value.c_str()));
    }

    ~ScopedEnvironmentVariable() {
        SetEnvironmentVariableW(name_.c_str(), previous_ ? previous_->c_str() : nullptr);
    }

    ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
    ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

private:
    std::wstring name_;
    std::optional<std::wstring> previous_;
};

std::filesystem::path worker_stub_path() {
    std::vector<wchar_t> module(32768);
    const DWORD length = GetModuleFileNameW(nullptr, module.data(),
                                            static_cast<DWORD>(module.size()));
    if (!length || length >= module.size()) return {};
    return std::filesystem::path(std::wstring(module.data(), length)).parent_path() /
        L"asr_worker_stub.exe";
}

std::filesystem::path temporary_audio_path() {
    static std::atomic<unsigned long> sequence{0};
    wchar_t directory[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, directory)) return {};
    return std::filesystem::path(directory) /
        (L"sr-asr-worker-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".aac");
}

class TranscriptionJobProcessTest : public ::testing::Test {
protected:
    void SetUp() override {
        stub_ = worker_stub_path();
        ASSERT_TRUE(std::filesystem::is_regular_file(stub_)) << stub_.wstring();
        audio_ = temporary_audio_path();
        std::ofstream audio(audio_, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(audio.good());
        audio.put('\0');
        ASSERT_TRUE(audio.good());
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove(audio_, ignored);
        auto transcript = audio_;
        transcript.replace_extension(L".txt");
        std::filesystem::remove(transcript, ignored);
        transcript.replace_extension(L".json");
        std::filesystem::remove(transcript, ignored);
    }

    void configure_worker(const wchar_t* mode) {
        env_python_.emplace(L"SR_ASR_PYTHON", L"test-python.exe");
        env_uv_.emplace(L"SR_UV_EXECUTABLE", stub_.wstring());
        env_mode_.emplace(L"SR_ASR_TEST_MODE", mode);
    }

    std::filesystem::path stub_;
    std::filesystem::path audio_;
    std::optional<ScopedEnvironmentVariable> env_python_;
    std::optional<ScopedEnvironmentVariable> env_uv_;
    std::optional<ScopedEnvironmentVariable> env_mode_;
};

TEST_F(TranscriptionJobProcessTest, StartupDeadlineCancelsPendingWorkerReadAndTerminatesChild) {
    configure_worker(L"hang-before-model");
    TranscriptionJob job(std::chrono::milliseconds(150));
    ASSERT_TRUE(job.start(audio_, {}));
    EXPECT_FALSE(job.wait_for(std::chrono::seconds(5)));
    EXPECT_EQ(job.outcome(), TranscriptionJob::Outcome::Failed);
    EXPECT_FALSE(job.is_running());
}

TEST_F(TranscriptionJobProcessTest, CancellationAfterModelStartTerminatesOwnedWorkerProcess) {
    configure_worker(L"hang-after-model");
    std::atomic<bool> model_loaded{false};
    TranscriptionJob job;
    ASSERT_TRUE(job.start(audio_, [&model_loaded](const std::wstring& status) {
        if (status == L"Transcribing English audio...")
            model_loaded.store(true, std::memory_order_release);
    }));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!model_loaded.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        Sleep(5);
    }
    ASSERT_TRUE(model_loaded.load(std::memory_order_acquire));
    job.cancel();
    EXPECT_FALSE(job.wait_for(std::chrono::seconds(5)));
    EXPECT_EQ(job.outcome(), TranscriptionJob::Outcome::Cancelled);
    EXPECT_FALSE(job.is_running());
}

TEST_F(TranscriptionJobProcessTest, MalformedWorkerEventCannotReportCompletion) {
    configure_worker(L"malformed-event");
    TranscriptionJob job;
    ASSERT_TRUE(job.start(audio_, {}));
    EXPECT_FALSE(job.wait_for(std::chrono::seconds(5)));
    EXPECT_EQ(job.outcome(), TranscriptionJob::Outcome::Failed);
    EXPECT_FALSE(job.is_running());
}

} // namespace
} // namespace sr
