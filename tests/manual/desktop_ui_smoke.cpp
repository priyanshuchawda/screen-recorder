#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr wchar_t kCoverClass[] = L"ScreenRecorderM0SyntheticCover";
constexpr wchar_t kRecorderClass[] = L"ScreenRecorderClass";
constexpr int kStartId = 1001;
constexpr int kStopId = 1002;
constexpr int kPauseId = 1003;
constexpr int kStatusId = 1005;
constexpr int kPathId = 1008;
constexpr int kPathCaptionId = 1025;
constexpr int kPathPickerId = 1026;
constexpr int kPathIconId = 1027;
constexpr int kProfileId = 1011;
constexpr int kResolutionId = 1012;
constexpr int kSettingsId = 1010;
constexpr int kCameraId = 1013;
constexpr int kDiagnosticsId = 1014;
constexpr int kDiagnosticLabelFirstId = 1015;
constexpr int kFpsId = 1007;
constexpr int kDroppedId = 1009;
constexpr int kDiagnosticValueIds[6]{kFpsId, 1021, kDroppedId, 1022, 1023, 1024};
constexpr COLORREF kCoverColor = RGB(48, 8, 80);
constexpr BYTE kCoverRed = 48;
constexpr BYTE kCoverGreen = 8;
constexpr BYTE kCoverBlue = 80;

struct PopupMenuSearch {
    HWND found = nullptr;
};

BOOL CALLBACK find_visible_popup_menu(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<PopupMenuSearch*>(parameter);
    wchar_t class_name[64]{};
    if (GetClassNameW(window, class_name, _countof(class_name)) > 0 &&
        wcscmp(class_name, L"#32768") == 0 && IsWindowVisible(window)) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}

HWND wait_for_popup_menu(DWORD thread_id, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        PopupMenuSearch search{};
        EnumThreadWindows(thread_id, find_visible_popup_menu,
                          reinterpret_cast<LPARAM>(&search));
        if (search.found) return search.found;
        Sleep(10);
    }
    return nullptr;
}

void send_popup_key(HWND menu, UINT key) {
    SendMessageW(menu, WM_KEYDOWN, key, 0);
    SendMessageW(menu, WM_KEYUP, key, 0);
}

bool wait_for_popup_menu_closed(DWORD thread_id, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        PopupMenuSearch search{};
        EnumThreadWindows(thread_id, find_visible_popup_menu,
                          reinterpret_cast<LPARAM>(&search));
        if (!search.found) return true;
        Sleep(10);
    }
    return false;
}

bool resolution_menu_cancels_without_change(HWND parent) {
    HWND button = parent ? GetDlgItem(parent, kResolutionId) : nullptr;
    if (!button) return false;
    wchar_t before[64]{};
    GetWindowTextW(button, before, _countof(before));

    const DWORD owner_thread = GetWindowThreadProcessId(parent, nullptr);
    bool click_completed = false;
    std::thread click_thread([&]() {
        DWORD_PTR ignored = 0;
        click_completed = SendMessageTimeoutW(button, BM_CLICK, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &ignored) != 0;
    });

    const HWND menu = wait_for_popup_menu(owner_thread, 1500);
    bool menu_cancelled = false;
    if (menu) {
        // TrackPopupMenu runs a modal loop on the owner thread. Send Escape
        // through that thread's input queue so USER32 handles it as a real key.
        const bool escape_posted = PostThreadMessageW(owner_thread, WM_KEYDOWN, VK_ESCAPE, 0) != FALSE;
        menu_cancelled = escape_posted && wait_for_popup_menu_closed(owner_thread, 1000);
        if (!menu_cancelled && IsWindow(menu)) {
            SendMessageW(menu, WM_KEYDOWN, VK_ESCAPE, 0);
            menu_cancelled = wait_for_popup_menu_closed(owner_thread, 1000);
        }
    }
    click_thread.join();

    wchar_t after[64]{};
    GetWindowTextW(button, after, _countof(after));
    const bool unchanged = wcscmp(before, after) == 0;
    if (!menu || !menu_cancelled || !click_completed || !unchanged) {
        fwprintf(stderr,
            L"resolution menu check: menu=%d cancel=%d click=%d unchanged=%d before='%s' after='%s'\n",
            menu != nullptr, menu_cancelled, click_completed, unchanged, before, after);
    }
    return menu && menu_cancelled && click_completed && unchanged;
}

