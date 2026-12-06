#pragma once

#include <windows.h>

namespace sr::ui {

// Local-only rendering comparison. Returns false if Direct2D/DirectWrite
// cannot render this frame so the caller can keep its GDI fallback.
bool draw_status_pill_d2d(HDC hdc, const RECT& bounds, UINT dpi,
                          const wchar_t* label, COLORREF fill,
                          COLORREF border, COLORREF accent,
                          COLORREF text) noexcept;

} // namespace sr::ui
