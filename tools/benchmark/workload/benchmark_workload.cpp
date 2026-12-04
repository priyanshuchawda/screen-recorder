// Synthetic full-screen desktop workload for controlled recorder measurements.
// It runs in a separate process so its CPU time can be reported independently.
#include <windows.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "build_info.h"

namespace {
enum class Scenario { Static, FineText, Cursor, Scrolling, Coding, Motion, AvSync };
constexpr COLORREF kMotionWorkloadColor = RGB(24, 27, 33);
Scenario g_scenario = Scenario::Static;
uint32_t g_fps = 0;
uint64_t g_update_index = 0;
uint64_t g_paint_count = 0;
LARGE_INTEGER g_frequency{};
std::wstring g_event_path;
std::wstring g_done_path;
std::mutex g_event_mutex;
bool g_avsync_flash_active = false;
bool g_continuous_motion = false;
uint64_t g_avsync_marker_id = 0;
uint64_t g_avsync_painted_marker_id = 0;
int64_t g_avsync_flash_end_qpc = 0;
std::atomic<int64_t> g_avsync_origin_qpc{ 0 };

std::wstring scenario_name() {
    switch (g_scenario) {
    case Scenario::Static: return L"static";
    case Scenario::FineText: return L"fine-text";
    case Scenario::Cursor: return L"cursor";
    case Scenario::Scrolling: return L"scrolling";
    case Scenario::Coding: return L"coding";
    case Scenario::Motion: return L"motion";
    case Scenario::AvSync: return L"av-sync";
    }
    return L"unknown";
}

bool exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool touch(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}

void append_event(const std::wstring& text) {
    std::lock_guard<std::mutex> lock(g_event_mutex);
    HANDLE file = CreateFileW(g_event_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const int bytes_needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes_needed > 1) {
        std::vector<char> bytes(static_cast<size_t>(bytes_needed));
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, bytes.data(), bytes_needed, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes_needed - 1), &written, nullptr);
        WriteFile(file, "\r\n", 2, &written, nullptr);
    }
    CloseHandle(file);
}

void fill_background(HDC dc, const RECT& rect, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &rect, brush);
    DeleteObject(brush);
}

void draw_document(HDC dc, const RECT& rect, bool dark) {
    const COLORREF background = dark ? RGB(24, 27, 33) : RGB(248, 247, 242);
    const COLORREF foreground = dark ? RGB(215, 222, 230) : RGB(35, 40, 48);
    fill_background(dc, rect, background);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, foreground);
    HFONT title = CreateFontW(24, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HFONT old = static_cast<HFONT>(SelectObject(dc, title));
    TextOutW(dc, 72, 48, L"M0 Deterministic Synthetic Workload", 36);
    SelectObject(dc, old);
    DeleteObject(title);
    const bool fine_text = g_scenario == Scenario::FineText;
    HFONT body = CreateFontW(fine_text ? 12 : 19, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, dark ? L"Consolas" : L"Segoe UI");
    old = static_cast<HFONT>(SelectObject(dc, body));
    const int scroll = g_scenario == Scenario::Scrolling
        ? static_cast<int>((g_update_index * 3) % 900) : 0;
    const int row_count = fine_text ? 64 : 38;
    const int row_step = fine_text ? 16 : 31;
    for (int row = 0; row < row_count; ++row) {
        wchar_t line[192]{};
        swprintf_s(line, L"%02d  Repeatable sample text: capture timing, color edges, and cache behavior.", row + 1);
        const int y = 108 + row * row_step - scroll;
        if (y >= 84 && y < rect.bottom - 12) TextOutW(dc, 76, y, line, static_cast<int>(wcslen(line)));
    }
    if ((g_scenario == Scenario::Cursor || g_scenario == Scenario::Coding) && (g_update_index % 2 == 0)) {
        HBRUSH caret = CreateSolidBrush(dark ? RGB(230, 230, 230) : RGB(35, 90, 190));
        RECT caret_rect{ 76, 142, 79, 169 };
        FillRect(dc, &caret_rect, caret);
        DeleteObject(caret);
    }
    SelectObject(dc, old);
    DeleteObject(body);
}