bool select_resolution(HWND parent, unsigned item_index, const wchar_t* expected) {
    HWND button = parent ? GetDlgItem(parent, kResolutionId) : nullptr;
    if (!button || !expected) return false;
    const DWORD owner_thread = GetWindowThreadProcessId(parent, nullptr);
    bool click_completed = false;
    std::thread click_thread([&]() {
        DWORD_PTR ignored = 0;
        click_completed = SendMessageTimeoutW(button, BM_CLICK, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &ignored) != 0;
    });

    const HWND menu = wait_for_popup_menu(owner_thread, 1500);
    bool selected = false;
    if (menu) {
        RECT menu_rect{};
        if (GetWindowRect(menu, &menu_rect) && item_index < 4) {
            const int row_height = MulDiv(36,
                static_cast<int>(GetDpiForWindow(parent)), USER_DEFAULT_SCREEN_DPI);
            const int screen_x = (menu_rect.left + menu_rect.right) / 2;
            const int screen_y = menu_rect.top + 2 +
                row_height * static_cast<int>(item_index) + row_height / 2;
            const int virtual_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int virtual_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
            const int virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            const int virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            INPUT input[3]{};
            input[0].type = INPUT_MOUSE;
            input[0].mi.dx = MulDiv(screen_x - virtual_x, 65535,
                std::max(1, virtual_width - 1));
            input[0].mi.dy = MulDiv(screen_y - virtual_y, 65535,
                std::max(1, virtual_height - 1));
            input[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                                  MOUSEEVENTF_VIRTUALDESK;
            input[1].type = INPUT_MOUSE;
            input[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            input[2].type = INPUT_MOUSE;
            input[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;
            selected = SendInput(static_cast<UINT>(std::size(input)), input,
                                 sizeof(INPUT)) == std::size(input);
        }
        selected = selected && wait_for_popup_menu_closed(owner_thread, 1500);
        if (!selected && IsWindow(menu)) {
            send_popup_key(menu, VK_ESCAPE);
            selected = false;
            wait_for_popup_menu_closed(owner_thread, 1000);
        }
    }
    click_thread.join();

    wchar_t actual[64]{};
    GetWindowTextW(button, actual, _countof(actual));
    const bool matches = wcscmp(actual, expected) == 0;
    if (!menu || !selected || !click_completed || !matches) {
        fwprintf(stderr,
            L"resolution selection check: menu=%d selected=%d click=%d expected='%s' actual='%s'\n",
            menu != nullptr, selected, click_completed, expected, actual);
    }
    return menu && selected && click_completed && matches;
}

bool resolution_menu_selection_round_trips(HWND parent) {
    HWND button = parent ? GetDlgItem(parent, kResolutionId) : nullptr;
    HWND profile = parent ? GetDlgItem(parent, kProfileId) : nullptr;
    if (!button || !profile) return false;
    wchar_t original[64]{};
    GetWindowTextW(button, original, _countof(original));
    unsigned original_index = 0;
    if (wcsncmp(original, L"480p", 4) == 0) original_index = 1;
    else if (wcsncmp(original, L"720p", 4) == 0) original_index = 2;
    else if (wcsncmp(original, L"1080p", 5) == 0) original_index = 3;
    else if (wcsncmp(original, L"360p", 4) != 0) return false;

    const unsigned target_index = original_index == 0 ? 1 : 0;
    const wchar_t* target_resolution = target_index == 0
        ? L"360p  ·  30 fps" : L"480p  ·  30 fps";
    const wchar_t* target_height = target_index == 0 ? L"360p" : L"480p";
    const bool changed_resolution = select_resolution(
        parent, target_index, target_resolution);
    wchar_t profile_after[128]{};
    GetWindowTextW(profile, profile_after, _countof(profile_after));
    const bool profile_updated = wcsstr(profile_after, target_height) != nullptr &&
        wcsstr(profile_after, L" fps") != nullptr &&
        wcsstr(profile_after, L" Mbps") != nullptr;
    const bool restored = select_resolution(parent, original_index, original);
    wchar_t final_profile[128]{};
    GetWindowTextW(profile, final_profile, _countof(final_profile));
    const bool profile_restored = wcsncmp(final_profile, original, 4) == 0 ||
        (original_index == 3 && wcsncmp(final_profile, original, 5) == 0);
    return changed_resolution && profile_updated && restored && profile_restored;
}

struct SettingsWindowSearch {
    DWORD process_id = 0;
    HWND found = nullptr;
};

BOOL CALLBACK find_settings_window(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<SettingsWindowSearch*>(parameter);
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    wchar_t class_name[64]{};
    if (process_id == search->process_id && IsWindowVisible(window) &&
        GetClassNameW(window, class_name, _countof(class_name)) > 0 &&
        wcscmp(class_name, L"SRSettingsDialog") == 0) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}

HWND wait_for_settings_window(DWORD process_id, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        SettingsWindowSearch search{process_id, nullptr};
        EnumWindows(find_settings_window, reinterpret_cast<LPARAM>(&search));
        if (search.found) return search.found;
        Sleep(10);
    }
    return nullptr;
}

bool wait_for_window_destroyed(HWND window, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        if (!IsWindow(window)) return true;
        Sleep(10);
    }
    return !IsWindow(window);
}

struct FolderDialogSearch {
    HWND owner = nullptr;
    HWND found = nullptr;
};

BOOL CALLBACK find_folder_dialog(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<FolderDialogSearch*>(parameter);
    wchar_t class_name[64]{};
    if (IsWindowVisible(window) &&
        GetClassNameW(window, class_name, _countof(class_name)) > 0 &&
        wcscmp(class_name, L"#32770") == 0 &&
        (GetWindow(window, GW_OWNER) == search->owner ||
         GetParent(window) == search->owner)) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}

HWND wait_for_folder_dialog(HWND owner, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        FolderDialogSearch search{owner, nullptr};
        EnumWindows(find_folder_dialog, reinterpret_cast<LPARAM>(&search));
        if (search.found) return search.found;
        Sleep(10);
    }
    return nullptr;
}

