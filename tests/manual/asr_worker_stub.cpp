#include <windows.h>

#include <array>
#include <string>

namespace {

std::wstring environment(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (!needed) return {};
    std::wstring value(needed, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), needed);
    if (!length || length >= needed) return {};
    value.resize(length);
    return value;
}

bool write_event(const char* event) {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!output || output == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const DWORD length = static_cast<DWORD>(std::char_traits<char>::length(event));
    return WriteFile(output, event, length, &written, nullptr) && written == length;
}

} // namespace

int wmain() {
    const auto mode = environment(L"SR_ASR_TEST_MODE");
    if (mode == L"hang-before-model") {
        Sleep(INFINITE);
        return 1;
    }
    if (mode == L"malformed-event") {
        write_event("{not-json}\n");
        return 0;
    }
    if (mode == L"hang-after-model") {
        if (!write_event("{\"event\":\"model_loaded\"}\n")) return 2;
        Sleep(INFINITE);
        return 1;
    }
    return 3;
}
