#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include "controller/recording_outcome.h"

namespace sr::ui {

inline constexpr COLORREF kWindowBackground = RGB(13, 15, 18);
inline constexpr COLORREF kHeaderBackground = RGB(17, 20, 24);
inline constexpr COLORREF kSurface = RGB(23, 27, 32);
inline constexpr COLORREF kSurfaceRaised = RGB(34, 39, 46);
inline constexpr COLORREF kSurfaceHot = RGB(42, 49, 58);
inline constexpr COLORREF kSurfacePressed = RGB(27, 32, 39);
inline constexpr COLORREF kSurfaceDisabled = RGB(47, 51, 58);
inline constexpr COLORREF kBorder = RGB(58, 66, 78);
inline constexpr COLORREF kBorderStrong = RGB(86, 99, 116);
inline constexpr COLORREF kFocusRing = RGB(120, 210, 255);
inline constexpr COLORREF kTextStrong = RGB(248, 250, 252);
inline constexpr COLORREF kText = RGB(226, 232, 240);
inline constexpr COLORREF kTextMuted = RGB(163, 174, 190);
inline constexpr COLORREF kTextDisabled = RGB(122, 132, 146);
inline constexpr COLORREF kAccent = RGB(0, 136, 204);
inline constexpr COLORREF kAccentHot = RGB(0, 158, 230);
inline constexpr COLORREF kAccentPressed = RGB(0, 108, 176);
inline constexpr COLORREF kAccentBorder = RGB(84, 191, 245);
inline constexpr COLORREF kRecording = RGB(239, 68, 68);
inline constexpr COLORREF kRecordingHot = RGB(255, 100, 100);
inline constexpr COLORREF kPaused = RGB(245, 179, 71);
inline constexpr COLORREF kStopping = RGB(248, 113, 113);
inline constexpr COLORREF kSaved = RGB(52, 211, 153);
inline constexpr COLORREF kResultWarning = RGB(245, 179, 71);
inline constexpr COLORREF kIncomplete = RGB(248, 113, 113);
inline constexpr COLORREF kStatusIdle = RGB(86, 99, 116);
inline constexpr COLORREF kOverlayChrome = RGB(12, 15, 18);

inline constexpr int kButtonCornerRadius = 6;
inline constexpr int kButtonFocusInset = 3;
inline constexpr int kStatusPillMinimumWidthDip = 76;
inline constexpr int kStatusPillHorizontalChromeDip = 34;
inline constexpr int kOverlayCloseInset = 8;
inline constexpr int kOverlayCloseSize = 24;
inline constexpr int kOverlayCloseWidth = 28;
inline constexpr int kOverlayMinimizeWidth = 28;
inline constexpr int kOverlayCameraToggleWidth = 28;
inline constexpr int kOverlayCameraActionWidth = 196;
inline constexpr int kOverlayCameraActionHeight = 30;
inline constexpr int kOverlayCameraActionGap = 12;
inline constexpr int kMainWindowMinWidth = 640;
inline constexpr int kMainWindowMinHeight = 360;

struct MenuItemData {
    const wchar_t* label = L"";
};

inline UINT menu_scale(UINT dpi, int dip) noexcept {
    return static_cast<UINT>(MulDiv(dip, static_cast<int>(dpi ? dpi : 96), 96));
}

inline bool measure_dark_menu_item(MEASUREITEMSTRUCT& item, HFONT font,
                                   UINT dpi) noexcept {
    if (item.CtlType != ODT_MENU || !item.itemData) return false;
    const auto* data = reinterpret_cast<const MenuItemData*>(item.itemData);
    SIZE extent{};
    HDC dc = GetDC(nullptr);
    if (dc) {
        const HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
        GetTextExtentPoint32W(dc, data->label, lstrlenW(data->label), &extent);
        if (old_font) SelectObject(dc, old_font);
        ReleaseDC(nullptr, dc);
    }
    item.itemWidth = menu_scale(dpi, 54) + static_cast<UINT>(std::max<LONG>(0, extent.cx));
    item.itemHeight = menu_scale(dpi, 36);
    return true;
}

inline bool draw_dark_menu_item(const DRAWITEMSTRUCT& item, HFONT font,
                                UINT dpi) noexcept {
    if (item.CtlType != ODT_MENU || !item.itemData) return false;
    const auto* data = reinterpret_cast<const MenuItemData*>(item.itemData);
    RECT rc = item.rcItem;
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    const bool checked = (item.itemState & ODS_CHECKED) != 0;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    HBRUSH background = CreateSolidBrush(selected ? kSurfaceHot : kSurface);
    if (background) {
        FillRect(item.hDC, &rc, background);
        DeleteObject(background);
    }
    if (checked) {
        HPEN pen = CreatePen(PS_SOLID, static_cast<int>(menu_scale(dpi, 2)), kAccentHot);
        if (pen) {
            const HGDIOBJ old_pen = SelectObject(item.hDC, pen);
            const int cx = rc.left + static_cast<int>(menu_scale(dpi, 17));
            const int cy = (rc.top + rc.bottom) / 2;
            MoveToEx(item.hDC, cx - static_cast<int>(menu_scale(dpi, 4)), cy, nullptr);
            LineTo(item.hDC, cx - static_cast<int>(menu_scale(dpi, 1)),
                   cy + static_cast<int>(menu_scale(dpi, 3)));
            LineTo(item.hDC, cx + static_cast<int>(menu_scale(dpi, 5)),
                   cy - static_cast<int>(menu_scale(dpi, 4)));
            SelectObject(item.hDC, old_pen);
            DeleteObject(pen);
        }
    }
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, disabled ? kTextDisabled : kTextStrong);
    const HGDIOBJ old_font = font ? SelectObject(item.hDC, font) : nullptr;
    RECT text{rc.left + static_cast<LONG>(menu_scale(dpi, 34)), rc.top,
              rc.right - static_cast<LONG>(menu_scale(dpi, 10)), rc.bottom};
    DrawTextW(item.hDC, data->label, -1, &text,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (old_font) SelectObject(item.hDC, old_font);
    return true;
}

inline HBRUSH set_dark_menu_background(HMENU menu) noexcept {
    if (!menu) return nullptr;
    HBRUSH brush = CreateSolidBrush(kSurface);
    if (!brush) return nullptr;
    MENUINFO info{};
    info.cbSize = sizeof(info);
    info.fMask = MIM_BACKGROUND;
    info.hbrBack = brush;
    if (!SetMenuInfo(menu, &info)) {
        DeleteObject(brush);
        return nullptr;
    }
    return brush;
}

enum class IconGlyph { Camera, Minimize, Close, Microphone, Pause, Play, Stop, Folder, Settings, Display };

inline void draw_camera_icon(HDC hdc, const RECT& bounds, COLORREF color,
                             bool camera_off) noexcept {
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    if (!hdc || width <= 0 || height <= 0) return;
    const int cx = bounds.left + width / 2;
    const int cy = bounds.top + height / 2;
    const int pen_width = height >= 36 ? 3 : 2;
    HPEN pen = CreatePen(PS_SOLID, pen_width, color);
    if (!pen) return;
    const HGDIOBJ old_pen = SelectObject(hdc, pen);
    const HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
    const int body_left = cx - width / 4;
    const int body_right = cx + width / 8;
    const int body_top = cy - height / 5;
    const int body_bottom = cy + height / 5;
    RoundRect(hdc, body_left, body_top, body_right, body_bottom, pen_width * 2, pen_width * 2);
    MoveToEx(hdc, body_right, cy - height / 9, nullptr);
    LineTo(hdc, cx + width / 3, cy - height / 4);
    LineTo(hdc, cx + width / 3, cy + height / 4);
    LineTo(hdc, body_right, cy + height / 9);
    MoveToEx(hdc, cx - width / 8, body_top, nullptr);
    LineTo(hdc, cx - width / 12, cy - height / 3);
    LineTo(hdc, cx + width / 16, cy - height / 3);
    LineTo(hdc, cx + width / 12, body_top);
    if (camera_off) {
        MoveToEx(hdc, cx - width / 3, cy + height / 3, nullptr);
        LineTo(hdc, cx + width / 3, cy - height / 3);
    }
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
}

inline void draw_icon(HDC hdc, const RECT& bounds, IconGlyph glyph,
                      COLORREF color, bool camera_off = false) noexcept {
    if (glyph == IconGlyph::Camera) {
        draw_camera_icon(hdc, bounds, color, camera_off);
        return;
    }
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    if (!hdc || width <= 0 || height <= 0) return;
    const int cx = bounds.left + width / 2;
    const int cy = bounds.top + height / 2;
    const int radius = (width < height ? width : height) / 4;
    const int stroke = height >= 36 ? 3 : 2;
    HPEN pen = CreatePen(PS_SOLID, stroke, color);
    if (!pen) return;
    const HGDIOBJ old_pen = SelectObject(hdc, pen);
    const HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
    if (glyph == IconGlyph::Microphone) {
        const int mic_w = width / 5 > 4 ? width / 5 : 4;
        const int mic_h = height / 3 > 7 ? height / 3 : 7;
        RoundRect(hdc, cx - mic_w / 2, cy - mic_h, cx + mic_w / 2,
                  cy + mic_h / 3, mic_w, mic_w);
        MoveToEx(hdc, cx - width / 4, cy, nullptr);
        LineTo(hdc, cx - width / 4, cy + height / 10);
        LineTo(hdc, cx - width / 8, cy + height / 4);
        LineTo(hdc, cx + width / 8, cy + height / 4);
        LineTo(hdc, cx + width / 4, cy + height / 10);
        LineTo(hdc, cx + width / 4, cy);
        MoveToEx(hdc, cx, cy + height / 3, nullptr);
        LineTo(hdc, cx, cy + height / 2);
        MoveToEx(hdc, cx - width / 6, cy + height / 2, nullptr);
        LineTo(hdc, cx + width / 6, cy + height / 2);
        if (camera_off) {
            MoveToEx(hdc, cx - width / 3, cy + height / 3, nullptr);
            LineTo(hdc, cx + width / 3, cy - height / 3);
        }
    } else if (glyph == IconGlyph::Pause) {
        const int bar = width / 8 > 2 ? width / 8 : 2;
        const int top = cy - height / 4;
        const int bottom = cy + height / 4;
        MoveToEx(hdc, cx - bar, top, nullptr); LineTo(hdc, cx - bar, bottom);
        MoveToEx(hdc, cx + bar, top, nullptr); LineTo(hdc, cx + bar, bottom);
    } else if (glyph == IconGlyph::Play) {
        POINT points[3]{{cx - radius / 2, cy - radius},
                        {cx - radius / 2, cy + radius},
                        {cx + radius, cy}};
        Polygon(hdc, points, 3);
    } else if (glyph == IconGlyph::Stop) {
        Rectangle(hdc, cx - radius / 2, cy - radius / 2,
                  cx + radius / 2, cy + radius / 2);
    } else if (glyph == IconGlyph::Folder) {
        MoveToEx(hdc, cx - width / 3, cy - height / 5, nullptr);
        LineTo(hdc, cx - width / 3, cy + height / 4);
        LineTo(hdc, cx + width / 3, cy + height / 4);
        LineTo(hdc, cx + width / 3, cy - height / 6);
        LineTo(hdc, cx - width / 20, cy - height / 6);
        LineTo(hdc, cx - width / 8, cy - height / 5);
        LineTo(hdc, cx - width / 3, cy - height / 5);
    } else if (glyph == IconGlyph::Display) {
        Rectangle(hdc, cx - width / 3, cy - height / 4,
                  cx + width / 3, cy + height / 6);
        MoveToEx(hdc, cx, cy + height / 6, nullptr);
        LineTo(hdc, cx, cy + height / 3);
        MoveToEx(hdc, cx - width / 6, cy + height / 3, nullptr);
        LineTo(hdc, cx + width / 6, cy + height / 3);
    } else if (glyph == IconGlyph::Settings) {
        const int gear = radius > 4 ? radius - 1 : 3;
        Ellipse(hdc, cx - gear, cy - gear, cx + gear, cy + gear);
        Ellipse(hdc, cx - gear / 3, cy - gear / 3,
                cx + gear / 3, cy + gear / 3);
        for (int i = 0; i < 8; ++i) {
            const double angle = static_cast<double>(i) * 0.7853981633974483;
            const int inner = gear;
            const int outer = radius + (radius > 3 ? 2 : 1);
            MoveToEx(hdc, cx + static_cast<int>(std::cos(angle) * inner),
                     cy + static_cast<int>(std::sin(angle) * inner), nullptr);
            LineTo(hdc, cx + static_cast<int>(std::cos(angle) * outer),
                   cy + static_cast<int>(std::sin(angle) * outer));
        }
    } else if (glyph == IconGlyph::Minimize) {
        MoveToEx(hdc, cx - radius, cy + radius / 2, nullptr);
        LineTo(hdc, cx + radius, cy + radius / 2);
    } else {
        MoveToEx(hdc, cx - radius, cy - radius, nullptr);
        LineTo(hdc, cx + radius, cy + radius);
        MoveToEx(hdc, cx + radius, cy - radius, nullptr);
        LineTo(hdc, cx - radius, cy + radius);
    }
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
}

enum class ButtonRole {
    Primary,
    Secondary
};

enum class ButtonInteraction {
    Normal,
    Hot,
    Pressed,
    Disabled
};

struct ButtonVisual {
    COLORREF fill;
    COLORREF border;
    COLORREF text;
};

enum class StatusTone {
    Idle,
    Recording,
    Paused,
    Stopping,
    Saved,
    Warning,
    Incomplete
};

constexpr int status_pill_width_dip(int text_width_dip,
                                    int available_width_dip) noexcept {
    if (available_width_dip <= 0) return 0;
    const int content_width = text_width_dip > 0 ? text_width_dip : 0;
    const int desired = content_width + kStatusPillHorizontalChromeDip;
    const int minimum = available_width_dip < kStatusPillMinimumWidthDip
        ? available_width_dip : kStatusPillMinimumWidthDip;
    return desired < minimum ? minimum
        : (desired > available_width_dip ? available_width_dip : desired);
}

constexpr StatusTone status_tone_for_result(RecordingOutcome outcome) noexcept {
    switch (outcome) {
        case RecordingOutcome::Complete: return StatusTone::Saved;
        case RecordingOutcome::CompleteWithWarnings: return StatusTone::Warning;
        case RecordingOutcome::Incomplete:
        case RecordingOutcome::FailedPartialKept: return StatusTone::Incomplete;
        case RecordingOutcome::NotRun: return StatusTone::Idle;
    }
    return StatusTone::Idle;
}

constexpr const wchar_t* result_status_label(RecordingOutcome outcome) noexcept {
    switch (outcome) {
        case RecordingOutcome::Complete: return L"Saved";
        case RecordingOutcome::CompleteWithWarnings: return L"Saved with warnings · details";
        case RecordingOutcome::Incomplete: return L"Incomplete · details";
        case RecordingOutcome::FailedPartialKept: return L"Partial file kept · details";
        case RecordingOutcome::NotRun: return L"Idle";
    }
    return L"Idle";
}

struct StatusVisual {
    COLORREF accent;
    COLORREF fill;
    COLORREF border;
    COLORREF text;
    bool animated = false;
};

constexpr ButtonVisual button_visual(ButtonRole role,
                                     ButtonInteraction interaction) noexcept {
    if (interaction == ButtonInteraction::Disabled) {
        return { kSurfaceDisabled, kBorder, kTextDisabled };
    }

    if (role == ButtonRole::Primary) {
        switch (interaction) {
        case ButtonInteraction::Hot:
            return { kAccentHot, kAccentBorder, kTextStrong };
        case ButtonInteraction::Pressed:
            return { kAccentPressed, kAccent, kTextStrong };
        case ButtonInteraction::Normal:
        case ButtonInteraction::Disabled:
            break;
        }
        return { kAccent, kAccentBorder, kTextStrong };
    }

    switch (interaction) {
    case ButtonInteraction::Hot:
        return { kSurfaceHot, kBorderStrong, kTextStrong };
    case ButtonInteraction::Pressed:
        return { kSurfacePressed, kBorderStrong, kText };
    case ButtonInteraction::Normal:
    case ButtonInteraction::Disabled:
        break;
    }

    return { kSurfaceRaised, kBorder, kText };
}

constexpr StatusVisual status_visual(StatusTone tone,
                                     bool motion_enabled) noexcept {
    switch (tone) {
    case StatusTone::Recording:
        return {
            kRecording,
            RGB(68, 27, 31),
            kRecording,
            kTextStrong,
            motion_enabled
        };
    case StatusTone::Paused:
        return { kPaused, RGB(61, 48, 27), kPaused, kTextStrong, false };
    case StatusTone::Stopping:
        return { kStopping, RGB(68, 27, 31), kStopping, kTextStrong, false };
    case StatusTone::Saved:
        return { kSaved, RGB(24, 57, 45), kSaved, kTextStrong, false };
    case StatusTone::Warning:
        return { kResultWarning, RGB(61, 48, 27), kResultWarning, kTextStrong, false };
    case StatusTone::Incomplete:
        return { kIncomplete, RGB(68, 27, 31), kIncomplete, kTextStrong, false };
    case StatusTone::Idle:
        break;
    }

    return { kStatusIdle, kSurface, kBorder, kTextMuted, false };
}

constexpr COLORREF status_pulse_color(StatusTone tone,
                                      bool pulse_on,
                                      bool motion_enabled) noexcept {
    const auto visual = status_visual(tone, motion_enabled);
    if (visual.animated && pulse_on) {
        return kRecordingHot;
    }
    return visual.accent;
}

constexpr int overlay_scale_for_dpi(int value, UINT dpi) noexcept {
    return static_cast<int>((static_cast<long long>(value) *
                             static_cast<long long>(dpi ? dpi : 96) + 48) / 96);
}

constexpr RECT overlay_close_rect(const RECT& bounds, UINT dpi = 96) noexcept {
    const int inset = overlay_scale_for_dpi(kOverlayCloseInset, dpi);
    const int width = overlay_scale_for_dpi(kOverlayCloseWidth, dpi);
    const int height = overlay_scale_for_dpi(kOverlayCloseSize, dpi);
    return {
        bounds.right - inset - width,
        bounds.top + inset,
        bounds.right - inset,
        bounds.top + inset + height
    };
}

constexpr RECT overlay_minimize_rect(const RECT& bounds, UINT dpi = 96) noexcept {
    const RECT close = overlay_close_rect(bounds, dpi);
    const int width = overlay_scale_for_dpi(kOverlayMinimizeWidth, dpi);
    const int height = overlay_scale_for_dpi(kOverlayCloseSize, dpi);
    const int gap = overlay_scale_for_dpi(4, dpi);
    return {close.left - gap - width, close.top, close.left - gap, close.top + height};
}

constexpr RECT overlay_camera_toggle_rect(const RECT& bounds, UINT dpi = 96) noexcept {
    const RECT minimize = overlay_minimize_rect(bounds, dpi);
    const int width = overlay_scale_for_dpi(kOverlayCameraToggleWidth, dpi);
    const int height = overlay_scale_for_dpi(kOverlayCloseSize, dpi);
    const int gap = overlay_scale_for_dpi(4, dpi);
    return {minimize.left - gap - width, minimize.top,
            minimize.left - gap, minimize.top + height};
}

constexpr int clamp_int(int value, int min_value, int max_value) noexcept {
    return value < min_value ? min_value :
           value > max_value ? max_value :
           value;
}

constexpr RECT overlay_camera_action_rect(const RECT& content_bounds) noexcept {
    const int content_w = content_bounds.right - content_bounds.left;
    const int content_h = content_bounds.bottom - content_bounds.top;
    const int max_w = content_w > 24 ? content_w - 24 : content_w;
    const int button_w = max_w < kOverlayCameraActionWidth
        ? (max_w > 0 ? max_w : 0)
        : kOverlayCameraActionWidth;
    const int button_h = content_h < kOverlayCameraActionHeight
        ? (content_h > 0 ? content_h : 0)
        : kOverlayCameraActionHeight;
    const int center_x = content_bounds.left + (content_w / 2);
    const int desired_top = content_bounds.top + (content_h / 2) +
                            kOverlayCameraActionGap;
    const int top = clamp_int(desired_top,
                              content_bounds.top,
                              content_bounds.bottom - button_h);
    return {
        center_x - (button_w / 2),
        top,
        center_x - (button_w / 2) + button_w,
        top + button_h
    };
}

constexpr bool point_in_rect(const RECT& bounds, int x, int y) noexcept {
    return x >= bounds.left && x < bounds.right &&
           y >= bounds.top && y < bounds.bottom;
}

}  // namespace sr::ui