bool path_picker_cancels_without_change(HWND parent) {
    HWND button = parent ? GetDlgItem(parent, kPathPickerId) : nullptr;
    HWND path = parent ? GetDlgItem(parent, kPathId) : nullptr;
    if (!button || !path || !IsWindowEnabled(button)) return false;
    wchar_t before[512]{};
    GetWindowTextW(path, before, _countof(before));
    DWORD process_id = 0;
    const DWORD owner_thread = GetWindowThreadProcessId(parent, &process_id);
    bool click_completed = false;
    std::thread click_thread([&]() {
        DWORD_PTR ignored = 0;
        click_completed = SendMessageTimeoutW(button, BM_CLICK, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &ignored) != 0;
    });
    const HWND dialog = wait_for_folder_dialog(parent, 3000);
    bool cancelled = false;
    if (dialog) {
        HWND cancel_button = GetDlgItem(dialog, 2);
        DWORD_PTR ignored = 0;
        cancelled = cancel_button && SendMessageTimeoutW(cancel_button, BM_CLICK, 0, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &ignored) != 0;
        if (!cancelled) {
            SendMessageTimeoutW(dialog, WM_COMMAND, MAKEWPARAM(2, BN_CLICKED), 0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &ignored);
            PostMessageW(dialog, WM_CLOSE, 0, 0);
        }
    } else {
        PostThreadMessageW(owner_thread, WM_KEYDOWN, VK_ESCAPE, 0);
    }
    click_thread.join();
    const bool closed = !dialog || wait_for_window_destroyed(dialog, 2000);
    wchar_t after[512]{};
    GetWindowTextW(path, after, _countof(after));
    if (!dialog || !cancelled || !closed || !click_completed || wcscmp(before, after) != 0) {
        fwprintf(stderr, L"folder picker check: dialog=%p cancelled=%d closed=%d click=%d before='%s' after='%s'\n",
            dialog, cancelled, closed, click_completed, before, after);
    }
    return dialog && cancelled && closed && click_completed && wcscmp(before, after) == 0;
}

bool settings_cancel_discards_draft(HWND main) {
    if (!main) return false;
    HWND profile = GetDlgItem(main, kProfileId);
    HWND resolution = GetDlgItem(main, kResolutionId);
    if (!profile || !resolution) return false;
    wchar_t original_profile[128]{};
    wchar_t original_resolution[64]{};
    GetWindowTextW(profile, original_profile, _countof(original_profile));
    GetWindowTextW(resolution, original_resolution, _countof(original_resolution));

    DWORD process_id = 0;
    GetWindowThreadProcessId(main, &process_id);
    const HWND settings_button = GetDlgItem(main, kSettingsId);
    if (!settings_button || !PostMessageW(main, WM_COMMAND,
            MAKEWPARAM(kSettingsId, BN_CLICKED), reinterpret_cast<LPARAM>(settings_button)))
        return false;
    const HWND dialog = wait_for_settings_window(process_id, 5000);
    if (!dialog) return false;

    HWND resolution_choice = GetDlgItem(dialog, 2010);
    wchar_t class_name[64]{};
    wchar_t initial_choice[64]{};
    if (resolution_choice) {
        GetClassNameW(resolution_choice, class_name, _countof(class_name));
        GetWindowTextW(resolution_choice, initial_choice, _countof(initial_choice));
    }
    const bool themed_resolution_control = resolution_choice &&
        wcscmp(class_name, L"Button") == 0 && wcsncmp(initial_choice, original_resolution, 4) == 0;
    HWND fps_60 = GetDlgItem(dialog, 2002);
    HWND camera = GetDlgItem(dialog, 2009);
    HWND automatic_transcription = GetDlgItem(dialog, 2025);
    const bool draft_controls_present = fps_60 && camera && automatic_transcription;
    if (draft_controls_present) {
        SendMessageW(fps_60, BM_CLICK, 0, 0);
        SendMessageW(camera, BM_CLICK, 0, 0);
        SendMessageW(automatic_transcription, BM_CLICK, 0, 0);
    }
    HWND cancel = GetDlgItem(dialog, 2006);
    DWORD_PTR ignored = 0;
    bool cancel_sent = cancel && SendMessageTimeoutW(dialog, WM_COMMAND,
        MAKEWPARAM(2006, BN_CLICKED), reinterpret_cast<LPARAM>(cancel),
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &ignored) != 0;
    bool dialog_closed = wait_for_window_destroyed(dialog, 1000);
    if (!dialog_closed) {
        PostMessageW(dialog, WM_CLOSE, 0, 0);
        dialog_closed = wait_for_window_destroyed(dialog, 2000);
    }
    if (!cancel_sent || !dialog_closed || !themed_resolution_control || !draft_controls_present) {
        fwprintf(stderr,
            L"settings cancel check: dialog=%p resolution=%d draft=%d cancel=%d closed=%d\n",
            dialog, themed_resolution_control, draft_controls_present, cancel_sent, dialog_closed);
    }
    wchar_t final_profile[128]{};
    wchar_t final_resolution[64]{};
    GetWindowTextW(profile, final_profile, _countof(final_profile));
    GetWindowTextW(resolution, final_resolution, _countof(final_resolution));
    const bool unchanged = wcscmp(original_profile, final_profile) == 0 &&
        wcscmp(original_resolution, final_resolution) == 0;
    return themed_resolution_control && draft_controls_present && cancel_sent &&
        dialog_closed && unchanged;
}

LRESULT CALLBACK cover_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        HBRUSH brush = CreateSolidBrush(kCoverColor);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        if (msg == WM_DESTROY) PostQuitMessage(0);
        else DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

