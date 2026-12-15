#include "streaming/transcription_job.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cwctype>
#include <string_view>
#include <vector>

namespace sr {
namespace {

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE value) noexcept : value_(value) {}
    ~UniqueHandle() { reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    HANDLE get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE release() noexcept { return std::exchange(value_, nullptr); }
    void reset(HANDLE next = nullptr) noexcept {
        if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
        value_ = next;
    }
private:
    HANDLE value_ = nullptr;
};

template<class F>
class ScopeExit {
public:
    explicit ScopeExit(F action) noexcept : action_(std::move(action)) {}
    ~ScopeExit() { action_(); }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
private:
    F action_;
};

class AttributeList {
public:
    bool initialize(DWORD count) {
        SIZE_T bytes = 0;
        (void)InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0) return false;
        storage_.resize(bytes);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list_, count, 0, &bytes)) {
            list_ = nullptr;
            return false;
        }
        return true;
    }
    ~AttributeList() { if (list_) DeleteProcThreadAttributeList(list_); }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }
private:
    std::vector<std::byte> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
};

std::wstring quote(const std::wstring& value) {
    std::wstring result = L"\"";
    unsigned slashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        if (ch == L'\"') result.append(slashes * 2 + 1, L'\\');
        else result.append(slashes, L'\\');
        slashes = 0;
        result.push_back(ch);
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'\"');
    return result;
}

std::wstring module_directory() {
    std::vector<wchar_t> path(32768);
    const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                            static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    return std::filesystem::path(std::wstring(path.data(), length)).parent_path().wstring();
}

bool contains_case_insensitive(std::wstring_view text, std::wstring_view part) {
    if (part.size() > text.size()) return false;
    for (size_t i = 0; i + part.size() <= text.size(); ++i) {
        bool equal = true;
        for (size_t j = 0; j < part.size(); ++j) {
            if (std::towupper(text[i + j]) != std::towupper(part[j])) {
                equal = false;
                break;
            }
        }
        if (equal) return true;
    }
    return false;
}

std::vector<wchar_t> sanitized_environment() {
    std::vector<wchar_t> result;
    LPWCH block = GetEnvironmentStringsW();
    if (!block) return result;
    for (const wchar_t* entry = block; *entry; entry += std::wcslen(entry) + 1) {
        const std::wstring_view value(entry);
        const size_t equal = value.find(L'=', value.starts_with(L"=") ? 1 : 0);
        const std::wstring_view name = value.substr(0, equal);
        const bool credential = contains_case_insensitive(name, L"TOKEN") ||
            contains_case_insensitive(name, L"SECRET") ||
            contains_case_insensitive(name, L"PASSWORD") ||
            contains_case_insensitive(name, L"STREAM_KEY") ||
            contains_case_insensitive(name, L"STREAM_URL") ||
            (name.size() >= 4 && name.substr(name.size() - 4) == L"_KEY");
        if (credential) continue;
        result.insert(result.end(), value.begin(), value.end());
        result.push_back(L'\0');
    }
    FreeEnvironmentStringsW(block);
    if (result.empty()) result.push_back(L'\0');
    result.push_back(L'\0');
    return result;
}

std::wstring json_string_field(std::string_view json, std::string_view field) {
    std::string key = "\"" + std::string(field) + "\"";
    const size_t key_at = json.find(key);
    if (key_at == std::string_view::npos) return {};
    size_t position = json.find(':', key_at + key.size());
    if (position == std::string_view::npos) return {};
    ++position;
    while (position < json.size() && (json[position] == ' ' || json[position] == '\t')) ++position;
    if (position >= json.size() || json[position++] != '\"') return {};
    std::string value;
    while (position < json.size()) {
        const char ch = json[position++];
        if (ch == '\"') break;
        if (ch == '\\') {
            if (position >= json.size()) return {};
            const char escaped = json[position++];
            switch (escaped) {
                case '\"': value.push_back('\"'); break;
                case '\\': value.push_back('\\'); break;
                case '/': value.push_back('/'); break;
                case 'n': value.push_back('\n'); break;
                case 'r': value.push_back('\r'); break;
                case 't': value.push_back('\t'); break;
                default: return {};
            }
        } else {
            value.push_back(ch);
        }
    }
    if (value.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), wide.data(), needed)) return {};
    return wide;
}

