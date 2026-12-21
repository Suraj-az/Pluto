// The read-only caption has no Open With split button. Its fixed metrics
// let the coordinator verify a click without querying an untrusted renderer.
#pragma once
#include <windows.h>

namespace glimpse {
constexpr float kIsolatedEditWidth = 80.f;
inline bool IsolatedEditHit(RECT title, POINT point, float scale) {
    if (scale <= 0) return false;
    float width = (title.right - title.left) / scale;
    float right = width - (width < 480.f ? 2 : 4) * 46.f - 8.f;
    float left = right - kIsolatedEditWidth;
    float top = ((title.bottom - title.top) / scale - 32.f) / 2;
    RECT button{ title.left + LONG(left * scale), title.top + LONG(top * scale),
                 title.left + LONG(right * scale), title.top + LONG((top + 32.f) * scale) };
    return left >= 132.f && PtInRect(&button, point);
}
}