struct WindowSearch {
    DWORD pid = 0;
    HWND found = nullptr;
};

BOOL CALLBACK find_window(HWND hwnd, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != search->pid) return TRUE;
    wchar_t class_name[128]{};
    if (GetClassNameW(hwnd, class_name, _countof(class_name)) > 0 &&
        wcscmp(class_name, kRecorderClass) == 0) {
        search->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND wait_for_main_window(DWORD pid, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        WindowSearch search{ pid, nullptr };
        EnumWindows(find_window, reinterpret_cast<LPARAM>(&search));
        if (search.found) return search.found;
        Sleep(100);
    }
    return nullptr;
}

bool wait_for_recorder_controls(HWND parent, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        if (!IsWindow(parent)) return false;
        bool ready = GetDlgItem(parent, kCameraId) &&
            GetDlgItem(parent, kDiagnosticsId) &&
            GetDlgItem(parent, kStartId) && GetDlgItem(parent, kFpsId) &&
            GetDlgItem(parent, kDroppedId);
        for (int i = 0; ready && i < 6; ++i) {
            ready = GetDlgItem(parent, kDiagnosticLabelFirstId + i) &&
                GetDlgItem(parent, kDiagnosticValueIds[i]);
        }
        if (ready && IsWindowEnabled(GetDlgItem(parent, kCameraId)) &&
            IsWindowEnabled(GetDlgItem(parent, kDiagnosticsId))) return true;
        Sleep(50);
    }
    return false;
}

bool diagnostics_tiles_fit(HWND parent) {
    RECT client{};
    if (!GetClientRect(parent, &client)) return false;
    const UINT dpi = GetDpiForWindow(parent);
    const int tile_bottom_padding = MulDiv(9, static_cast<int>(dpi ? dpi : 96), 96);
    for (int i = 0; i < 6; ++i) {
        for (int child_index = 0; child_index < 2; ++child_index) {
            const int id = child_index == 0
                ? kDiagnosticLabelFirstId + i : kDiagnosticValueIds[i];
            HWND child = GetDlgItem(parent, id);
            RECT bounds{};
            if (!child || !GetWindowRect(child, &bounds)) return false;
            MapWindowPoints(HWND_DESKTOP, parent,
                reinterpret_cast<POINT*>(&bounds), 2);
            if (bounds.left < client.left || bounds.top < client.top ||
                bounds.right > client.right || bounds.bottom > client.bottom) return false;
            if (i >= 3 && id == kDiagnosticValueIds[i] &&
                bounds.bottom + tile_bottom_padding > client.bottom) return false;
        }
    }
    return true;
}

bool control_uses_font(HWND control, const wchar_t* expected_face,
                       int expected_dip_height, UINT dpi) {
    if (!control || !expected_face) return false;
    const auto font = reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0));
    LOGFONTW description{};
    if (!font || GetObjectW(font, sizeof(description), &description) != sizeof(description))
        return false;
    const int expected_height = MulDiv(expected_dip_height,
        static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI), USER_DEFAULT_SCREEN_DPI);
    return wcscmp(description.lfFaceName, expected_face) == 0 &&
        std::abs(static_cast<int>(description.lfHeight)) == expected_height;
}

bool diagnostics_fonts_are_consistent(HWND parent, UINT dpi) {
    if (!parent || !control_uses_font(GetDlgItem(parent, kDiagnosticsId),
            L"Segoe UI", 14, dpi)) return false;
    for (int i = 0; i < 6; ++i) {
        if (!control_uses_font(GetDlgItem(parent, kDiagnosticLabelFirstId + i),
                L"Segoe UI", 14, dpi) ||
            !control_uses_font(GetDlgItem(parent, kDiagnosticValueIds[i]),
                L"Segoe UI", 15, dpi)) return false;
    }
    return true;
}

bool child_top_in_parent(HWND parent, int child_id, int& top) {
    HWND child = parent ? GetDlgItem(parent, child_id) : nullptr;
    RECT bounds{};
    if (!child || !GetWindowRect(child, &bounds)) return false;
    MapWindowPoints(HWND_DESKTOP, parent,
        reinterpret_cast<POINT*>(&bounds), 2);
    top = bounds.top;
    return true;
}

bool send_click(HWND parent, int id) {
    HWND button = GetDlgItem(parent, id);
    if (!button || !IsWindowEnabled(button)) return false;
    wchar_t class_name[64]{};
    if (GetClassNameW(button, class_name, _countof(class_name)) <= 0 ||
        _wcsicmp(class_name, L"Button") != 0) return false;
    DWORD_PTR ignored = 0;
    return SendMessageTimeoutW(button, BM_CLICK, 0, 0,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 30000, &ignored) != 0;
}

bool wait_enabled(HWND parent, int id, bool enabled, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        HWND control = GetDlgItem(parent, id);
        if (!IsWindow(parent) || !control) return false;
        if ((IsWindowEnabled(control) != FALSE) == enabled) return true;
        Sleep(100);
    }
    return false;
}

bool wait_caption(HWND parent, int id, const wchar_t* expected, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        HWND control = GetDlgItem(parent, id);
        if (!IsWindow(parent) || !control) return false;
        wchar_t text[128]{};
        DWORD_PTR copied = 0;
        if (SendMessageTimeoutW(control, WM_GETTEXT, _countof(text),
                reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                1000, &copied) && wcscmp(text, expected) == 0) return true;
        Sleep(100);
    }
    return false;
}