class AvSyncAudioRenderer {
public:
    bool start(bool continuous_pcm = false) {
        continuous_pcm_ = continuous_pcm;
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready_event_ || !stop_event_) return false;
        worker_ = std::thread([this] { run(); });
        const DWORD ready_wait = WaitForSingleObject(ready_event_, 5000);
        if (ready_wait != WAIT_OBJECT_0) {
            stop();
            const DWORD error = ready_wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
            result_.store(HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE));
            return false;
        }
        return SUCCEEDED(result_.load());
    }

    void stop() {
        if (stop_event_) SetEvent(stop_event_);
        if (worker_.joinable()) worker_.join();
        if (ready_event_) { CloseHandle(ready_event_); ready_event_ = nullptr; }
        if (stop_event_) { CloseHandle(stop_event_); stop_event_ = nullptr; }
    }

    ~AvSyncAudioRenderer() { stop(); }
    HRESULT result() const { return result_.load(); }
    uint32_t sample_rate() const { return sample_rate_; }
    uint32_t channels() const { return channels_; }
    uint32_t buffer_frames() const { return buffer_frames_; }
    uint64_t clock_frequency() const { return clock_frequency_; }
    uint64_t rendered_markers() const { return rendered_markers_.load(); }
    uint64_t rendered_frames() const { return rendered_frames_; }
    uint64_t inaccurate_clock_reads() const { return inaccurate_clock_reads_.load(); }
    const wchar_t* format_name() const { return format_name_; }

