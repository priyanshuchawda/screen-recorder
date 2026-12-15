#include "streaming/transcription_job.h"

#include <array>
#include <algorithm>
#include <cstdlib>
#include <vector>

namespace sr {
namespace {

std::wstring quote(const std::wstring& value) {
    std::wstring result = L"\"";
    unsigned slashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        if (ch == L'"') result.append(slashes * 2 + 1, L'\\');
        else result.append(slashes, L'\\');
        slashes = 0;
        result.push_back(ch);
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

std::wstring module_directory() {
    std::vector<wchar_t> path(32768);
    const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                            static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    return std::filesystem::path(std::wstring(path.data(), length)).parent_path().wstring();
}

} // namespace

TranscriptionJob::~TranscriptionJob() {
    shutdown();
}

std::wstring TranscriptionJob::environment(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring value(needed, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), needed);
    if (length == 0 || length >= needed) return {};
    value.resize(length);
    return value;
}

bool TranscriptionJob::start(const std::filesystem::path& audio_path, Status status) {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    if (thread_.joinable()) thread_.join();
    cancel_requested_.store(false, std::memory_order_release);
    try {
        thread_ = std::thread([this, audio_path, status = std::move(status)]() mutable {
            try {
                run(audio_path, status);
            } catch (...) {
                running_.store(false, std::memory_order_release);
                try {
                    if (status) status(L"Transcription worker could not be started due to an internal error.");
                } catch (...) {}
            }
        });
        return true;
    } catch (...) {
        running_.store(false, std::memory_order_release);
        return false;
    }
}

void TranscriptionJob::cancel() noexcept {
    cancel_requested_.store(true, std::memory_order_release);
    std::lock_guard lock(mutex_);
    if (job_ && !TerminateJobObject(job_, 130) && process_)
        TerminateProcess(process_, 130);
    else if (!job_ && process_)
        TerminateProcess(process_, 130);
}

void TranscriptionJob::shutdown() noexcept {
    cancel();
    if (thread_.joinable()) thread_.join();
}

bool TranscriptionJob::wait_for(std::chrono::milliseconds timeout) const noexcept {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (running_.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        Sleep(20);
    }
    return true;
}

void TranscriptionJob::run(std::filesystem::path audio_path, Status status) {
    auto finish = [this] { running_.store(false, std::memory_order_release); };
    const auto python = environment(L"SR_ASR_PYTHON");
    const auto uv = environment(L"SR_UV_EXECUTABLE");
    const auto model = environment(L"SR_QWEN_ASR_MODEL");
    if (python.empty()) {
        if (status) status(L"Transcription skipped: set SR_ASR_PYTHON to the existing uv inference environment interpreter.");
        finish();
        return;
    }
    std::array<wchar_t, 32768> uv_path{};
    std::wstring uv_executable = uv;
    if (uv_executable.empty()) {
        const DWORD found = SearchPathW(nullptr, L"uv.exe", nullptr,
                                         static_cast<DWORD>(uv_path.size()),
                                         uv_path.data(), nullptr);
        if (found == 0 || found >= uv_path.size()) {
            if (status) status(L"Transcription failed: uv was not found. Configure SR_UV_EXECUTABLE.");
            finish();
            return;
        }
        uv_executable.assign(uv_path.data(), found);
    }
    const auto cwd = module_directory();
    if (cwd.empty()) {
        if (status) status(L"Transcription failed: could not locate the application directory.");
        finish();
        return;
    }
    std::wstring command = quote(uv_executable) + L" run --no-project --python " +
        quote(python) + L" -- python -m tools.youtube_worker.postprocess_worker --audio-aac " +
        quote(audio_path.wstring());
    if (!model.empty()) command += L" --model " + quote(model);

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) {
        if (status) status(L"Transcription failed: could not create worker output pipe.");
        finish();
        return;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        if (status) status(L"Transcription failed: could not create a worker process group.");
        finish();
        return;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits))) {
        CloseHandle(job);
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        if (status) status(L"Transcription failed: could not configure worker process ownership.");
        finish();
        return;
    }
    PROCESS_INFORMATION process_info{};
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    const BOOL created = CreateProcessW(uv_executable.c_str(), mutable_command.data(),
        nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
        cwd.c_str(), &startup, &process_info);
    CloseHandle(write_pipe);
    if (!created) {
        CloseHandle(job);
        CloseHandle(read_pipe);
        if (status) status(L"Transcription failed: uv worker could not be started.");
        finish();
        return;
    }
    if (!AssignProcessToJobObject(job, process_info.hProcess)) {
        TerminateProcess(process_info.hProcess, 1);
        WaitForSingleObject(process_info.hProcess, 5000);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        CloseHandle(job);
        CloseHandle(read_pipe);
        if (status) status(L"Transcription failed: could not assign the worker to its owned process group.");
        finish();
        return;
    }
    {
        std::lock_guard lock(mutex_);
        process_ = process_info.hProcess;
        job_ = job;
        if (cancel_requested_.load(std::memory_order_acquire))
            TerminateJobObject(job_, 130);
    }
    ResumeThread(process_info.hThread);
    CloseHandle(process_info.hThread);
    if (status) status(L"Preparing audio and loading the local English transcription model...");
    std::string line;
    std::array<char, 1024> buffer{};
    DWORD count = 0;
    while (ReadFile(read_pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) && count) {
        for (DWORD i = 0; i < count; ++i) {
            if (buffer[i] == '\n') {
                if (status && line.find("\"event\": \"segment_completed\"") != std::string::npos) {
                    const auto progress_at = line.find("\"progress\": ");
                    char* progress_end = nullptr;
                    const double fraction = progress_at == std::string::npos ? 0.0
                        : std::strtod(line.c_str() + progress_at + 12, &progress_end);
                    const int percent = static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100.0);
                    status(L"Transcribing English audio: " + std::to_wstring(percent) + L"%");
                }
                if (status && line.find("\"event\": \"completed\"") != std::string::npos) {
                    auto transcript_path = audio_path;
                    transcript_path.replace_extension();
                    transcript_path += L".txt";
                    status(L"English transcript completed: " + transcript_path.wstring());
                }
                if (status && line.find("\"event\": \"error\"") != std::string::npos)
                    status(L"Transcription failed. Retained audio is available for retry.");
                line.clear();
            } else if (line.size() < 16 * 1024) {
                line.push_back(buffer[i]);
            }
        }
    }
    CloseHandle(read_pipe);
    WaitForSingleObject(process_info.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process_info.hProcess, &exit_code);
    {
        std::lock_guard lock(mutex_);
        if (process_ == process_info.hProcess) process_ = nullptr;
        if (job_ == job) job_ = nullptr;
    }
    CloseHandle(process_info.hProcess);
    CloseHandle(job);
    if (exit_code != 0 && status)
        status(L"Transcription worker exited unsuccessfully; retained audio is available for retry.");
    finish();
}

} // namespace sr