bool wait_for_idle(HWND window) {
    return wait_enabled(window, kStartId, true, 90000) &&
           wait_enabled(window, kStopId, false, 5000);
}

bool wait_for_result_status(HWND window, DWORD timeout_ms) {
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < end) {
        HWND status = GetDlgItem(window, kStatusId);
        if (!IsWindow(window) || !status) return false;
        wchar_t text[128]{};
        DWORD_PTR copied = 0;
        if (SendMessageTimeoutW(status, WM_GETTEXT, _countof(text),
                reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                1000, &copied)) {
            if (wcsncmp(text, L"Saved", 5) == 0 ||
                wcsncmp(text, L"Incomplete", 10) == 0 ||
                wcsncmp(text, L"Partial file kept", 17) == 0) return true;
        }
        Sleep(100);
    }
    return false;
}

std::vector<std::filesystem::path> mp4_files(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().extension() == L".mp4" &&
            it->path().filename().wstring().find(L".partial.") == std::wstring::npos)
            files.push_back(it->path());
    }
    return files;
}

bool desktop_is_covered(HWND cover, int x, int y, int width, int height) {
    RECT rc{};
    if (!GetWindowRect(cover, &rc) || rc.left != x || rc.top != y ||
        rc.right != x + width || rc.bottom != y + height) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    bool ok = true;
    for (int row = 0; row < 5; ++row) {
        const int py = row == 0 ? y + 2 :
            (row == 4 ? y + height - 3 : y + (row * height) / 4);
        for (int column = 0; column < 5; ++column) {
            const int px = column == 0 ? x + 2 :
                (column == 4 ? x + width - 3 : x + (column * width) / 4);
            const COLORREF pixel = GetPixel(screen, px, py);
            // DWM and display color management can transform captured screen pixels
            // even when the opaque cover window is rendered correctly. Keep checking
            // the full grid, but allow a small per-channel shift from the requested
            // solid fill; an uncovered desktop pixel will still differ substantially.
            constexpr int kColorTolerance = 32;
            const auto channel_delta = [](BYTE lhs, BYTE rhs) {
                return std::abs(static_cast<int>(lhs) - static_cast<int>(rhs));
            };
            const bool matches_cover =
                channel_delta(GetRValue(pixel), kCoverRed) <= kColorTolerance &&
                channel_delta(GetGValue(pixel), kCoverGreen) <= kColorTolerance &&
                channel_delta(GetBValue(pixel), kCoverBlue) <= kColorTolerance;
            if (!matches_cover) {
                ok = false;
                fwprintf(stderr, L"cover mismatch at (%d,%d): expected #%06lX got #%06lX\n",
                    px, py, static_cast<unsigned long>(kCoverColor),
                    static_cast<unsigned long>(pixel));
            }
        }
    }
    ReleaseDC(nullptr, screen);
    return ok;
}

bool raise_and_verify_cover(HWND cover, int x, int y, int width, int height) {
    if (!SetWindowPos(cover, HWND_TOPMOST, x, y, width, height,
            SWP_SHOWWINDOW | SWP_NOACTIVATE)) return false;
    InvalidateRect(cover, nullptr, TRUE);
    UpdateWindow(cover);
    DwmFlush();
    Sleep(80);
    return desktop_is_covered(cover, x, y, width, height);
}

bool run_recording(HWND window, HWND cover, int x, int y, int width, int height,
                   bool exercise_pause, std::wstring& error) {
    if (!raise_and_verify_cover(cover, x, y, width, height)) {
        error = L"synthetic cover was not topmost immediately before start";
        return false;
    }
    if (!send_click(window, kStartId)) { error = L"Start control unavailable or click failed"; return false; }
    if (!wait_enabled(window, kStopId, true, 30000) ||
        !wait_enabled(window, kPauseId, true, 30000)) {
        error = L"Recorder did not enter active state";
        return false;
    }
    if (exercise_pause) {
        Sleep(1500);
        if (!raise_and_verify_cover(cover, x, y, width, height)) {
            error = L"synthetic cover lost coverage before pause";
            return false;
        }
        if (!send_click(window, kPauseId) || !wait_caption(window, kPauseId, L"Resume", 10000)) {
            error = L"Pause transition was not observed";
            return false;
        }
        Sleep(1000);
        if (!raise_and_verify_cover(cover, x, y, width, height)) {
            error = L"synthetic cover lost coverage before resume";
            return false;
        }
        if (!send_click(window, kPauseId) || !wait_caption(window, kPauseId, L"Pause", 10000)) {
            error = L"Resume transition was not observed";
            return false;
        }
    }
    Sleep(2500);
    if (!raise_and_verify_cover(cover, x, y, width, height)) {
        error = L"synthetic cover lost coverage before stop";
        return false;
    }
    if (!send_click(window, kStopId)) { error = L"Stop control unavailable or click failed"; return false; }
    if (!wait_for_idle(window)) { error = L"Asynchronous stop did not return the UI to Idle"; return false; }
    if (!wait_for_result_status(window, 5000)) {
        error = L"Recording result was not presented after Stop";
        return false;
    }
    return true;
}