private:
    void run() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) {
            result_.store(hr);
            SetEvent(ready_event_);
            return;
        }

        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        IAudioClock* clock = nullptr;
        WAVEFORMATEX* format = nullptr;
        HANDLE audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool is_float = false;
        bool is_pcm16 = false;
        bool client_started = false;

        if (!audio_event) {
            const DWORD error = GetLastError();
            hr = HRESULT_FROM_WIN32(error ? error : ERROR_NOT_ENOUGH_MEMORY);
        }
        if (SUCCEEDED(hr)) hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(&client));
        if (SUCCEEDED(hr)) hr = client->GetMixFormat(&format);
        if (SUCCEEDED(hr) && format) {
            sample_rate_ = format->nSamplesPerSec;
            channels_ = format->nChannels;
            is_float = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && format->wBitsPerSample == 32;
            is_pcm16 = format->wFormatTag == WAVE_FORMAT_PCM && format->wBitsPerSample == 16;
            if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
                const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
                is_float = IsEqualGUID(extended->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                is_pcm16 = IsEqualGUID(extended->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) &&
                    format->wBitsPerSample == 16;
            }
            if (!sample_rate_ || !channels_ || !format->nBlockAlign || (!is_float && !is_pcm16)) {
                hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
            } else {
                wcscpy_s(format_name_, is_float ? L"float32" : L"pcm16");
            }
        }
        if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, format, nullptr);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&buffer_frames_);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(audio_event);
        if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient),
            reinterpret_cast<void**>(&render));
        if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioClock),
            reinterpret_cast<void**>(&clock));
        if (SUCCEEDED(hr)) hr = clock->GetFrequency(&clock_frequency_);
        if (SUCCEEDED(hr) && !clock_frequency_) hr = AUDCLNT_E_INVALID_SIZE;
        if (SUCCEEDED(hr)) {
            hr = client->Start();
            client_started = SUCCEEDED(hr);
        }
        result_.store(hr);
        append_event(L"event=avsync_audio_renderer status=" +
            std::wstring(SUCCEEDED(hr) ? L"started" : L"failed") +
            L" mode=" + std::wstring(continuous_pcm_ ? L"continuous_low_level_pcm" : L"scheduled_markers") +
            L" hresult=" + std::to_wstring(static_cast<uint32_t>(hr)) +
            L" sample_rate_hz=" + std::to_wstring(sample_rate_) +
            L" channels=" + std::to_wstring(channels_) +
            L" format=" + format_name_ +
            L" buffer_frames=" + std::to_wstring(buffer_frames_) +
            L" clock_frequency=" + std::to_wstring(clock_frequency_) +
            L" timing=IAudioClock_QPC_100ns_and_current_padding");
        SetEvent(ready_event_);

        if (SUCCEEDED(hr)) {
            HANDLE waits[] = { stop_event_, audio_event };
            while (true) {
                const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (wait == WAIT_OBJECT_0) break;
                if (wait != WAIT_OBJECT_0 + 1) {
                    hr = HRESULT_FROM_WIN32(GetLastError());
                    break;
                }
                UINT32 padding = 0;
                hr = client->GetCurrentPadding(&padding);
                if (FAILED(hr) || padding > buffer_frames_) break;
                const UINT32 available = buffer_frames_ - padding;
                if (!available) continue;
                UINT64 device_position = 0;
                UINT64 qpc_100ns = 0;
                const HRESULT clock_result = clock->GetPosition(&device_position, &qpc_100ns);
                if (FAILED(clock_result)) { hr = clock_result; break; }
                if (clock_result == S_FALSE) ++inaccurate_clock_reads_;
                BYTE* data = nullptr;
                hr = render->GetBuffer(available, &data);
                if (FAILED(hr)) break;
                std::memset(data, 0, static_cast<size_t>(available) * format->nBlockAlign);
                if (continuous_pcm_) {
                    auto* floats = reinterpret_cast<float*>(data);
                    auto* pcm16 = reinterpret_cast<int16_t*>(data);
                    constexpr double kFrequencyHz = 440.0;
                    constexpr double kAmplitude = 0.005;
                    for (UINT32 frame = 0; frame < available; ++frame) {
                        const double phase = 2.0 * 3.14159265358979323846 * kFrequencyHz *
                            static_cast<double>(rendered_frames_ + frame) / sample_rate_;
                        const double value = kAmplitude * std::sin(phase);
                        for (uint32_t channel = 0; channel < channels_; ++channel) {
                            const size_t sample_index = static_cast<size_t>(frame) * channels_ + channel;
                            if (is_float) floats[sample_index] = static_cast<float>(value);
                            else pcm16[sample_index] = static_cast<int16_t>(32767.0 * value);
                        }
                    }
                    rendered_frames_ += available;
                }
                const int64_t origin_qpc = g_avsync_origin_qpc.load(std::memory_order_acquire);
                if (!continuous_pcm_ && origin_qpc > 0) {
                    const int64_t origin_100ns = static_cast<int64_t>(
                        static_cast<long double>(origin_qpc) * 10'000'000.0L / g_frequency.QuadPart);
                    const int64_t first_marker_100ns = origin_100ns + 10'000'000LL;
                    constexpr int64_t tone_duration_100ns = 1'000'000LL;
                    constexpr int64_t marker_period_100ns = 20'000'000LL;
                    const long double first_output_position = static_cast<long double>(device_position) +
                        static_cast<long double>(padding) * clock_frequency_ / sample_rate_;
                    const int64_t buffer_start_100ns = static_cast<int64_t>(qpc_100ns) +
                        static_cast<int64_t>((first_output_position - device_position) *
                            10'000'000.0L / clock_frequency_);
                    const int64_t buffer_last_sample_100ns = buffer_start_100ns +
                        static_cast<int64_t>(static_cast<uint64_t>(available - 1) * 10'000'000ULL / sample_rate_);
                    auto* floats = reinterpret_cast<float*>(data);
                    auto* pcm16 = reinterpret_cast<int16_t*>(data);
                    if (buffer_last_sample_100ns >= first_marker_100ns) {
                        const uint64_t first_marker_index = buffer_start_100ns > first_marker_100ns
                            ? static_cast<uint64_t>((buffer_start_100ns - first_marker_100ns) / marker_period_100ns) : 0;
                        const uint64_t last_marker_index = static_cast<uint64_t>(
                            (buffer_last_sample_100ns - first_marker_100ns) / marker_period_100ns);
                        for (uint64_t marker_index = first_marker_index; marker_index <= last_marker_index; ++marker_index) {
                            const int64_t marker_start = first_marker_100ns +
                                static_cast<int64_t>(marker_index) * marker_period_100ns;
                            const int64_t marker_end = marker_start + tone_duration_100ns;
                            const uint64_t first_frame = marker_start > buffer_start_100ns
                                ? static_cast<uint64_t>((marker_start - buffer_start_100ns) * sample_rate_ +
                                    10'000'000LL - 1) / 10'000'000ULL : 0;
                            const uint64_t end_frame = marker_end > buffer_start_100ns
                                ? static_cast<uint64_t>((marker_end - buffer_start_100ns) * sample_rate_ +
                                    10'000'000LL - 1) / 10'000'000ULL : 0;
                            const uint64_t first = (std::min)(first_frame, static_cast<uint64_t>(available));
                            const uint64_t end = (std::min)(end_frame, static_cast<uint64_t>(available));
                            if (first >= end) continue;
                            if (reported_marker_index_ != marker_index) {
                                reported_marker_index_ = marker_index;
                                ++rendered_markers_;
                                LARGE_INTEGER marker_fill_qpc{};
                                QueryPerformanceCounter(&marker_fill_qpc);
                                const int64_t target_qpc = origin_qpc +
                                    static_cast<int64_t>(g_frequency.QuadPart) +
                                    static_cast<int64_t>(marker_index) * 2 * g_frequency.QuadPart;
                                wchar_t marker_event[512]{};
                                swprintf_s(marker_event,
                                    L"event=avsync_audio_marker marker_id=%llu target_qpc=%lld target_qpc_100ns=%lld device_position=%llu clock_frequency=%llu clock_qpc_100ns=%llu estimated_output_qpc_100ns=%lld marker_buffer_fill_qpc=%lld first_tone_sample_offset_us=%lld padding_frames=%u clock_read=%ls",
                                    static_cast<unsigned long long>(marker_index + 1), target_qpc,
                                    marker_start,
                                    static_cast<unsigned long long>(device_position),
                                    static_cast<unsigned long long>(clock_frequency_),
                                    static_cast<unsigned long long>(qpc_100ns),
                                    buffer_start_100ns + static_cast<int64_t>(first * 10'000'000ULL / sample_rate_),
                                    static_cast<long long>(marker_fill_qpc.QuadPart),
                                    (buffer_start_100ns + static_cast<int64_t>(first * 10'000'000ULL / sample_rate_) - marker_start) / 10,
                                    padding,
                                    clock_result == S_OK ? L"accurate" : L"inaccurate");
                                append_event(marker_event);
                            }
                            for (uint64_t frame = first; frame < end; ++frame) {
                                const int64_t sample_qpc_100ns = buffer_start_100ns +
                                    static_cast<int64_t>(frame * 10'000'000ULL / sample_rate_);
                                const double phase = 2.0 * 3.14159265358979323846 * 1000.0 *
                                    static_cast<double>(sample_qpc_100ns - marker_start) / 10'000'000.0;
                                for (uint32_t channel = 0; channel < channels_; ++channel) {
                                    const size_t sample_index = static_cast<size_t>(frame) * channels_ + channel;
                                    if (is_float) floats[sample_index] = static_cast<float>(0.04 * std::sin(phase));
                                    else pcm16[sample_index] = static_cast<int16_t>(1310.0 * std::sin(phase));
                                }
                            }
                        }
                    }
                }
                hr = render->ReleaseBuffer(available, 0);
                if (FAILED(hr)) break;
            }
        }
        result_.store(hr);
        if (client && client_started) client->Stop();
        wchar_t end_event[192]{};
        swprintf_s(end_event, L"event=avsync_audio_renderer_end status=%ls hresult=%u mode=%ls tones_queued=%llu continuous_pcm_frames=%llu",
            SUCCEEDED(hr) ? L"stopped" : L"failed", static_cast<uint32_t>(hr),
            continuous_pcm_ ? L"continuous_low_level_pcm" : L"scheduled_markers",
            static_cast<unsigned long long>(rendered_markers_.load()),
            static_cast<unsigned long long>(rendered_frames_));
        append_event(end_event);
        if (format) CoTaskMemFree(format);
        if (clock) clock->Release();
        if (render) render->Release();
        if (client) client->Release();
        if (device) device->Release();
        if (enumerator) enumerator->Release();
        if (audio_event) CloseHandle(audio_event);
        CoUninitialize();
    }

    HANDLE ready_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    std::thread worker_;
    std::atomic<HRESULT> result_{ E_PENDING };
    std::atomic<uint64_t> rendered_markers_{ 0 };
    std::atomic<uint64_t> inaccurate_clock_reads_{ 0 };
    uint64_t reported_marker_index_ = UINT64_MAX;
    uint64_t rendered_frames_ = 0;
    bool continuous_pcm_ = false;
    uint64_t clock_frequency_ = 0;
    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t buffer_frames_ = 0;
    wchar_t format_name_[16] = L"unavailable";
};

