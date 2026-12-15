#include "pch.h"
#include "Utils.h"
#undef ThrowIfFailed

namespace DX12VideoEncoding {
void ThrowIfFailedAt(HRESULT hr, const char* file, int line) {
    if (FAILED(hr)) {
        char buffer[512]{};
        snprintf(buffer, sizeof(buffer), "Failed with HRESULT code: %08X at %s:%d", static_cast<unsigned int>(hr), file, line);
        throw std::runtime_error(buffer);
    }
}
void ThrowIfFalseAt(bool condition, const char* file, int line) { if (!condition) { char buffer[512]{}; snprintf(buffer, sizeof(buffer), "Assertion failed at %s:%d", file, line); throw std::runtime_error(buffer); } }
namespace { std::mutex g_logMutex; LogLevel g_currentLogLevel = LogLevel::E_DEBUG; }
void LogMessage(LogLevel level, std::string_view message) {
    if (level > g_currentLogLevel) return;
    std::lock_guard guard(g_logMutex);
    std::cout << message << std::endl;
}
void SetLogLevel(LogLevel level) {
    std::lock_guard guard(g_logMutex);
    g_currentLogLevel = level;
}
} // namespace DX12VideoEncoding