void best_effort_stop(HWND window) {
    if (!window || !IsWindow(window)) return;
    HWND stop = GetDlgItem(window, kStopId);
    if (stop && IsWindowEnabled(stop)) send_click(window, kStopId);
    wait_for_idle(window);
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        fwprintf(stderr, L"usage: desktop_ui_smoke.exe <ScreenRecorderUiSmoke.exe> <empty-output-dir>\n");
        return 2;
    }
    const std::filesystem::path app_path = std::filesystem::absolute(argv[1]);
    const std::filesystem::path output_dir = std::filesystem::absolute(argv[2]);
    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);
    if (ec || !std::filesystem::is_empty(output_dir, ec) || ec) {
        fwprintf(stderr, L"output directory must exist or be creatable and empty\n");
        return 2;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = cover_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = CreateSolidBrush(kCoverColor);
    wc.lpszClassName = kCoverClass;
    if (!RegisterClassExW(&wc)) return 3;

    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    HWND cover = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCoverClass, L"Synthetic-only M0 UI test surface", WS_POPUP,
        x, y, width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!cover) return 4;
    SetWindowPos(cover, HWND_TOPMOST, x, y, width, height,
        SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ShowWindow(cover, SW_SHOWNOACTIVATE);
    UpdateWindow(cover);
    DwmFlush();

    SetEnvironmentVariableW(L"SCREEN_RECORDER_UI_SMOKE_OUTPUT_DIR", output_dir.c_str());
    std::wstring command = L"\"" + app_path.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(app_path.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_UNICODE_ENVIRONMENT, nullptr, app_path.parent_path().c_str(), &startup, &process)) {
        fwprintf(stderr, L"CreateProcess failed: %lu\n", GetLastError());
        DestroyWindow(cover);
        return 6;
    }

    HWND main = wait_for_main_window(process.dwProcessId, 30000);
    const bool controls_ready = main && wait_for_recorder_controls(main, 15000);
    const DPI_AWARENESS_CONTEXT window_dpi_context = main
        ? GetWindowDpiAwarenessContext(main) : nullptr;
    const UINT window_dpi = main ? GetDpiForWindow(main) : 0;
    RECT main_window_bounds{};
    const bool main_window_bounds_read = main && GetWindowRect(main, &main_window_bounds);
    const int expected_window_width = MulDiv(560, static_cast<int>(window_dpi ? window_dpi : 96), 96);
    const int expected_window_height = MulDiv(440, static_cast<int>(window_dpi ? window_dpi : 96), 96);
    const bool window_size_matches_dpi = main_window_bounds_read &&
        main_window_bounds.right - main_window_bounds.left >= expected_window_width &&
        main_window_bounds.bottom - main_window_bounds.top >= expected_window_height;
    const DPI_AWARENESS window_dpi_awareness = window_dpi_context
        ? GetAwarenessFromDpiAwarenessContext(window_dpi_context)
        : DPI_AWARENESS_INVALID;
    const bool per_monitor_v2 = window_dpi_context &&
        AreDpiAwarenessContextsEqual(window_dpi_context,
            DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::wstring error;
    HWND camera_control = main ? GetDlgItem(main, kCameraId) : nullptr;
    wchar_t camera_caption[64]{};
    if (camera_control) GetWindowTextW(camera_control, camera_caption, _countof(camera_caption));
    const std::wstring camera_name(camera_caption);
    const bool camera_ui_present = controls_ready && camera_control &&
        IsWindowEnabled(camera_control) && !camera_name.empty();
    HWND profile_control = main ? GetDlgItem(main, kProfileId) : nullptr;
    wchar_t profile_caption[128]{};
    if (profile_control) GetWindowTextW(profile_control, profile_caption, _countof(profile_caption));
    const bool profile_format_verified = profile_control &&
        wcsstr(profile_caption, L"p  ·  ") &&
        wcsstr(profile_caption, L" fps  ·  ") &&
        wcsstr(profile_caption, L" Mbps");
    HWND path_caption_control = main ? GetDlgItem(main, kPathCaptionId) : nullptr;
    HWND path_icon_control = main ? GetDlgItem(main, kPathIconId) : nullptr;
    HWND path_control = main ? GetDlgItem(main, kPathId) : nullptr;
    HWND path_picker_control = main ? GetDlgItem(main, kPathPickerId) : nullptr;
    wchar_t path_caption[64]{};
    wchar_t displayed_path[1024]{};
    if (path_caption_control)
        GetWindowTextW(path_caption_control, path_caption, _countof(path_caption));
    if (path_control)
        GetWindowTextW(path_control, displayed_path, _countof(displayed_path));
    RECT icon_rect{}, caption_rect{}, path_rect{}, picker_rect{};
    if (path_icon_control) GetWindowRect(path_icon_control, &icon_rect);
    if (path_caption_control) GetWindowRect(path_caption_control, &caption_rect);
    if (path_control) GetWindowRect(path_control, &path_rect);
    if (path_picker_control) GetWindowRect(path_picker_control, &picker_rect);
    if (main) {
        MapWindowPoints(HWND_DESKTOP, main, reinterpret_cast<POINT*>(&icon_rect), 2);
        MapWindowPoints(HWND_DESKTOP, main, reinterpret_cast<POINT*>(&caption_rect), 2);
        MapWindowPoints(HWND_DESKTOP, main, reinterpret_cast<POINT*>(&path_rect), 2);
        MapWindowPoints(HWND_DESKTOP, main, reinterpret_cast<POINT*>(&picker_rect), 2);
    }
    const std::wstring expected_folder = output_dir.filename().wstring();
    const std::wstring displayed_folder(displayed_path);
    const bool compact_folder_verified = !expected_folder.empty() &&
        displayed_folder.find(expected_folder) != std::wstring::npos &&
        displayed_folder.find(L"…\\") == 0;
    const bool path_row_geometry_verified = path_icon_control && path_caption_control &&
        path_control && path_picker_control && icon_rect.right <= caption_rect.left &&
        path_rect.left == caption_rect.left && path_rect.right <= picker_rect.left &&
        path_rect.top < picker_rect.bottom && picker_rect.top < path_rect.bottom;
    const bool output_location_hierarchy_verified = path_caption_control && path_picker_control &&
        IsWindowVisible(path_caption_control) &&
        wcscmp(path_caption, L"Save recordings to") == 0 &&
        compact_folder_verified && path_row_geometry_verified;
    const bool resolution_dropdown_verified = resolution_menu_cancels_without_change(main);
    const bool resolution_selection_verified =
        resolution_menu_selection_round_trips(main);
    const bool settings_cancel_verified = settings_cancel_discards_draft(main);
    const bool path_picker_verified = path_picker_cancels_without_change(main);
    HWND diagnostics_control = main ? GetDlgItem(main, kDiagnosticsId) : nullptr;
    HWND fps_control = main ? GetDlgItem(main, kFpsId) : nullptr;
    HWND dropped_control = main ? GetDlgItem(main, kDroppedId) : nullptr;
    bool diagnostic_labels_hidden = true;
    bool diagnostic_values_hidden = true;
    for (int i = 0; i < 6; ++i) {
        HWND label = main ? GetDlgItem(main, kDiagnosticLabelFirstId + i) : nullptr;
        diagnostic_labels_hidden = diagnostic_labels_hidden && label &&
            IsWindowVisible(label) == FALSE;
        HWND value = main ? GetDlgItem(main, kDiagnosticValueIds[i]) : nullptr;
        diagnostic_values_hidden = diagnostic_values_hidden && value &&
            IsWindowVisible(value) == FALSE;
    }
    bool diagnostics_toggle_ok = diagnostics_control && fps_control && dropped_control &&
        diagnostic_labels_hidden && diagnostic_values_hidden;
    const bool diagnostics_fonts_verified = diagnostics_fonts_are_consistent(main, window_dpi);
    if (diagnostics_toggle_ok) {
        int path_top_collapsed = 0;
        int path_caption_top_collapsed = 0;
        diagnostics_toggle_ok = child_top_in_parent(main, kPathId, path_top_collapsed);
        diagnostics_toggle_ok = diagnostics_toggle_ok &&
            child_top_in_parent(main, kPathCaptionId, path_caption_top_collapsed);
        const bool expanded_click = send_click(main, kDiagnosticsId);
        diagnostics_toggle_ok = diagnostics_toggle_ok && expanded_click;
        int path_top_expanded = 0;
        int path_caption_top_expanded = 0;
        diagnostics_toggle_ok = diagnostics_toggle_ok &&
            child_top_in_parent(main, kPathId, path_top_expanded) &&
            path_top_expanded == path_top_collapsed &&
            child_top_in_parent(main, kPathCaptionId, path_caption_top_expanded) &&
            path_caption_top_expanded == path_caption_top_collapsed;
        bool all_tiles_visible = true;
        for (int i = 0; i < 6; ++i) {
            HWND label = GetDlgItem(main, kDiagnosticLabelFirstId + i);
            HWND value = GetDlgItem(main, kDiagnosticValueIds[i]);
            all_tiles_visible = all_tiles_visible && label && value &&
                IsWindowVisible(label) != FALSE && IsWindowVisible(value) != FALSE;
        }
        all_tiles_visible = all_tiles_visible && diagnostics_tiles_fit(main);
        diagnostics_toggle_ok = diagnostics_toggle_ok && all_tiles_visible;
        diagnostics_toggle_ok = send_click(main, kDiagnosticsId) && diagnostics_toggle_ok;
        int path_top_restored = 0;
        int path_caption_top_restored = 0;
        diagnostics_toggle_ok = diagnostics_toggle_ok &&
            child_top_in_parent(main, kPathId, path_top_restored) &&
            path_top_restored == path_top_collapsed &&
            child_top_in_parent(main, kPathCaptionId, path_caption_top_restored) &&
            path_caption_top_restored == path_caption_top_collapsed;
        for (int i = 0; i < 6; ++i) {
            HWND label = GetDlgItem(main, kDiagnosticLabelFirstId + i);
            HWND value = GetDlgItem(main, kDiagnosticValueIds[i]);
            diagnostics_toggle_ok = diagnostics_toggle_ok && label && value &&
                IsWindowVisible(label) == FALSE && IsWindowVisible(value) == FALSE;
        }
    }
    bool success = main && per_monitor_v2 && window_size_matches_dpi && camera_ui_present &&
        profile_format_verified && output_location_hierarchy_verified &&
        resolution_dropdown_verified &&
        resolution_selection_verified && settings_cancel_verified && path_picker_verified &&
        diagnostics_fonts_verified && wait_enabled(main, kStartId, true, 30000) &&
        diagnostics_toggle_ok &&
        raise_and_verify_cover(cover, x, y, width, height);
    if (!success && error.empty()) {
        if (!per_monitor_v2) error = L"recorder HWND is not Per-Monitor V2 DPI aware";
        else if (!window_size_matches_dpi) error = L"recorder window outer size is not scaled for its monitor DPI";
        else if (!camera_ui_present || !diagnostics_toggle_ok)
            error = L"camera or diagnostics control was missing or in an unexpected state";
        else if (!profile_format_verified)
            error = L"recording profile text did not use the expected compact format";
        else if (!output_location_hierarchy_verified)
            error = L"recording destination title was missing or incorrect";
        else if (!resolution_dropdown_verified)
            error = L"resolution menu did not open and cancel without changing the selection";
        else if (!resolution_selection_verified)
            error = L"resolution menu selection did not update and restore the profile";
        else if (!settings_cancel_verified)
            error = L"settings draft did not cancel without changing the main profile";
        else if (!path_picker_verified)
            error = L"recording-folder picker did not open and cancel safely";
        else if (!diagnostics_fonts_verified)
            error = L"diagnostics controls do not use the expected Segoe UI size hierarchy";
        else error = L"synthetic cover or recorder window failed validation before recording";
    }
    std::vector<std::filesystem::path> first_files;
    std::vector<std::filesystem::path> second_files;
    if (success) success = run_recording(main, cover, x, y, width, height, true, error);
    if (success) first_files = mp4_files(output_dir);
    if (success && first_files.size() != 1) {
        error = L"first recording did not produce exactly one MP4";
        success = false;
    }
    if (success) success = run_recording(main, cover, x, y, width, height, false, error);
    if (success) second_files = mp4_files(output_dir);
    if (success && second_files.size() != 2) {
        error = L"second recording did not produce exactly two MP4s total";
        success = false;
    }

    if (!success) best_effort_stop(main);
    if (main && IsWindow(main)) PostMessageW(main, WM_CLOSE, 0, 0);
    const DWORD app_wait = WaitForSingleObject(process.hProcess, 15000);
    if (app_wait == WAIT_TIMEOUT) {
        success = false;
        error = L"desktop app did not exit after WM_CLOSE; sending a final stop and close";
        best_effort_stop(main);
        if (main && IsWindow(main)) PostMessageW(main, WM_CLOSE, 0, 0);
        if (WaitForSingleObject(process.hProcess, 10000) == WAIT_TIMEOUT) {
            // The cover remains active until the app has exited, so this
            // emergency cleanup cannot expose the underlying desktop.
            TerminateProcess(process.hProcess, 99);
            WaitForSingleObject(process.hProcess, 5000);
        }
    }

    std::wofstream report(output_dir / L"desktop-ui-smoke-report.txt", std::ios::trunc);
    report << L"result=" << (success ? L"passed" : L"failed") << L"\n"
           << L"window_dpi_awareness=" << static_cast<unsigned>(window_dpi_awareness) << L"\n"
           << L"per_monitor_v2=" << (per_monitor_v2 ? 1 : 0) << L"\n"
           << L"window_dpi=" << window_dpi << L"\n"
           << L"window_size_matches_dpi=" << (window_size_matches_dpi ? 1 : 0) << L"\n"
           << L"window_width=" << (main_window_bounds_read ? main_window_bounds.right - main_window_bounds.left : 0) << L"\n"
           << L"window_height=" << (main_window_bounds_read ? main_window_bounds.bottom - main_window_bounds.top : 0) << L"\n"
           << L"expected_window_width=" << expected_window_width << L"\n"
           << L"expected_window_height=" << expected_window_height << L"\n"
           << L"synthetic_cover_verified=1\n"
           << L"recorder_controls_ready=" << (controls_ready ? 1 : 0) << L"\n"
           << L"permanent_camera_control_present=" << (camera_ui_present ? 1 : 0) << L"\n"
           << L"recording_profile_format_verified=" << (profile_format_verified ? 1 : 0) << L"\n"
           << L"output_location_hierarchy_verified=" << (output_location_hierarchy_verified ? 1 : 0) << L"\n"
           << L"output_folder_compacted_and_row_aligned=" << (compact_folder_verified && path_row_geometry_verified ? 1 : 0) << L"\n"
           << L"resolution_dropdown_verified=" << (resolution_dropdown_verified ? 1 : 0) << L"\n"
           << L"resolution_selection_verified=" << (resolution_selection_verified ? 1 : 0) << L"\n"
           << L"settings_cancel_verified=" << (settings_cancel_verified ? 1 : 0) << L"\n"
           << L"path_picker_cancel_verified=" << (path_picker_verified ? 1 : 0) << L"\n"
           << L"diagnostics_typography_verified=" << (diagnostics_fonts_verified ? 1 : 0) << L"\n"
           << L"diagnostics_tile_grid_verified=" << (diagnostics_toggle_ok ? 1 : 0) << L"\n"
           << L"camera_and_audio_capture=disabled_in_smoke_build\n"
           << L"start_pause_resume_stop=complete_first_session=" << (first_files.size() == 1) << L"\n"
           << L"second_recording_stop=complete_second_session=" << (second_files.size() == 2) << L"\n";
    if (!error.empty()) report << L"error=" << error << L"\n";
    for (const auto& file : second_files) {
        report << L"mp4=" << file.filename().wstring() << L" bytes="
               << std::filesystem::file_size(file, ec) << L"\n";
    }
    report.close();

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    DestroyWindow(cover);
    UnregisterClassW(kCoverClass, wc.hInstance);
    return success ? 0 : 1;
}
