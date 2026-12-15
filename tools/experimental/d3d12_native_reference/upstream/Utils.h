#pragma once
#include <string_view>
namespace DX12VideoEncoding {
void ThrowIfFailedAt(HRESULT hr, const char* file, int line);
#define ThrowIfFailed(hr) ThrowIfFailedAt((hr), __FILE__, __LINE__)
#define ThrowIfFalse(condition) ThrowIfFalseAt((condition), __FILE__, __LINE__)
void ThrowIfFalseAt(bool condition, const char* file, int line);
enum class LogLevel : int { E_ERROR = 0, E_WARNING, E_INFO, E_DEBUG, E_NONE };
void LogMessage(LogLevel level, std::string_view message);
void SetLogLevel(LogLevel level);
}

