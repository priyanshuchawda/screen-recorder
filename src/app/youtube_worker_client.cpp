#include "app/youtube_worker_client.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <vector>

namespace sr::youtube {
namespace {

struct WorkerOutput {
    DWORD exit_code = ERROR_GEN_FAILURE;
    std::string text;
};

std::filesystem::path application_root() {
    std::array<wchar_t, 32768> executable{};
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(),
                                             static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) return {};
    auto current = std::filesystem::path(executable.data()).parent_path();
    for (int depth = 0; depth < 8 && !current.empty(); ++depth) {
        if (std::filesystem::exists(current / L"tools" / L"youtube_worker" /
                                     L"__main__.py")) return current;
        current = current.parent_path();
    }
    return {};
}

std::wstring environment_value(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0 || needed > 32768) return {};
    std::wstring value(needed, L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, value.data(), needed);
    if (copied == 0 || copied >= needed) return {};
    value.resize(copied);
    return value;
}

std::wstring python_path() {
    auto configured = environment_value(L"SR_YOUTUBE_WORKER_PYTHON");
    if (!configured.empty() && GetFileAttributesW(configured.c_str()) != INVALID_FILE_ATTRIBUTES)
        return configured;
    constexpr wchar_t known[] = L"C:\\Python314\\python.exe";
    if (GetFileAttributesW(known) != INVALID_FILE_ATTRIBUTES) return known;
    std::array<wchar_t, 32768> found{};
    if (SearchPathW(nullptr, L"python.exe", nullptr,
                    static_cast<DWORD>(found.size()), found.data(), nullptr)) return found.data();
    return {};
}

std::wstring uv_path() {
    auto configured = environment_value(L"SR_UV_EXECUTABLE");
    if (!configured.empty() && GetFileAttributesW(configured.c_str()) != INVALID_FILE_ATTRIBUTES)
        return configured;
    std::array<wchar_t, 32768> found{};
    if (SearchPathW(nullptr, L"uv.exe", nullptr,
                    static_cast<DWORD>(found.size()), found.data(), nullptr)) return found.data();
    return {};
}

std::wstring quote(const std::wstring& value) {
    std::wstring result = L"\"";
    for (wchar_t ch : value) {
        if (ch == L'\"') result += L"\\\"";
        else result += ch;
    }
    result += L'\"';
    return result;
}

WorkerOutput run_worker(const std::wstring& operation, DWORD timeout_ms = 120000) noexcept {
    WorkerOutput result;
    try {
        const auto root = application_root();
        const auto uv = uv_path();
        const auto python = python_path();
        if (root.empty() || uv.empty() || python.empty()) return result;

        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE read_pipe = nullptr;
        HANDLE write_pipe = nullptr;
        if (!CreatePipe(&read_pipe, &write_pipe, &inheritable, 0)) return result;
        SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
        HANDLE null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE null_error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (null_input == INVALID_HANDLE_VALUE || null_error == INVALID_HANDLE_VALUE) {
            CloseHandle(read_pipe); CloseHandle(write_pipe);
            if (null_input != INVALID_HANDLE_VALUE) CloseHandle(null_input);
            if (null_error != INVALID_HANDLE_VALUE) CloseHandle(null_error);
            return result;
        }
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
        job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                &job_limits, sizeof(job_limits))) {
            if (job) CloseHandle(job);
            CloseHandle(read_pipe); CloseHandle(write_pipe);
            CloseHandle(null_input); CloseHandle(null_error);
            return result;
        }

        SIZE_T attribute_bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &attribute_bytes);
        std::vector<std::byte> attribute_storage(attribute_bytes);
        auto* attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
        HANDLE inherited_handles[]{null_input, write_pipe, null_error};
        HANDLE job_list[]{job};
        const bool attribute_list_initialized = InitializeProcThreadAttributeList(
            attributes, 2, 0, &attribute_bytes) != FALSE;
        bool attributes_ready = attribute_list_initialized;
        if (attributes_ready) {
            attributes_ready = UpdateProcThreadAttribute(attributes, 0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited_handles,
                sizeof(inherited_handles), nullptr, nullptr) != FALSE;
        }
        if (attributes_ready) {
            attributes_ready = UpdateProcThreadAttribute(attributes, 0,
                PROC_THREAD_ATTRIBUTE_JOB_LIST, job_list,
                sizeof(job_list), nullptr, nullptr) != FALSE;
        }
        if (!attributes_ready) {
            if (attribute_list_initialized) DeleteProcThreadAttributeList(attributes);
            CloseHandle(read_pipe); CloseHandle(write_pipe);
            CloseHandle(null_input); CloseHandle(null_error); CloseHandle(job);
            return result;
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = null_input;
        startup.StartupInfo.hStdOutput = write_pipe;
        startup.StartupInfo.hStdError = null_error;
        startup.lpAttributeList = attributes;
        PROCESS_INFORMATION process{};
        std::wstring command = quote(uv) + L" run --no-project --python " + quote(python) +
            L" -- python -m tools.youtube_worker " + operation;
        const BOOL created = CreateProcessW(uv.c_str(), command.data(), nullptr, nullptr, TRUE,
            EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, root.c_str(),
            &startup.StartupInfo, &process);
        DeleteProcThreadAttributeList(attributes);
        CloseHandle(write_pipe); CloseHandle(null_input); CloseHandle(null_error);
        if (!created) { CloseHandle(read_pipe); CloseHandle(job); return result; }

        const ULONGLONG started = GetTickCount64();
        bool exceeded = false;
        bool process_finished = false;
        for (;;) {
            DWORD available = 0;
            if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr)) {
                process_finished = WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0;
                exceeded = !process_finished;
                break;
            }
            if (available) {
                std::array<char, 2048> buffer{};
                DWORD read = 0;
                const DWORD request = (std::min)(available, static_cast<DWORD>(buffer.size()));
                if (!ReadFile(read_pipe, buffer.data(), request, &read, nullptr)) {
                    process_finished = WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0;
                    exceeded = !process_finished;
                    break;
                }
                if (result.text.size() + read > 16384) { exceeded = true; break; }
                result.text.append(buffer.data(), read);
            }
            const DWORD wait = WaitForSingleObject(process.hProcess, 20);
            if (wait == WAIT_OBJECT_0) {
                process_finished = true;
                // Drain remaining output after process exit.
                for (;;) {
                    DWORD remaining = 0;
                    if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &remaining, nullptr) || !remaining)
                        break;
                    std::array<char, 2048> buffer{};
                    DWORD read = 0;
                    if (!ReadFile(read_pipe, buffer.data(),
                            (std::min)(remaining, static_cast<DWORD>(buffer.size())), &read, nullptr)) break;
                    if (result.text.size() + read > 16384) { exceeded = true; break; }
                    result.text.append(buffer.data(), read);
                }
                break;
            }
            if (wait != WAIT_TIMEOUT) break;
            if (GetTickCount64() - started > timeout_ms) { exceeded = true; break; }
        }
        if (exceeded) TerminateJobObject(job, ERROR_TIMEOUT);
        if (!process_finished && WaitForSingleObject(process.hProcess, 5000) != WAIT_OBJECT_0) {
            TerminateJobObject(job, ERROR_TIMEOUT);
            WaitForSingleObject(process.hProcess, 5000);
            exceeded = true;
        }
        GetExitCodeProcess(process.hProcess, &result.exit_code);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(read_pipe);
        CloseHandle(job);
        if (exceeded) {
            SecureZeroMemory(result.text.data(), result.text.size());
            result.text.clear();
            result.exit_code = ERROR_TIMEOUT;
        }
        return result;
    } catch (...) {
        SecureZeroMemory(result.text.data(), result.text.size());
        return {};
    }
}