void draw_avsync_marker(HDC dc) {
    RECT marker{ 16, 16, 112, 112 };
    HBRUSH brush = CreateSolidBrush(g_avsync_flash_active ? RGB(255, 255, 255) : RGB(16, 16, 16));
    FillRect(dc, &marker, brush);
    DeleteObject(brush);
    if (g_avsync_flash_active && g_avsync_painted_marker_id != g_avsync_marker_id) {
        LARGE_INTEGER painted{};
        QueryPerformanceCounter(&painted);
        wchar_t event[320]{};
        swprintf_s(event, L"event=avsync_visual_paint marker_id=%llu paint_completion_qpc=%lld qpc_frequency=%lld evidence=gdi_paint_completion_not_compositor_presentation",
            static_cast<unsigned long long>(g_avsync_marker_id), painted.QuadPart, g_frequency.QuadPart);
        append_event(event);
        g_avsync_painted_marker_id = g_avsync_marker_id;
    }
}

void draw_motion_shape(HDC dc, const RECT& rect) {
    const int width = (std::max)(1L, rect.right - rect.left);
    const int height = (std::max)(1L, rect.bottom - rect.top);
    const int x = static_cast<int>((g_update_index * 13) % static_cast<uint64_t>(width + 180)) - 90;
    const int y = height / 2 + static_cast<int>(80 * std::sin(static_cast<double>(g_update_index) / 19.0));
    HBRUSH marker = CreateSolidBrush(RGB(40, 160, 245));
    HBRUSH old = static_cast<HBRUSH>(SelectObject(dc, marker));
    Ellipse(dc, x, y - 70, x + 140, y + 70);
    SelectObject(dc, old);
    DeleteObject(marker);
}

