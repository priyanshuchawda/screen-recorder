// settings_dialog.cpp — Native, DPI-scaled settings dialog.

#include "app/settings_dialog.h"
#include "app/app_icon.h"
#include "app/ui_theme.h"
#include "utils/logging.h"

#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace sr {
namespace {

constexpr int IDC_RADIO_30 = 2001;
constexpr int IDC_RADIO_60 = 2002;
constexpr int IDC_EDIT_DIR = 2003;
constexpr int IDC_BTN_BROWSE = 2004;
constexpr int IDC_BTN_OK = 2005;
constexpr int IDC_BTN_CANCEL = 2006;
constexpr int IDC_CHK_CAMERA = 2009;
constexpr int IDC_COMBO_RES = 2010;
constexpr int IDC_CHK_ADAPTIVE = 2011;
constexpr int IDC_TITLE = 2012;
constexpr int IDC_SUBTITLE = 2013;
constexpr int IDC_VIDEO_HEADING = 2014;
constexpr int IDC_OUTPUT_HEADING = 2015;
constexpr int IDC_CAMERA_HELP = 2016;
constexpr int IDC_ADAPTIVE_HELP = 2017;
constexpr int IDC_RESOLUTION_LABEL = 2018;
constexpr int IDC_RESOLUTION_HELP = 2019;
constexpr int IDC_OUTPUT_HELP = 2020;
constexpr int IDC_COMBO_DEST = 2022;
constexpr int IDC_BTN_YT_CONNECT = 2024;
constexpr int IDC_CHK_TRANSCRIBE = 2025;
constexpr int IDC_TRANSCRIBE_HELP = 2026;
constexpr int IDM_RESOLUTION_FIRST = 2101;
constexpr int IDM_DEST_LOCAL = 2110;
constexpr int IDM_DEST_YOUTUBE = 2111;
constexpr int IDM_DEST_BOTH = 2112;
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
constexpr int kSettingsFooterDip = 642;
constexpr int kSettingsHeightDip = 740;
constexpr int kSettingsFooterRuleDip = 638;
#else
constexpr int kSettingsFooterDip = 642;
constexpr int kSettingsHeightDip = 740;
constexpr int kSettingsFooterRuleDip = 638;
#endif

constexpr COLORREF kCard = RGB(19, 23, 28);
constexpr COLORREF kCardBorder = RGB(45, 53, 63);

struct DlgState {
    AppSettings* settings = nullptr;
    bool ok = false;
    HWND hwnd = nullptr;
    HBRUSH bg_brush = nullptr;
    HBRUSH card_brush = nullptr;
    HBRUSH edit_brush = nullptr;
    HFONT ui_font = nullptr;
    HFONT heading_font = nullptr;
    HFONT title_font = nullptr;
    UINT dpi = USER_DEFAULT_SCREEN_DPI;
    uint32_t resolution_height = 480;
    bool youtube_destination = false;
    bool both_destination = false;
};

[[nodiscard]] int px(HWND hwnd, int dip) noexcept {
    const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : USER_DEFAULT_SCREEN_DPI;
    return MulDiv(dip, static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI),
                  USER_DEFAULT_SCREEN_DPI);
}