bool successful(const std::wstring& operation) noexcept {
    auto result = run_worker(operation);
    const bool ok = result.exit_code == 0;
    SecureZeroMemory(result.text.data(), result.text.size());
    return ok;
}

} // namespace

bool account_connected() noexcept {
    try {
        wchar_t app_data[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(L"APPDATA", app_data,
                                                      static_cast<DWORD>(std::size(app_data)));
        return length > 0 && length < std::size(app_data) &&
            std::filesystem::is_regular_file(std::filesystem::path(app_data) /
                L"ScreenRecorder" / L"YouTube" / L"oauth.dpapi");
    } catch (...) { return false; }
}

bool prepare_private_broadcast(unsigned resolution_height, unsigned frame_rate,
                               std::wstring& rtmps_url) noexcept {
    if ((resolution_height != 360 && resolution_height != 480 &&
         resolution_height != 720 && resolution_height != 1080) ||
        (frame_rate != 30 && frame_rate != 60)) return false;
    auto result = run_worker(L"prepare-broadcast --resolution " +
        std::to_wstring(resolution_height) + L"p --frame-rate " +
        std::to_wstring(frame_rate) + L"fps");
    if (result.exit_code != 0) {
        SecureZeroMemory(result.text.data(), result.text.size());
        return false;
    }
    while (!result.text.empty() && (result.text.back() == '\r' || result.text.back() == '\n'))
        result.text.pop_back();
    if (result.text.rfind("rtmps://", 0) != 0 || result.text.find_first_of("\r\n\" ") != std::string::npos) {
        SecureZeroMemory(result.text.data(), result.text.size());
        return false;
    }
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, result.text.data(),
        static_cast<int>(result.text.size()), nullptr, 0);
    if (count <= 0) {
        SecureZeroMemory(result.text.data(), result.text.size());
        return false;
    }
    rtmps_url.resize(static_cast<size_t>(count));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, result.text.data(),
        static_cast<int>(result.text.size()), rtmps_url.data(), count);
    SecureZeroMemory(result.text.data(), result.text.size());
    return true;
}

bool stream_is_active() noexcept {
    auto result = run_worker(L"stream-active");
    const bool active = result.exit_code == 0 &&
        result.text.find("\"stream_active\": true") != std::string::npos;
    SecureZeroMemory(result.text.data(), result.text.size());
    return active;
}

bool transition_live() noexcept { return successful(L"go-live"); }
bool complete_broadcast() noexcept { return successful(L"complete-broadcast"); }
bool cancel_broadcast() noexcept { return successful(L"cancel-broadcast"); }

} // namespace sr::youtube