LRESULT CALLBACK workload_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        if (g_scenario == Scenario::AvSync) {
            fill_background(dc, rect, g_continuous_motion ? kMotionWorkloadColor : RGB(16, 16, 16));
            if (g_continuous_motion) draw_motion_shape(dc, rect);
            draw_avsync_marker(dc);
        } else if (g_scenario == Scenario::Motion) {
            fill_background(dc, rect, RGB(24, 27, 33));
            draw_motion_shape(dc, rect);
        } else {
            draw_document(dc, rect, g_scenario == Scenario::Coding);
        }
        EndPaint(hwnd, &ps);
        ++g_paint_count;
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

bool parse_scenario(const std::wstring& value) {
    if (value == L"static") g_scenario = Scenario::Static;
    else if (value == L"fine-text") g_scenario = Scenario::FineText;
    else if (value == L"cursor") g_scenario = Scenario::Cursor;
    else if (value == L"scrolling") g_scenario = Scenario::Scrolling;
    else if (value == L"coding") g_scenario = Scenario::Coding;
    else if (value == L"motion") g_scenario = Scenario::Motion;
    else if (value == L"av-sync") g_scenario = Scenario::AvSync;
    else return false;
    return true;
}

bool parse_arg(int argc, wchar_t** argv, const wchar_t* name, std::wstring* value) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (wcscmp(argv[i], name) == 0) { *value = argv[i + 1]; return true; }
    }
    return false;
}
}

