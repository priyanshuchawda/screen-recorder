#include "d2d_status_pill.h"

#include "ui_theme.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwchar>

namespace sr::ui {
namespace {

using Microsoft::WRL::ComPtr;

ComPtr<ID2D1Factory> g_factory;
ComPtr<IDWriteFactory> g_write_factory;
ComPtr<ID2D1DCRenderTarget> g_target;
ComPtr<IDWriteTextFormat> g_text_format;
UINT g_target_dpi = 0;

D2D1_COLOR_F to_color(COLORREF color) noexcept {
    return D2D1::ColorF(GetRValue(color) / 255.0f,
                       GetGValue(color) / 255.0f,
                       GetBValue(color) / 255.0f);
}

bool ensure_factories() noexcept {
    if (!g_factory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                                g_factory.GetAddressOf()))) {
        return false;
    }
    if (!g_write_factory && FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(g_write_factory.GetAddressOf())))) {
        return false;
    }
    if (!g_text_format && FAILED(g_write_factory->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f,
            L"en-us", g_text_format.GetAddressOf()))) {
        return false;
    }
    if (!g_target) {
        const auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f, D2D1_RENDER_TARGET_USAGE_GDI_COMPATIBLE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(g_factory->CreateDCRenderTarget(
                &properties, g_target.GetAddressOf()))) {
            return false;
        }
    }
    return true;
}

} // namespace

bool draw_status_pill_d2d(HDC hdc, const RECT& bounds, UINT dpi,
                          const wchar_t* label, COLORREF fill,
                          COLORREF border, COLORREF accent,
                          COLORREF text) noexcept {
    if (!hdc || !label || bounds.right <= bounds.left ||
        bounds.bottom <= bounds.top || !ensure_factories()) {
        return false;
    }

    dpi = dpi ? dpi : 96;
    if (g_target_dpi != dpi) {
        g_target->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
        g_target_dpi = dpi;
    }
    if (FAILED(g_target->BindDC(hdc, &bounds))) return false;

    const float px_to_dip = 96.0f / static_cast<float>(dpi);
    const float left = static_cast<float>(bounds.left) * px_to_dip;
    const float top = static_cast<float>(bounds.top) * px_to_dip;
    const float right = static_cast<float>(bounds.right) * px_to_dip;
    const float bottom = static_cast<float>(bounds.bottom) * px_to_dip;
    const float available_width = std::max(0.0f, right - left);
    const float available_height = std::max(0.0f, bottom - top);

    ComPtr<IDWriteTextLayout> layout;
    const auto label_length = static_cast<UINT32>(wcslen(label));
    if (FAILED(g_write_factory->CreateTextLayout(
            label, label_length, g_text_format.Get(), available_width,
            available_height, layout.GetAddressOf()))) {
        return false;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return false;

    const int available_width_dip = static_cast<int>(available_width + 0.5f);
    const int text_width_dip = static_cast<int>(metrics.widthIncludingTrailingWhitespace + 0.5f);
    const int pill_width_dip = status_pill_width_dip(text_width_dip,
                                                     available_width_dip);
    const float pill_width = std::min(available_width,
                                     static_cast<float>(pill_width_dip));
    const float pill_left = left + (available_width - pill_width) / 2.0f;
    const D2D1_ROUNDED_RECT pill{
        D2D1::RectF(pill_left, top, pill_left + pill_width, bottom),
        available_height / 2.0f, available_height / 2.0f};
    const float text_left_inset = 22.0f;
    const float text_right_inset = 8.0f;
    if (FAILED(layout->SetMaxWidth(std::max(
            0.0f, pill_width - text_left_inset - text_right_inset))) ||
        FAILED(layout->SetMaxHeight(available_height)) ||
        FAILED(layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER)) ||
        FAILED(layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER))) {
        return false;
    }

    ComPtr<ID2D1SolidColorBrush> fill_brush;
    ComPtr<ID2D1SolidColorBrush> border_brush;
    ComPtr<ID2D1SolidColorBrush> accent_brush;
    ComPtr<ID2D1SolidColorBrush> text_brush;
    if (FAILED(g_target->CreateSolidColorBrush(to_color(fill), fill_brush.GetAddressOf())) ||
        FAILED(g_target->CreateSolidColorBrush(to_color(border), border_brush.GetAddressOf())) ||
        FAILED(g_target->CreateSolidColorBrush(to_color(accent), accent_brush.GetAddressOf())) ||
        FAILED(g_target->CreateSolidColorBrush(to_color(text), text_brush.GetAddressOf()))) {
        return false;
    }

    const float dot_diameter = 7.0f;
    const float dot_center_x = pill_left + 16.5f;
    const float dot_center_y = top + available_height / 2.0f;
    const D2D1_ELLIPSE dot{D2D1::Point2F(dot_center_x, dot_center_y),
                            dot_diameter / 2.0f, dot_diameter / 2.0f};
    const D2D1_POINT_2F text_origin{
        pill_left + text_left_inset, top};

    g_target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    g_target->BeginDraw();
    g_target->FillRoundedRectangle(&pill, fill_brush.Get());
    g_target->DrawRoundedRectangle(&pill, border_brush.Get(), px_to_dip);
    g_target->FillEllipse(&dot, accent_brush.Get());
    g_target->DrawTextLayout(text_origin, layout.Get(), text_brush.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
    const HRESULT draw_result = g_target->EndDraw();
    if (draw_result == D2DERR_RECREATE_TARGET) {
        g_target.Reset();
        g_target_dpi = 0;
        return false;
    }
    return SUCCEEDED(draw_result);
}

} // namespace sr::ui