double json_number_field(std::string_view json, std::string_view field, bool& valid) {
    valid = false;
    const std::string key = "\"" + std::string(field) + "\"";
    const size_t key_at = json.find(key);
    if (key_at == std::string_view::npos) return 0.0;
    size_t position = json.find(':', key_at + key.size());
    if (position == std::string_view::npos) return 0.0;
    ++position;
    while (position < json.size() && (json[position] == ' ' || json[position] == '\t')) ++position;
    size_t end = position;
    while (end < json.size() && (json[end] == '-' || json[end] == '+' || json[end] == '.' ||
           (json[end] >= '0' && json[end] <= '9') || json[end] == 'e' || json[end] == 'E')) ++end;
    if (end == position) return 0.0;
    try {
        size_t parsed = 0;
        const double number = std::stod(std::string(json.substr(position, end - position)), &parsed);
        valid = parsed == end - position;
        return valid ? number : 0.0;
    } catch (...) {
        return 0.0;
    }
}

bool nonempty_file(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && !ec &&
           std::filesystem::file_size(path, ec) > 0 && !ec;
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
    outcome_.store(Outcome::Running, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        last_audio_path_ = audio_path;
    }
    try {
        thread_ = std::thread([this, audio_path, status = std::move(status)]() mutable {
            try {
                run(audio_path, status);
            } catch (...) {
                outcome_.store(Outcome::Failed, std::memory_order_release);
                running_.store(false, std::memory_order_release);
                try { if (status) status(L"Transcription worker failed unexpectedly; retained AAC is available for retry."); }
                catch (...) {}
            }
        });
        return true;
    } catch (...) {
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return false;
    }
}

bool TranscriptionJob::retry_last(Status status) {
    std::filesystem::path audio_path;
    {
        std::lock_guard lock(mutex_);
        audio_path = last_audio_path_;
    }
    return !audio_path.empty() && start(audio_path, std::move(status));
}

bool TranscriptionJob::retry_available() const noexcept {
    const Outcome current = outcome_.load(std::memory_order_acquire);
    if (current != Outcome::Failed && current != Outcome::Cancelled) return false;
    std::lock_guard lock(mutex_);
    std::error_code ec;
    return !last_audio_path_.empty() && std::filesystem::is_regular_file(last_audio_path_, ec) && !ec;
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
    return outcome_.load(std::memory_order_acquire) == Outcome::Completed;
}