int wmain(int argc, wchar_t** argv) {
    std::wstring scenario, fps_text, duration_text, ready_path, start_path, stop_path;
    if (!parse_arg(argc, argv, L"--scenario", &scenario) || !parse_scenario(scenario) ||
        !parse_arg(argc, argv, L"--fps", &fps_text) ||
        !parse_arg(argc, argv, L"--duration", &duration_text) ||
        !parse_arg(argc, argv, L"--ready-file", &ready_path) ||
        !parse_arg(argc, argv, L"--start-file", &start_path) ||
        !parse_arg(argc, argv, L"--stop-file", &stop_path) ||
        !parse_arg(argc, argv, L"--events-file", &g_event_path)) return 2;
    parse_arg(argc, argv, L"--done-file", &g_done_path);
    const int fps = _wtoi(fps_text.c_str());
    const int duration_seconds = _wtoi(duration_text.c_str());
    if (fps < 0 || fps > 120 || duration_seconds < 2 || duration_seconds > 7200) return 2;
    if (((g_scenario == Scenario::Static || g_scenario == Scenario::FineText) && fps != 0) ||
        ((g_scenario != Scenario::Static && g_scenario != Scenario::FineText) && fps < 1)) return 2;
    g_fps = static_cast<uint32_t>(fps);

    bool continuous_pcm_arg = false;
    bool continuous_pcm_override = false;
    for (int index = 1; index < argc; ++index) {
        if (wcscmp(argv[index], L"--continuous-pcm") == 0) { continuous_pcm_arg = true; continuous_pcm_override = true; }
        else if (wcscmp(argv[index], L"--no-continuous-pcm") == 0) { continuous_pcm_arg = false; continuous_pcm_override = true; }
        else if (wcscmp(argv[index], L"--continuous-motion") == 0) g_continuous_motion = true;
    }

    wchar_t continuous_pcm_value[16]{};
    const DWORD continuous_pcm_length = GetEnvironmentVariableW(
        L"SR_BENCHMARK_CONTINUOUS_PCM", continuous_pcm_value,
        static_cast<DWORD>(std::size(continuous_pcm_value)));
    const bool continuous_pcm = continuous_pcm_override ? continuous_pcm_arg : (continuous_pcm_length > 0 &&
        (wcscmp(continuous_pcm_value, L"1") == 0 || _wcsicmp(continuous_pcm_value, L"true") == 0));

    QueryPerformanceFrequency(&g_frequency);
    if (g_frequency.QuadPart <= 0) return 3;
    AvSyncAudioRenderer avsync_audio;
    wchar_t build[4096]{};
    swprintf_s(build, L"event=hardware_build commit=%s working_tree=%s compiler=%s configuration=%s windows_sdk=%s target_arch=%s configured_flags=%s binary_role=benchmark_workload",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN, SR_BUILD_CONFIGURATION,
        SR_WINDOWS_SDK, SR_BUILD_ARCH, SR_BUILD_FLAGS);
    append_event(build);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW cls{};
    cls.lpfnWndProc = workload_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.lpszClassName = L"ScreenRecorderM0BenchmarkWorkload";
    if (!RegisterClassW(&cls)) return 4;
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, cls.lpszClassName,
        L"Synthetic Screen Recorder Benchmark Workload", WS_POPUP | WS_VISIBLE,
        0, 0, width, height, nullptr, nullptr, cls.hInstance, nullptr);
    if (!hwnd) return 5;
    UpdateWindow(hwnd);
    if ((g_scenario == Scenario::AvSync || continuous_pcm) && !avsync_audio.start(continuous_pcm)) {
        wchar_t failure[256]{};
        swprintf_s(failure, L"event=workload_error stage=wasapi_render_start hresult=%u",
            static_cast<uint32_t>(avsync_audio.result()));
        append_event(failure);
        DestroyWindow(hwnd);
        return 9;
    }
    if (!touch(ready_path)) { DestroyWindow(hwnd); return 6; }
    wchar_t event[512]{};
    swprintf_s(event, L"event=workload_ready pid=%lu scenario=%s workload_fps=%u display_pixels=%dx%d",
        GetCurrentProcessId(), scenario_name().c_str(), g_fps, width, height);
    append_event(event);

    const ULONGLONG ready_deadline = GetTickCount64() + 60000;
    while (!exists(start_path) && !exists(stop_path) && GetTickCount64() < ready_deadline) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(10);
    }
    if (!exists(start_path)) { DestroyWindow(hwnd); append_event(L"event=workload_exit reason=start_timeout_or_cancel"); return 7; }
    const uint64_t nominal_updates = g_fps ? static_cast<uint64_t>(g_fps) * duration_seconds : 1;
    uint64_t requested = nominal_updates, generated = 1, missed = 0;
    if (g_fps == 0) { requested = 1; generated = 1; }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t start_ticks = now.QuadPart;
    if (g_scenario == Scenario::AvSync) {
        g_avsync_origin_qpc.store(start_ticks, std::memory_order_release);
    }
    wchar_t started_event[256]{};
    swprintf_s(started_event, L"event=workload_started clock=QPC start_qpc=%lld qpc_frequency=%lld",
        start_ticks, g_frequency.QuadPart);
    append_event(started_event);
    int64_t next_slot = 1;
    int64_t next_avsync_marker = start_ticks + g_frequency.QuadPart;
    uint64_t avsync_markers_missed = 0;
    LARGE_INTEGER end_time{};
    end_time.QuadPart = start_ticks + static_cast<int64_t>(duration_seconds) * g_frequency.QuadPart;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    if (!timer) { DestroyWindow(hwnd); return 8; }
    bool finished = false;
    while (!finished) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { finished = true; break; }
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        if (finished || exists(stop_path)) break;
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= end_time.QuadPart) break;
        if (g_scenario == Scenario::AvSync) {
            if (g_avsync_flash_active && now.QuadPart >= g_avsync_flash_end_qpc) {
                g_avsync_flash_active = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (now.QuadPart >= next_avsync_marker) {
                const int64_t scheduled_qpc = next_avsync_marker;
                next_avsync_marker += 2 * g_frequency.QuadPart;
                ++g_avsync_marker_id;
                const int64_t lateness_ticks = now.QuadPart - scheduled_qpc;
                if (lateness_ticks <= g_frequency.QuadPart / 4) {
                    g_avsync_flash_active = true;
                    g_avsync_flash_end_qpc = now.QuadPart + (g_frequency.QuadPart * 150) / 1000;
                    wchar_t marker_event[512]{};
                    swprintf_s(marker_event, L"event=avsync_visual_marker marker_id=%llu target_qpc=%lld trigger_qpc=%lld qpc_frequency=%lld lateness_us=%lld flash_duration_ms=150 audio_timing=independent_IAudioClock_render_timeline",
                        static_cast<unsigned long long>(g_avsync_marker_id), scheduled_qpc, now.QuadPart,
                        g_frequency.QuadPart,
                        static_cast<long long>(lateness_ticks * 1'000'000LL / g_frequency.QuadPart));
                    append_event(marker_event);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    ++avsync_markers_missed;
                    wchar_t marker_event[320]{};
                    swprintf_s(marker_event, L"event=avsync_marker_missed marker_id=%llu scheduled_qpc=%lld observed_qpc=%lld qpc_frequency=%lld lateness_us=%lld",
                        static_cast<unsigned long long>(g_avsync_marker_id), scheduled_qpc, now.QuadPart,
                        g_frequency.QuadPart,
                        static_cast<long long>(lateness_ticks * 1'000'000LL / g_frequency.QuadPart));
                    append_event(marker_event);
                }
            }
        }
        if (g_fps == 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -10'000'000;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        const int64_t due_ticks = start_ticks + (next_slot * g_frequency.QuadPart) / g_fps;
        if (now.QuadPart >= due_ticks) {
            const int64_t slot_index = ((now.QuadPart - start_ticks) * static_cast<int64_t>(g_fps)) / g_frequency.QuadPart;
            const int64_t skipped = (std::max)(int64_t{ 0 }, slot_index - next_slot);
            missed += static_cast<uint64_t>(skipped);
            next_slot = slot_index + 1;
            ++g_update_index;
            ++generated;
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
            continue;
        }
        const int64_t remaining_ticks = due_ticks - now.QuadPart;
        const int64_t due_100ns = (remaining_ticks * 10'000'000LL) / g_frequency.QuadPart;
        LARGE_INTEGER due{};
        due.QuadPart = -(std::max)(int64_t{ 1 }, due_100ns);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    if (g_fps > 0 && !exists(stop_path) && !finished) {
        const int64_t last_due_slot = static_cast<int64_t>(nominal_updates) - 1;
        if (next_slot <= last_due_slot) missed += static_cast<uint64_t>(last_due_slot - next_slot + 1);
    }
    CancelWaitableTimer(timer);
    CloseHandle(timer);
    QueryPerformanceCounter(&now);
    const double elapsed = static_cast<double>(now.QuadPart - start_ticks) / g_frequency.QuadPart;
    swprintf_s(event, L"event=workload_summary pid=%lu scenario=%s workload_fps=%u continuous_pcm=%u continuous_motion=%u requested_updates=%llu generated_updates=%llu paint_completions=%llu missed_updates=%llu elapsed_seconds=%.6f qpc_frequency=%lld timing=absolute_qpc_deadlines",
        GetCurrentProcessId(), scenario_name().c_str(), g_fps, continuous_pcm ? 1U : 0U,
        g_continuous_motion ? 1U : 0U,
        static_cast<unsigned long long>(g_fps ? requested : nominal_updates),
        static_cast<unsigned long long>(generated), static_cast<unsigned long long>(g_paint_count),
        static_cast<unsigned long long>(missed), elapsed, g_frequency.QuadPart);
    append_event(event);
    if (continuous_pcm) {
        if (!g_done_path.empty()) {
            if (!touch(g_done_path)) {
                append_event(L"event=workload_error stage=completion_handshake");
                avsync_audio.stop();
                DestroyWindow(hwnd);
                UnregisterClassW(cls.lpszClassName, cls.hInstance);
                return 10;
            }
            // Keep the final synthetic image visible while the recorder
            // closes at the workload boundary. The runner acknowledges by
            // creating stop_path after its Stop action completes.
            const ULONGLONG handshake_deadline = GetTickCount64() + 100000;
            while (!exists(stop_path) && GetTickCount64() < handshake_deadline) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) break;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                Sleep(5);
            }
        }
        avsync_audio.stop();
        swprintf_s(event, L"event=benchmark_audio_summary mode=continuous_low_level_pcm sample_rate_hz=%u channels=%u format=%ls frequency_hz=440 amplitude=0.005 rendered_frames=%llu",
            avsync_audio.sample_rate(), avsync_audio.channels(), avsync_audio.format_name(),
            static_cast<unsigned long long>(avsync_audio.rendered_frames()));
        append_event(event);
    }
    if (g_scenario == Scenario::AvSync) {
        avsync_audio.stop();
        swprintf_s(event, L"event=avsync_summary tones_queued=%llu expected_markers=%llu missed_markers=%llu renderer_status=%ls inaccurate_clock_reads=%llu sample_rate_hz=%u channels=%u format=%ls buffer_frames=%u clock_frequency=%llu tone_frequency_hz=1000 tone_duration_ms=100 flash_duration_ms=150 marker_period_ms=2000 visual_evidence=gdi_paint_completion_not_presentation audio_evidence=IAudioClock_QPC_100ns_and_current_padding_queued_not_physical_presentation",
            static_cast<unsigned long long>(avsync_audio.rendered_markers()),
            static_cast<unsigned long long>(g_avsync_marker_id),
            static_cast<unsigned long long>(avsync_markers_missed),
            SUCCEEDED(avsync_audio.result()) ? L"success" : L"failure",
            static_cast<unsigned long long>(avsync_audio.inaccurate_clock_reads()),
            avsync_audio.sample_rate(), avsync_audio.channels(), avsync_audio.format_name(),
            avsync_audio.buffer_frames(),
            static_cast<unsigned long long>(avsync_audio.clock_frequency()));
        append_event(event);
    }
    DestroyWindow(hwnd);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    return 0;
}