[[nodiscard]] HMENU ControlId(int id) noexcept {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

void EnableDarkTitleBar(HWND hwnd) noexcept {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

HWND AddControl(HWND parent, const wchar_t* klass,
                const wchar_t* text, DWORD style, int id) {
    return CreateWindowExW(0, klass, text, WS_CHILD | WS_VISIBLE | style,
                           0, 0, 0, 0, parent, ControlId(id),
                           GetModuleHandleW(nullptr), nullptr);
}

void SetChildFont(HWND hwnd, int id, HFONT font) noexcept {
    if (HWND child = GetDlgItem(hwnd, id)) {
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
}

void LayoutSettings(HWND hwnd) noexcept {
    RECT client{};
    GetClientRect(hwnd, &client);
    const int w = static_cast<int>(client.right);
    const int h = static_cast<int>(client.bottom);
    const int m = px(hwnd, 20);
    const int inner = px(hwnd, 16);
    const int card_w = std::max(px(hwnd, 300), w - m * 2);
    const int btn_h = px(hwnd, 36);
    const int footer_y = std::max(px(hwnd, kSettingsFooterDip), h - px(hwnd, 58));

    auto place = [hwnd](int id, int x, int y, int width, int height) {
        if (HWND child = GetDlgItem(hwnd, id)) {
            SetWindowPos(child, nullptr, x, y, width, height,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    };

    place(IDC_TITLE, m, px(hwnd, 18), card_w, px(hwnd, 29));
    place(IDC_SUBTITLE, m, px(hwnd, 48), card_w, px(hwnd, 22));

    const int video_y = px(hwnd, 86);
    place(IDC_VIDEO_HEADING, m + inner, video_y + px(hwnd, 14),
          card_w - inner * 2, px(hwnd, 24));
    place(IDC_RADIO_30, m + inner, video_y + px(hwnd, 48),
          card_w - inner * 2, px(hwnd, 26));
    place(IDC_RADIO_60, m + inner, video_y + px(hwnd, 80),
          card_w - inner * 2, px(hwnd, 26));
    place(IDC_RESOLUTION_LABEL, m + inner, video_y + px(hwnd, 121),
          px(hwnd, 95), px(hwnd, 30));
    place(IDC_COMBO_RES, m + inner + px(hwnd, 98), video_y + px(hwnd, 117),
          px(hwnd, 220), px(hwnd, 36));
    place(IDC_RESOLUTION_HELP, m + inner + px(hwnd, 335), video_y + px(hwnd, 121),
          std::max(px(hwnd, 120), card_w - inner * 2 - px(hwnd, 344)), px(hwnd, 34));
    place(IDC_CHK_ADAPTIVE, m + inner, video_y + px(hwnd, 164),
          card_w - inner * 2, px(hwnd, 26));
    place(IDC_ADAPTIVE_HELP, m + inner + px(hwnd, 26), video_y + px(hwnd, 190),
          card_w - inner * 2 - px(hwnd, 26), px(hwnd, 38));

    const int output_y = px(hwnd, 354);
    place(IDC_OUTPUT_HEADING, m + inner, output_y + px(hwnd, 13),
          card_w - inner * 2, px(hwnd, 24));
    place(IDC_EDIT_DIR, m + inner, output_y + px(hwnd, 45),
          std::max(px(hwnd, 180), card_w - inner * 2 - px(hwnd, 126)), px(hwnd, 34));
    place(IDC_BTN_BROWSE, m + card_w - inner - px(hwnd, 108), output_y + px(hwnd, 45),
          px(hwnd, 108), px(hwnd, 34));
    place(IDC_OUTPUT_HELP, m + inner, output_y + px(hwnd, 82),
          card_w - inner * 2, px(hwnd, 20));

    const int camera_y = px(hwnd, 466);
    place(IDC_CHK_CAMERA, m + inner, camera_y + px(hwnd, 14),
          card_w - inner * 2, px(hwnd, 26));
    place(IDC_CAMERA_HELP, m + inner + px(hwnd, 26), camera_y + px(hwnd, 40),
          card_w - inner * 2 - px(hwnd, 26), px(hwnd, 20));

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    place(IDC_CHK_CAMERA, m + inner, px(hwnd, 478), px(hwnd, 270), px(hwnd, 30));
    place(IDC_COMBO_DEST, m + inner + px(hwnd, 280), px(hwnd, 476), px(hwnd, 122), px(hwnd, 34));
    place(IDC_BTN_YT_CONNECT, m + inner + px(hwnd, 410), px(hwnd, 476),
          px(hwnd, 150), px(hwnd, 34));
#endif
    place(IDC_CHK_TRANSCRIBE, m + inner, px(hwnd, 552),
          card_w - inner * 2, px(hwnd, 28));
    place(IDC_TRANSCRIBE_HELP, m + inner + px(hwnd, 26), px(hwnd, 580),
          card_w - inner * 2 - px(hwnd, 26), px(hwnd, 36));

    const int buttons_w = px(hwnd, 208);
    const int buttons_x = w - m - buttons_w;
    place(IDC_BTN_CANCEL, buttons_x, footer_y, px(hwnd, 96), btn_h);
    place(IDC_BTN_OK, buttons_x + px(hwnd, 108), footer_y, px(hwnd, 100), btn_h);
}

} // namespace

std::wstring BrowseForOutputFolder(HWND parent, const std::wstring& initial) {
    struct BrowseResult { std::wstring path; } result;
    HANDLE completed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completed) return {};
    const bool parent_was_enabled = parent && IsWindowEnabled(parent);
    if (parent_was_enabled) EnableWindow(parent, FALSE);

    std::thread dialog_thread;
    try {
        dialog_thread = std::thread([&result, completed, parent, initial]() {
            struct SignalOnExit {
                HANDLE event;
                ~SignalOnExit() { SetEvent(event); }
            } signal{completed};
            const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (FAILED(apartment)) return;

            IFileOpenDialog* dialog = nullptr;
            HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
            if (SUCCEEDED(hr) && dialog) {
                FILEOPENDIALOGOPTIONS options{};
                hr = dialog->GetOptions(&options);
                if (SUCCEEDED(hr)) {
                    hr = dialog->SetOptions(options | FOS_PICKFOLDERS |
                        FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
                }
                if (SUCCEEDED(hr)) hr = dialog->SetTitle(L"Choose where recordings are saved");
                if (SUCCEEDED(hr)) hr = dialog->SetOkButtonLabel(L"Choose folder");
                if (SUCCEEDED(hr) && !initial.empty()) {
                    IShellItem* folder = nullptr;
                    if (SUCCEEDED(SHCreateItemFromParsingName(
                            initial.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
                        dialog->SetFolder(folder);
                        folder->Release();
                    }
                }
                if (SUCCEEDED(hr)) hr = dialog->Show(parent);
                if (SUCCEEDED(hr)) {
                    IShellItem* selected = nullptr;
                    if (SUCCEEDED(dialog->GetResult(&selected)) && selected) {
                        PWSTR path = nullptr;
                        if (SUCCEEDED(selected->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                            result.path = path;
                            CoTaskMemFree(path);
                        }
                        selected->Release();
                    }
                }
                dialog->Release();
            }
            CoUninitialize();
        });
    } catch (...) {
        if (parent_was_enabled) EnableWindow(parent, TRUE);
        CloseHandle(completed);
        return {};
    }

    while (WaitForSingleObject(completed, 0) != WAIT_OBJECT_0) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(1, &completed, INFINITE,
            QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_OBJECT_0 + 1) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_CLOSE && message.hwnd == parent) {
                    // Keep the modal owner alive until the folder dialog exits.
                    continue;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    dialog_thread.join();
    CloseHandle(completed);
    if (parent_was_enabled) {
        EnableWindow(parent, TRUE);
        SetActiveWindow(parent);
    }
    return result.path;
}

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
bool YouTubeAccountTokenExists() {
    wchar_t app_data[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(
        L"APPDATA", app_data, static_cast<DWORD>(std::size(app_data)));
    if (length == 0 || length >= std::size(app_data)) return false;
    return std::filesystem::exists(std::filesystem::path(app_data) /
        L"ScreenRecorder" / L"YouTube" / L"oauth.dpapi");
}

bool LaunchYouTubeAccountAction(HWND owner, bool connect) {
    std::wstring client_path;
    if (connect) {
        wchar_t client_file[MAX_PATH]{};
        const DWORD client_length = GetEnvironmentVariableW(
            L"SR_GOOGLE_OAUTH_CLIENT_FILE", client_file,
            static_cast<DWORD>(std::size(client_file)));
        if (client_length > 0 && client_length < std::size(client_file) &&
            GetFileAttributesW(client_file) != INVALID_FILE_ATTRIBUTES) {
            client_path = client_file;
        } else {
            wchar_t module_path[32768]{};
            const DWORD module_length = GetModuleFileNameW(nullptr, module_path,
                static_cast<DWORD>(std::size(module_path)));
            if (module_length > 0 && module_length < std::size(module_path)) {
                auto current = std::filesystem::path(module_path).parent_path();
                for (int depth = 0; depth < 8 && !current.empty(); ++depth) {
                    const auto candidate = current / L"_uploader" / L"credentials.json";
                    if (std::filesystem::is_regular_file(candidate)) {
                        client_path = candidate.wstring();
                        break;
                    }
                    current = current.parent_path();
                }
            }
        }
        if (client_path.empty()) {
            MessageBoxW(owner,
                L"Choose a Google Desktop OAuth client JSON through SR_GOOGLE_OAUTH_CLIENT_FILE, then reopen Settings. The client JSON is read locally and is not copied into the repository.",
                L"YouTube account setup", MB_ICONINFORMATION | MB_OK);
            return false;
        }
    }
    wchar_t executable[MAX_PATH]{};
    if (!SearchPathW(nullptr, L"uv.exe", nullptr,
                     static_cast<DWORD>(std::size(executable)), executable, nullptr)) {
        MessageBoxW(owner, L"uv was not found on PATH. See the project documentation for the worker command.",
                    L"YouTube account setup", MB_ICONWARNING | MB_OK);
        return false;
    }
    wchar_t module_path[32768]{};
    const DWORD module_length = GetModuleFileNameW(nullptr, module_path,
        static_cast<DWORD>(std::size(module_path)));
    if (module_length == 0 || module_length >= std::size(module_path)) return false;
    auto current = std::filesystem::path(module_path).parent_path();
    std::filesystem::path project_root;
    for (int depth = 0; depth < 6 && !current.empty(); ++depth) {
        if (std::filesystem::exists(current / L"tools" / L"youtube_worker" / L"__main__.py")) {
            project_root = current;
            break;
        }
        current = current.parent_path();
    }
    if (project_root.empty()) {
        MessageBoxW(owner, L"The optional YouTube worker source was not found beside this development build.",
                    L"YouTube account setup", MB_ICONWARNING | MB_OK);
        return false;
    }
    wchar_t python[MAX_PATH] = L"C:\\Python314\\python.exe";
    const DWORD python_length = GetEnvironmentVariableW(
        L"SR_YOUTUBE_WORKER_PYTHON", python, static_cast<DWORD>(std::size(python)));
    if (python_length >= std::size(python) ||
        GetFileAttributesW(python) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(owner, L"Set SR_YOUTUBE_WORKER_PYTHON to a Python 3.14 executable with the Google API packages installed.",
                    L"YouTube account setup", MB_ICONWARNING | MB_OK);
        return false;
    }
    std::wstring command = L"\"" + std::wstring(executable) +
        L"\" run --no-project --python \"" + python +
        L"\" -- python -m tools.youtube_worker " + (connect ? L"connect --client-file \"" + client_path + L"\"" : L"disconnect");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE null_device = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (null_device == INVALID_HANDLE_VALUE) return false;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_device;
    startup.hStdOutput = null_device;
    startup.hStdError = null_device;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable, command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, project_root.c_str(), &startup, &process)) {
        CloseHandle(null_device);
        MessageBoxW(owner, L"Could not start the uv YouTube account worker.",
                    L"YouTube account setup", MB_ICONERROR | MB_OK);
        return false;
    }
    CloseHandle(null_device);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}
#endif

namespace {

void DrawRoundRect(HDC dc, const RECT& rc, COLORREF fill, COLORREF border,
                   int radius, int border_width = 1) noexcept {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, border_width, border);
    if (!brush || !pen) {
        if (brush) DeleteObject(brush);
        if (pen) DeleteObject(pen);
        return;
    }
    const auto old_brush = SelectObject(dc, brush);
    const auto old_pen = SelectObject(dc, pen);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void DrawButton(const DRAWITEMSTRUCT& dis) noexcept {
    const bool disabled = (dis.itemState & ODS_DISABLED) != 0;
    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool hot = (dis.itemState & ODS_HOTLIGHT) != 0;
    const bool primary = dis.CtlID == IDC_BTN_OK;
    ui::ButtonRole role = primary ? ui::ButtonRole::Primary : ui::ButtonRole::Secondary;
    const ui::ButtonInteraction interaction = disabled ? ui::ButtonInteraction::Disabled
        : pressed ? ui::ButtonInteraction::Pressed
        : hot ? ui::ButtonInteraction::Hot : ui::ButtonInteraction::Normal;
    const auto visual = ui::button_visual(role, interaction);
    RECT rc = dis.rcItem;
    DrawRoundRect(dis.hDC, rc, visual.fill, visual.border,
                  px(dis.hwndItem, 8), px(dis.hwndItem, 1));
    wchar_t label[64]{};
    GetWindowTextW(dis.hwndItem, label, static_cast<int>(_countof(label)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, visual.text);
    if (dis.CtlID == IDC_COMBO_RES) {
        RECT text_rc = rc;
        text_rc.left += px(dis.hwndItem, 10);
        text_rc.right -= px(dis.hwndItem, 34);
        DrawTextW(dis.hDC, label, -1, &text_rc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        const int height = rc.bottom - rc.top;
        const int half = std::max(2, height / 8);
        const int cx = rc.right - px(dis.hwndItem, 17);
        const int cy = rc.top + height / 2;
        HPEN pen = CreatePen(PS_SOLID, std::max(1, px(dis.hwndItem, 1)), visual.text);
        if (pen) {
            const HGDIOBJ old = SelectObject(dis.hDC, pen);
            MoveToEx(dis.hDC, cx - half, cy - half / 3, nullptr);
            LineTo(dis.hDC, cx, cy + half / 3);
            LineTo(dis.hDC, cx + half, cy - half / 3);
            SelectObject(dis.hDC, old);
            DeleteObject(pen);
        }
    } else {
        DrawTextW(dis.hDC, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (dis.itemState & ODS_FOCUS) {
        InflateRect(&rc, -px(dis.hwndItem, 4), -px(dis.hwndItem, 4));
        DrawFocusRect(dis.hDC, &rc);
    }
}

void DrawChoice(HDC dc, HWND control, RECT item) noexcept {
    const int id = GetDlgCtrlID(control);
    const bool radio = id == IDC_RADIO_30 || id == IDC_RADIO_60;
    const bool checked = SendMessageW(control, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool disabled = !IsWindowEnabled(control);
    const int box = px(control, 18);
    HBRUSH background = CreateSolidBrush(kCard);
    FillRect(dc, &item, background);
    DeleteObject(background);
    const int x = item.left + px(control, 2);
    const int y = item.top + (item.bottom - item.top - box) / 2;
    RECT mark{x, y, x + box, y + box};
    const COLORREF border = disabled ? ui::kBorder : checked ? ui::kAccent : ui::kBorderStrong;
    DrawRoundRect(dc, mark, ui::kSurfaceRaised, border,
                  radio ? box : px(control, 5), px(control, 1));
    if (checked) {
        if (radio) {
            RECT dot{ x + box / 3, y + box / 3, x + box - box / 3, y + box - box / 3 };
            HBRUSH dot_brush = CreateSolidBrush(ui::kAccentHot);
            const auto old_dot_brush = SelectObject(dc, dot_brush);
            const auto old_dot_pen = SelectObject(dc, GetStockObject(NULL_PEN));
            Ellipse(dc, dot.left, dot.top, dot.right, dot.bottom);
            SelectObject(dc, old_dot_pen);
            SelectObject(dc, old_dot_brush);
            DeleteObject(dot_brush);
        } else {
            HPEN pen = CreatePen(PS_SOLID, px(control, 2), ui::kTextStrong);
            const auto old = SelectObject(dc, pen);
            MoveToEx(dc, x + px(control, 4), y + box / 2, nullptr);
            LineTo(dc, x + box / 2 - 1, y + box - px(control, 4));
            LineTo(dc, x + box - px(control, 3), y + px(control, 4));
            SelectObject(dc, old);
            DeleteObject(pen);
        }
    }
    RECT text_rc = item;
    text_rc.left = mark.right + px(control, 10);
    wchar_t label[256]{};
    GetWindowTextW(control, label, static_cast<int>(_countof(label)));
    const HFONT font = reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0));
    const HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? ui::kTextDisabled : ui::kText);
    DrawTextW(dc, label, -1, &text_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (GetFocus() == control) {
        InflateRect(&text_rc, -px(control, 2), -px(control, 2));
        DrawFocusRect(dc, &text_rc);
    }
    if (old_font) SelectObject(dc, old_font);
}

LRESULT CALLBACK SettingsChoiceSubclassProc(HWND control, UINT message, WPARAM wp,
                                             LPARAM lp, UINT_PTR subclass_id,
                                             DWORD_PTR /*ref_data*/) {
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(control, &ps);
        RECT rc{};
        GetClientRect(control, &rc);
        DrawChoice(dc, control, rc);
        EndPaint(control, &ps);
        return 0;
    }
    if (message == WM_PRINTCLIENT) {
        RECT rc{};
        GetClientRect(control, &rc);
        DrawChoice(reinterpret_cast<HDC>(wp), control, rc);
        return 0;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(control, SettingsChoiceSubclassProc, subclass_id);
    return DefSubclassProc(control, message, wp, lp);
}

void DestroyDialogTheme(DlgState* state) noexcept {
    if (!state) return;
    for (HBRUSH* brush : {&state->bg_brush, &state->card_brush, &state->edit_brush}) {
        if (*brush) { DeleteObject(*brush); *brush = nullptr; }
    }
    for (HFONT* font : {&state->ui_font, &state->heading_font, &state->title_font}) {
        if (*font) { DeleteObject(*font); *font = nullptr; }
    }
}

void RecreateFonts(DlgState* state, UINT dpi) noexcept {
    if (!state) return;
    const int scale = static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
    auto make = [scale](int dip, int weight) {
        return CreateFontW(-MulDiv(dip, scale, USER_DEFAULT_SCREEN_DPI), 0, 0, 0,
            weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
            L"Segoe UI");
    };
    if (state->ui_font) DeleteObject(state->ui_font);
    if (state->heading_font) DeleteObject(state->heading_font);
    if (state->title_font) DeleteObject(state->title_font);
    state->ui_font = make(14, FW_NORMAL);
    state->heading_font = make(15, FW_SEMIBOLD);
    state->title_font = make(22, FW_SEMIBOLD);
    if (state->hwnd) {
        for (int id : {IDC_RADIO_30, IDC_RADIO_60, IDC_EDIT_DIR, IDC_BTN_BROWSE,
                       IDC_BTN_OK, IDC_BTN_CANCEL, IDC_CHK_CAMERA, IDC_COMBO_RES,
                       IDC_CHK_ADAPTIVE, IDC_RESOLUTION_LABEL, IDC_RESOLUTION_HELP,
                       IDC_ADAPTIVE_HELP, IDC_CAMERA_HELP, IDC_OUTPUT_HELP,
                       IDC_SUBTITLE, IDC_COMBO_DEST, IDC_BTN_YT_CONNECT,
                       IDC_CHK_TRANSCRIBE, IDC_TRANSCRIBE_HELP})
            SetChildFont(state->hwnd, id, state->ui_font);
        for (int id : {IDC_VIDEO_HEADING, IDC_OUTPUT_HEADING})
            SetChildFont(state->hwnd, id, state->heading_font);
        SetChildFont(state->hwnd, IDC_TITLE, state->title_font);
    }
}

void CreateControls(HWND hwnd, DlgState* state) {
    state->dpi = GetDpiForWindow(hwnd);
    if (!state->dpi) state->dpi = USER_DEFAULT_SCREEN_DPI;
    state->bg_brush = CreateSolidBrush(ui::kWindowBackground);
    state->card_brush = CreateSolidBrush(kCard);
    state->edit_brush = CreateSolidBrush(ui::kSurface);
    EnableDarkTitleBar(hwnd);

    AddControl(hwnd, L"STATIC", L"Settings", SS_LEFT, IDC_TITLE);
    AddControl(hwnd, L"STATIC", L"Choose your recording quality and where files are saved.",
               SS_LEFT, IDC_SUBTITLE);
    AddControl(hwnd, L"STATIC", L"VIDEO QUALITY", SS_LEFT, IDC_VIDEO_HEADING);
    HWND radio_30 = AddControl(hwnd, L"BUTTON", L"30 FPS  ·  Recommended for battery life",
               BS_AUTORADIOBUTTON | WS_TABSTOP | WS_GROUP, IDC_RADIO_30);
    HWND radio_60 = AddControl(hwnd, L"BUTTON", L"60 FPS  ·  Smoother motion, larger files",
               BS_AUTORADIOBUTTON | WS_TABSTOP, IDC_RADIO_60);
    SetWindowSubclass(radio_30, SettingsChoiceSubclassProc, 1, 0);
    SetWindowSubclass(radio_60, SettingsChoiceSubclassProc, 1, 0);
    CheckRadioButton(hwnd, IDC_RADIO_30, IDC_RADIO_60,
                     state->settings->fps == 60 ? IDC_RADIO_60 : IDC_RADIO_30);

    AddControl(hwnd, L"STATIC", L"Resolution", SS_LEFT | SS_CENTERIMAGE, IDC_RESOLUTION_LABEL);
    state->resolution_height = state->settings->resolution_height;
    const auto selected_resolution =
        recording_resolution_for_height(state->resolution_height);
    wchar_t selected_label[64]{};
    _snwprintf_s(selected_label, _countof(selected_label), _TRUNCATE,
        L"%up  (%u × %u)", state->resolution_height,
        selected_resolution.width, selected_resolution.height);
    AddControl(hwnd, L"BUTTON", selected_label, BS_OWNERDRAW | WS_TABSTOP,
               IDC_COMBO_RES);
    AddControl(hwnd, L"STATIC", L"Higher quality, larger files.",
               SS_LEFT | SS_CENTERIMAGE, IDC_RESOLUTION_HELP);

    HWND adaptive = AddControl(hwnd, L"BUTTON", L"Adaptive cadence (experimental)",
               BS_AUTOCHECKBOX | WS_TABSTOP, IDC_CHK_ADAPTIVE);
    SetWindowSubclass(adaptive, SettingsChoiceSubclassProc, 1, 0);
    CheckDlgButton(hwnd, IDC_CHK_ADAPTIVE,
        state->settings->adaptive_recording_enabled ? BST_CHECKED : BST_UNCHECKED);
    AddControl(hwnd, L"STATIC", L"Reduces capture work on static screens. Requires Quick Sync.",
               SS_LEFT, IDC_ADAPTIVE_HELP);

    AddControl(hwnd, L"STATIC", L"SAVE LOCATION", SS_LEFT, IDC_OUTPUT_HEADING);
    AddControl(hwnd, L"EDIT", state->settings->output_dir.c_str(),
               WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDIT_DIR);
    AddControl(hwnd, L"BUTTON", L"Browse…", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_BROWSE);
    AddControl(hwnd, L"STATIC", L"Leave empty to use Videos\\Recordings.",
               SS_LEFT, IDC_OUTPUT_HELP);

    HWND camera = AddControl(hwnd, L"BUTTON", L"Show camera overlay when the app starts",
               BS_AUTOCHECKBOX | WS_TABSTOP, IDC_CHK_CAMERA);
    SetWindowSubclass(camera, SettingsChoiceSubclassProc, 1, 0);
    CheckDlgButton(hwnd, IDC_CHK_CAMERA,
        state->settings->camera_overlay_enabled ? BST_CHECKED : BST_UNCHECKED);
    AddControl(hwnd, L"STATIC", L"You can still control the camera while recording.",
               SS_LEFT, IDC_CAMERA_HELP);
    HWND transcribe = AddControl(hwnd, L"BUTTON",
        L"Automatically transcribe completed recordings (English)",
        BS_AUTOCHECKBOX | WS_TABSTOP, IDC_CHK_TRANSCRIBE);
    SetWindowSubclass(transcribe, SettingsChoiceSubclassProc, 1, 0);
    CheckDlgButton(hwnd, IDC_CHK_TRANSCRIBE,
        state->settings->automatic_transcription_enabled ? BST_CHECKED : BST_UNCHECKED);
    AddControl(hwnd, L"STATIC",
        L"Runs the local OpenVINO model after recording. Configure your existing uv Python and model paths if needed.",
        SS_LEFT, IDC_TRANSCRIBE_HELP);
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    state->youtube_destination = state->settings->youtube_destination;
    state->both_destination = state->settings->both_destination;
    AddControl(hwnd, L"BUTTON", state->both_destination ? L"Both" :
                   (state->youtube_destination ? L"YouTube" : L"Local"),
               BS_OWNERDRAW | WS_TABSTOP, IDC_COMBO_DEST);
    AddControl(hwnd, L"BUTTON", YouTubeAccountTokenExists()
                   ? L"Disconnect account" : L"Connect YouTube account",
               BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_YT_CONNECT);
#endif
    AddControl(hwnd, L"BUTTON", L"Cancel", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_CANCEL);
    AddControl(hwnd, L"BUTTON", L"Save changes", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_OK);

    RecreateFonts(state, state->dpi);
    LayoutSettings(hwnd);
}

LRESULT CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* state = reinterpret_cast<DlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        state = static_cast<DlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        if (state) { state->hwnd = hwnd; }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_CREATE:
        CreateControls(hwnd, state);
        return 0;
    case WM_ERASEBKGND: {
        RECT rc{}; GetClientRect(hwnd, &rc);
        FillRect(reinterpret_cast<HDC>(wp), &rc,
                 state && state->bg_brush ? state->bg_brush : GetSysColorBrush(COLOR_WINDOW));
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        const int m = px(hwnd, 20);
        RECT client{}; GetClientRect(hwnd, &client);
        const int card_w = std::max(px(hwnd, 300), static_cast<int>(client.right) - m * 2);
        const int radius = px(hwnd, 12);
        for (const RECT card : {RECT{m, px(hwnd, 86), m + card_w, px(hwnd, 340)},
                                RECT{m, px(hwnd, 354), m + card_w, px(hwnd, 456)},
                                RECT{m, px(hwnd, 466), m + card_w, px(hwnd, 526)},
                                RECT{m, px(hwnd, 536), m + card_w, px(hwnd, 626)}})
            DrawRoundRect(dc, card, kCard, kCardBorder, radius, px(hwnd, 1));
        RECT rule{m, px(hwnd, 78), client.right - m, px(hwnd, 79)};
        HBRUSH rule_brush = CreateSolidBrush(ui::kBorder);
        FillRect(dc, &rule, rule_brush);
        RECT footer{m, px(hwnd, kSettingsFooterRuleDip), client.right - m,
                    px(hwnd, kSettingsFooterRuleDip + 1)};
        FillRect(dc, &footer, rule_brush);
        DeleteObject(rule_brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkMode(dc, TRANSPARENT);
        const HWND control = reinterpret_cast<HWND>(lp);
        const int id = GetDlgCtrlID(control);
        SetTextColor(dc, id == IDC_SUBTITLE || id == IDC_ADAPTIVE_HELP ||
                            id == IDC_CAMERA_HELP || id == IDC_OUTPUT_HELP ||
                            id == IDC_RESOLUTION_HELP || id == IDC_TRANSCRIBE_HELP
                            ? ui::kTextMuted : ui::kText);
        if (id != IDC_TITLE && id != IDC_SUBTITLE) {
            SetBkMode(dc, OPAQUE);
            SetBkColor(dc, kCard);
            return reinterpret_cast<INT_PTR>(state && state->card_brush
                ? state->card_brush : GetSysColorBrush(COLOR_WINDOW));
        }
        SetBkMode(dc, TRANSPARENT);
        return reinterpret_cast<INT_PTR>(state && state->bg_brush
            ? state->bg_brush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, ui::kSurface);
        SetTextColor(dc, ui::kText);
        return reinterpret_cast<INT_PTR>(state && state->edit_brush
            ? state->edit_brush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_DRAWITEM: {
        const auto& dis = *reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
        if (ui::draw_dark_menu_item(dis, state ? state->ui_font : nullptr,
                                    GetDpiForWindow(hwnd))) return TRUE;
        DrawButton(dis);
        return TRUE;
    }
    case WM_MEASUREITEM: {
        auto& measure = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        if (ui::measure_dark_menu_item(measure, state ? state->ui_font : nullptr,
                                       GetDpiForWindow(hwnd))) return TRUE;
        break;
    }
    case WM_DPICHANGED: {
        const UINT dpi = HIWORD(wp);
        state->dpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
        const auto* suggested = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        RecreateFonts(state, state->dpi);
        LayoutSettings(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BTN_BROWSE: {
            wchar_t current[MAX_PATH]{};
            GetDlgItemTextW(hwnd, IDC_EDIT_DIR, current, MAX_PATH);
            const auto selected = BrowseForOutputFolder(hwnd, current);
            if (!selected.empty()) SetDlgItemTextW(hwnd, IDC_EDIT_DIR, selected.c_str());
            return 0;
        }
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        case IDC_BTN_YT_CONNECT:
            if (LaunchYouTubeAccountAction(hwnd, !YouTubeAccountTokenExists())) {
                SetDlgItemTextW(hwnd, IDC_CAMERA_HELP,
                    YouTubeAccountTokenExists()
                      ? L"Disconnect request started. Reopen Settings to refresh account status."
                      : L"Google sign-in opened in your browser. Finish the flow there to connect.");
            }
            return 0;
#endif
        case IDC_BTN_OK: {
            if (state && state->settings) {
                state->settings->fps = IsDlgButtonChecked(hwnd, IDC_RADIO_60) == BST_CHECKED
                    ? 60u : 30u;
                state->settings->set_resolution(state->resolution_height);
                state->settings->bitrate_bps = AppSettings::compute_bitrate(
                    state->settings->fps, state->settings->resolution_height);
                wchar_t directory[MAX_PATH]{};
                GetDlgItemTextW(hwnd, IDC_EDIT_DIR, directory, MAX_PATH);
                state->settings->output_dir = directory;
                state->settings->camera_overlay_enabled =
                    IsDlgButtonChecked(hwnd, IDC_CHK_CAMERA) == BST_CHECKED;
                state->settings->adaptive_recording_enabled =
                    IsDlgButtonChecked(hwnd, IDC_CHK_ADAPTIVE) == BST_CHECKED;
                state->settings->youtube_destination = state->youtube_destination;
                state->settings->both_destination = state->both_destination;
                state->settings->automatic_transcription_enabled =
                    IsDlgButtonChecked(hwnd, IDC_CHK_TRANSCRIBE) == BST_CHECKED;
                state->ok = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case IDC_BTN_CANCEL:
            DestroyWindow(hwnd);
            return 0;
        case IDC_COMBO_RES: {
            if (!state) return 0;
            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;
            const HBRUSH menu_background = ui::set_dark_menu_background(menu);
            constexpr uint32_t heights[]{360, 480, 720, 1080};
            std::array<ui::MenuItemData, std::size(heights)> items{};
            std::array<std::array<wchar_t, 64>, std::size(heights)> labels{};
            UINT current_item = IDM_RESOLUTION_FIRST;
            for (size_t i = 0; i < std::size(heights); ++i) {
                const auto resolution = recording_resolution_for_height(heights[i]);
                auto& item = items[i];
                auto& label = labels[i];
                _snwprintf_s(label.data(), label.size(), _TRUNCATE,
                    L"%up  (%u × %u)", heights[i], resolution.width, resolution.height);
                item.label = label.data();
                const UINT id = IDM_RESOLUTION_FIRST + static_cast<UINT>(i);
                AppendMenuW(menu, MF_OWNERDRAW |
                    (heights[i] == state->resolution_height ? MF_CHECKED : 0), id,
                    reinterpret_cast<LPCWSTR>(&item));
                if (heights[i] == state->resolution_height) current_item = id;
            }
            SetMenuDefaultItem(menu, current_item, FALSE);
            RECT button{};
            UINT selected = 0;
            if (GetWindowRect(GetDlgItem(hwnd, IDC_COMBO_RES), &button)) {
                selected = TrackPopupMenu(menu,
                    TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                    button.left, button.bottom, 0, hwnd, nullptr);
            }
            DestroyMenu(menu);
            if (menu_background) DeleteObject(menu_background);
            if (selected >= IDM_RESOLUTION_FIRST &&
                selected < IDM_RESOLUTION_FIRST + std::size(heights)) {
                state->resolution_height = heights[selected - IDM_RESOLUTION_FIRST];
                const auto resolution =
                    recording_resolution_for_height(state->resolution_height);
                wchar_t label[64]{};
                _snwprintf_s(label, _countof(label), _TRUNCATE,
                    L"%up  (%u × %u)", state->resolution_height,
                    resolution.width, resolution.height);
                SetWindowTextW(GetDlgItem(hwnd, IDC_COMBO_RES), label);
                InvalidateRect(GetDlgItem(hwnd, IDC_COMBO_RES), nullptr, TRUE);
            }
            return 0;
        }
        case IDC_COMBO_DEST: {
            if (!state) return 0;
            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;
            const HBRUSH menu_background = ui::set_dark_menu_background(menu);
            ui::MenuItemData local{L"Local"};
            ui::MenuItemData youtube{L"YouTube  ·  Cloud only"};
            ui::MenuItemData both{L"Both  ·  Local + YouTube"};
            const bool local_selected = !state->youtube_destination && !state->both_destination;
            AppendMenuW(menu, MF_OWNERDRAW | (local_selected ? MF_CHECKED : 0),
                        IDM_DEST_LOCAL, reinterpret_cast<LPCWSTR>(&local));
            AppendMenuW(menu, MF_OWNERDRAW | (state->youtube_destination ? MF_CHECKED : 0),
                        IDM_DEST_YOUTUBE, reinterpret_cast<LPCWSTR>(&youtube));
            AppendMenuW(menu, MF_OWNERDRAW | (state->both_destination ? MF_CHECKED : 0),
                        IDM_DEST_BOTH, reinterpret_cast<LPCWSTR>(&both));
            RECT button{};
            UINT selected = 0;
            if (GetWindowRect(GetDlgItem(hwnd, IDC_COMBO_DEST), &button)) {
                selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN |
                    TPM_TOPALIGN | TPM_RIGHTBUTTON, button.left, button.bottom,
                    0, hwnd, nullptr);
            }
            DestroyMenu(menu);
            if (menu_background) DeleteObject(menu_background);
            if (selected == IDM_DEST_LOCAL || selected == IDM_DEST_YOUTUBE ||
                selected == IDM_DEST_BOTH) {
                state->youtube_destination = selected == IDM_DEST_YOUTUBE;
                state->both_destination = selected == IDM_DEST_BOTH;
                SetWindowTextW(GetDlgItem(hwnd, IDC_COMBO_DEST),
                    state->both_destination ? L"Both" :
                    (state->youtube_destination ? L"YouTube" : L"Local"));
                InvalidateRect(GetDlgItem(hwnd, IDC_COMBO_DEST), nullptr, TRUE);
            }
            return 0;
        }
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        DestroyDialogTheme(state);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowSettingsDialog(HWND parent, AppSettings& settings) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = SettingsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"SRSettingsDialog";
        wc.hIcon = load_app_icon(wc.hInstance);
        wc.hIconSm = load_app_icon(wc.hInstance,
            GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()),
            GetSystemMetricsForDpi(SM_CYSMICON, GetDpiForSystem()));
        if (!RegisterClassExW(&wc)) {
            SR_LOG_ERROR(L"RegisterClassEx for SettingsDialog failed: %u", GetLastError());
            return false;
        }
        registered = true;
    }

    const UINT dpi = parent ? GetDpiForWindow(parent) : GetDpiForSystem();
    const int scale = static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
    const int dlg_w = MulDiv(640, scale, USER_DEFAULT_SCREEN_DPI);
    const int dlg_h = MulDiv(kSettingsHeightDip, scale, USER_DEFAULT_SCREEN_DPI);
    RECT work_area{};
    const HMONITOR monitor = MonitorFromWindow(parent, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitor_info{};
    monitor_info.cbSize = sizeof(monitor_info);
    if (monitor && GetMonitorInfoW(monitor, &monitor_info)) {
        work_area = monitor_info.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    }
    const int work_w = work_area.right - work_area.left;
    const int work_h = work_area.bottom - work_area.top;
    const int x = work_area.left + std::max(0, (work_w - dlg_w) / 2);
    const int y = work_area.top + std::max(0, (work_h - dlg_h) / 2);
    DlgState state{};
    state.settings = &settings;

    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW,
        L"SRSettingsDialog", L"Recording Settings",
        WS_CAPTION | WS_SYSMENU | WS_POPUP,
        x, y, dlg_w, dlg_h, parent, nullptr, GetModuleHandleW(nullptr), &state);
    if (!dlg) {
        SR_LOG_ERROR(L"CreateWindowEx for SettingsDialog failed: %u", GetLastError());
        return false;
    }
    if (parent) EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    SetFocus(GetDlgItem(dlg, IDC_RADIO_30));

    MSG msg{};
    int result = 0;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (result == -1) SR_LOG_ERROR(L"Settings dialog message loop failed: %u", GetLastError());
    if (parent) {
        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
    }
    return state.ok;
}

} // namespace sr