void TranscriptionJob::run(std::filesystem::path audio_path, Status status) {
    const auto report = [&status](const std::wstring& message) noexcept {
        try { if (status) status(message); } catch (...) {}
    };
    const auto python = environment(L"SR_ASR_PYTHON");
    const auto uv = environment(L"SR_UV_EXECUTABLE");
    const auto model = environment(L"SR_QWEN_ASR_MODEL");
    if (python.empty()) {
        report(L"Transcription skipped: set SR_ASR_PYTHON to the existing uv inference environment interpreter.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    std::array<wchar_t, 32768> uv_path{};
    std::wstring uv_executable = uv;
    if (uv_executable.empty()) {
        const DWORD found = SearchPathW(nullptr, L"uv.exe", nullptr,
                                         static_cast<DWORD>(uv_path.size()),
                                         uv_path.data(), nullptr);
        if (found == 0 || found >= uv_path.size()) {
            report(L"Transcription failed: uv was not found. Configure SR_UV_EXECUTABLE.");
            outcome_.store(Outcome::Failed, std::memory_order_release);
            running_.store(false, std::memory_order_release);
            return;
        }
        uv_executable.assign(uv_path.data(), found);
    }
    const auto cwd = module_directory();
    if (cwd.empty()) {
        report(L"Transcription failed: could not locate the application directory.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    std::wstring command = quote(uv_executable) + L" run --no-project --python " +
        quote(python) + L" -- python -m tools.youtube_worker.postprocess_worker --audio-aac " +
        quote(audio_path.wstring());
    if (!model.empty()) command += L" --model " + quote(model);

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &security, 0)) {
        report(L"Transcription failed: could not create worker output pipe.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    UniqueHandle read_pipe(raw_read);
    UniqueHandle write_pipe(raw_write);
    SetHandleInformation(read_pipe.get(), HANDLE_FLAG_INHERIT, 0);
    UniqueHandle null_input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!null_input) {
        report(L"Transcription failed: could not configure worker standard input.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    HANDLE inherited_handles[]{write_pipe.get(), null_input.get()};
    AttributeList attributes;
    if (!attributes.initialize(1) || !UpdateProcThreadAttribute(attributes.get(), 0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited_handles, sizeof(inherited_handles),
            nullptr, nullptr)) {
        report(L"Transcription failed: could not restrict worker inherited handles.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = null_input.get();
    startup.StartupInfo.hStdOutput = write_pipe.get();
    startup.StartupInfo.hStdError = write_pipe.get();
    startup.lpAttributeList = attributes.get();

    UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) {
        report(L"Transcription failed: could not create a worker process group.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits))) {
        report(L"Transcription failed: could not configure worker process ownership.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }

    PROCESS_INFORMATION process_info{};
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    auto child_environment = sanitized_environment();
    if (child_environment.empty()) {
        report(L"Transcription failed: could not prepare a safe worker environment.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    const BOOL created = CreateProcessW(uv_executable.c_str(), mutable_command.data(),
        nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED |
        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, child_environment.data(),
        cwd.c_str(), &startup.StartupInfo, &process_info);
    write_pipe.reset();
    null_input.reset();
    if (!created) {
        report(L"Transcription failed: uv worker could not be started.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    UniqueHandle process(process_info.hProcess);
    UniqueHandle primary_thread(process_info.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get())) {
        TerminateProcess(process.get(), 1);
        WaitForSingleObject(process.get(), 5000);
        report(L"Transcription failed: could not assign the worker to its owned process group.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    {
        std::lock_guard lock(mutex_);
        process_ = process.get();
        job_ = job.get();
        if (cancel_requested_.load(std::memory_order_acquire))
            TerminateJobObject(job_, 130);
    }
    ScopeExit clear_published_handles([this, process_handle = process.get(),
                                       job_handle = job.get()] {
        std::lock_guard lock(mutex_);
        if (process_ == process_handle) process_ = nullptr;
        if (job_ == job_handle) job_ = nullptr;
    });
    const DWORD resume_result = ResumeThread(primary_thread.get());
    if (resume_result == static_cast<DWORD>(-1)) {
        TerminateJobObject(job.get(), 1);
        WaitForSingleObject(process.get(), 5000);
        report(L"Transcription failed: the uv worker could not be resumed.");
        outcome_.store(Outcome::Failed, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        return;
    }
    report(L"Preparing audio and loading the local English transcription model...");

    std::string line;
    std::array<char, 1024> buffer{};
    DWORD count = 0;
    bool completed_event = false;
    while (ReadFile(read_pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) && count) {
        for (DWORD i = 0; i < count; ++i) {
            if (buffer[i] == '\n') {
                const std::wstring event = json_string_field(line, "event");
                if (event == L"segment_completed") {
                    bool valid_progress = false;
                    const double fraction = json_number_field(line, "progress", valid_progress);
                    if (valid_progress) {
                        const int percent = static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100.0);
                        report(L"Transcribing English audio: " + std::to_wstring(percent) + L"%");
                    }
                } else if (event == L"completed") {
                    completed_event = true;
                } else if (event == L"error") {
                    report(L"Transcription failed. Retained audio is available for retry.");
                }
                line.clear();
            } else if (line.size() < 16 * 1024) {
                line.push_back(buffer[i]);
            }
        }
    }
    const DWORD wait_result = WaitForSingleObject(process.get(), 30'000);
    if (wait_result == WAIT_TIMEOUT) {
        TerminateJobObject(job.get(), 124);
        WaitForSingleObject(process.get(), 5000);
    }
    DWORD exit_code = 1;
    GetExitCodeProcess(process.get(), &exit_code);
    auto base_path = audio_path;
    base_path.replace_extension();
    const auto txt_path = std::filesystem::path(base_path.wstring() + L".txt");
    const auto json_path = std::filesystem::path(base_path.wstring() + L".json");
    const bool succeeded = wait_result == WAIT_OBJECT_0 && exit_code == 0 && completed_event &&
                           nonempty_file(txt_path) && nonempty_file(json_path);
    if (succeeded) {
        report(L"English transcript completed: " + txt_path.wstring());
    } else if (cancel_requested_.load(std::memory_order_acquire)) {
        report(L"Transcription cancelled. Retained AAC is available for retry.");
    } else {
        report(L"Transcription did not complete successfully; retained AAC is available for retry.");
    }
    outcome_.store(succeeded ? Outcome::Completed
        : (cancel_requested_.load(std::memory_order_acquire) ? Outcome::Cancelled : Outcome::Failed),
        std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace sr
