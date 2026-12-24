// docs module UI pieces: a self-drawn text box (find box, PDF page number) and the find bar overlay.
// Keys come from the host: WantsKey() routes typing/editing keys to us before the host's own keys
// (so Space / Esc / arrows don't close or navigate while the box has focus), OnChar() delivers the
// layout-translated characters.
#include "doc_common.h"
#include "ui/ui_tree.h"
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <windowsx.h>

namespace glimpse {
namespace docs {

// ---------------------------------------------------------------- helpers
wchar_t Fold(wchar_t c) {
    static wchar_t* table = [] {
        auto* t = new wchar_t[65536];
        for (int i = 0; i < 65536; ++i) t[i] = (wchar_t)i;
        t[0] = 0;
        CharLowerBuffW(t + 1, 65535);
        return t;
    }();
    return table[(uint16_t)c];
}

bool IsWordChar(wchar_t c) { return c == L'_' || iswalnum(c) != 0 || (c >= 0xC0 && c != 0xD7 && c != 0xF7 && iswalpha(c)); }

bool TestNoLaunch() {
    wchar_t buf[8];
    DWORD n = GetEnvironmentVariableW(L"PLUTO_TEST_NOLAUNCH", buf, 8);
    return n > 0 && n < 8 && buf[0] != L'0';
}

void LaunchUrl(IHost& host, const std::wstring& url) {
    if (url.empty()) return;
    if (TestNoLaunch()) {
        Log(L"docs: link (test, not launched): %s", url.c_str());
        host.SetStatus(L"Link: " + url);
        return;
    }
    Log(L"docs: opening link %s", url.c_str());
    // Only real URL schemes go to the shell (never run arbitrary paths from a document).
    ShellExecuteW(host.Window(), L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::wstring ClipboardText(HWND owner) {
    std::wstring out;
    if (!OpenClipboard(owner)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = (const wchar_t*)GlobalLock(h)) { out = p; GlobalUnlock(h); }
    }
    CloseClipboard();
    return out;
}


// ---------------------------------------------------------------- TextField
bool TextField::EditingKey(UINT vk) {
    switch (vk) {
    case VK_SPACE: case VK_BACK: case VK_DELETE: case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END: return true;
    }
    return (vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') || (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) ||
           (vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_8) || vk == VK_OEM_102;
}

size_t TextField::WordLeft(size_t i) const {
    while (i > 0 && !IsWordChar(text[i - 1])) --i;
    while (i > 0 && IsWordChar(text[i - 1])) --i;
    return i;
}
size_t TextField::WordRight(size_t i) const {
    while (i < text.size() && IsWordChar(text[i])) ++i;
    while (i < text.size() && !IsWordChar(text[i])) ++i;
    return i;
}

bool TextField::DeleteSel() {
    if (!HasSel()) return false;
    size_t a = std::min(anchor, caret), b = std::max(anchor, caret);
    text.erase(a, b - a);
    caret = anchor = a;
    return true;
}

void TextField::Insert(const std::wstring& s) {
    DeleteSel();
    std::wstring t;
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
        if (c < 0x20) continue;
        if (digitsOnly && !iswdigit(c)) continue;
        t += c;
    }
    if (text.size() + t.size() > maxLen) t.resize(maxLen > text.size() ? maxLen - text.size() : 0);
    text.insert(caret, t);
    caret += t.size();
    anchor = caret;
}

bool TextField::Key(UINT vk, bool ctrl, bool shift, HWND owner, bool* changed) {
    *changed = false;
    auto move = [&](size_t to) { caret = to; if (!shift) anchor = caret; };
    switch (vk) {
    case VK_LEFT:
        if (HasSel() && !shift) { move(std::min(anchor, caret)); return true; }
        move(ctrl ? WordLeft(caret) : caret > 0 ? caret - 1 : 0);
        return true;
    case VK_RIGHT:
        if (HasSel() && !shift) { move(std::max(anchor, caret)); return true; }
        move(ctrl ? WordRight(caret) : std::min(text.size(), caret + 1));
        return true;
    case VK_HOME: move(0); return true;
    case VK_END: move(text.size()); return true;
    case VK_BACK:
        if (!DeleteSel() && caret > 0) {
            size_t to = ctrl ? WordLeft(caret) : caret - 1;
            text.erase(to, caret - to);
            caret = anchor = to;
        }
        *changed = true;
        return true;
    case VK_DELETE:
        if (!DeleteSel() && caret < text.size()) {
            size_t to = ctrl ? WordRight(caret) : caret + 1;
            text.erase(caret, to - caret);
        }
        *changed = true;
        return true;
    }
    if (ctrl) {
        switch (vk) {
        case 'A': SelectAll(); return true;
        case 'C': case VK_INSERT:
            if (HasSel()) CopyTextToClipboard(owner, text.substr(std::min(anchor, caret), std::max(anchor, caret) - std::min(anchor, caret)));
            return true;
        case 'X':
            if (HasSel()) {
                CopyTextToClipboard(owner, text.substr(std::min(anchor, caret), std::max(anchor, caret) - std::min(anchor, caret)));
                DeleteSel();
                *changed = true;
            }
            return true;
        case 'V': Insert(ClipboardText(owner)); *changed = true; return true;
        }
        return false;
    }
    if (shift && vk == VK_INSERT) { Insert(ClipboardText(owner)); *changed = true; return true; }
    // Printable keys are ours while focused (so they don't fire shortcuts); the characters
    // themselves arrive through Char() (WM_CHAR, already translated for the keyboard layout).
    return EditingKey(vk);
}

bool TextField::Char(wchar_t ch, bool* changed) {
    *changed = false;
    if (ch < 0x20 || ch == 0x7F) return ch == L'\b' || ch == L'\r' || ch == 0x1B || ch == 1 || ch == 3 || ch == 22 || ch == 24;
    Insert(std::wstring(1, ch));
    *changed = true;
    return true;
}

void TextField::Draw(ui::Painter& p, ID2D1RenderTarget* rt, IDWriteFactory* dw, const D2D1_RECT_F& r,
                     const std::wstring& placeholder, float fontSize, bool frame, int align) {
    rect_ = r;
    const Theme& th = p.theme;
    if (frame) {
        p.TextField(r, false, focused);   // ui kit: control fill, hairline, accent bottom line while focused
    }
    float padX = frame ? 8.f : 2.f;
    D2D1_RECT_F in{r.left + padX, r.top, r.right - padX, r.bottom};
    float w = std::max(1.f, in.right - in.left);
    if (text.empty()) {
        if (!placeholder.empty() && !focused) p.Text(placeholder, in, fontSize, th.textDim, align);
        else if (!placeholder.empty()) p.Text(placeholder, in, fontSize, ui::WithAlpha(th.textDim, 0.7f), align);
    }
    static ComPtr<IDWriteTextFormat> fmt;
    static float fmtSize = 0;
    if (!fmt || fmtSize != fontSize) {
        fmt.Reset();
        dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             fontSize, L"", &fmt);
        if (fmt) {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        fmtSize = fontSize;
    }
    tl_.Reset();
    if (!fmt) return;
    dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt.Get(), 100000.f, r.bottom - r.top, &tl_);
    if (!tl_) return;
    DWRITE_TEXT_METRICS m{};
    tl_->GetMetrics(&m);
    float cx = 0, cy = 0;
    DWRITE_HIT_TEST_METRICS hm{};
    tl_->HitTestTextPosition((UINT32)caret, FALSE, &cx, &cy, &hm);
    // keep the caret visible
    if (cx - scroll_ > w - 2) scroll_ = cx - w + 2;
    if (cx - scroll_ < 0) scroll_ = cx;
    if (m.widthIncludingTrailingWhitespace - scroll_ < w - 2) scroll_ = std::max(0.f, m.widthIncludingTrailingWhitespace - w + 2);
    float x0 = in.left - scroll_;
    if (align == 1 && m.widthIncludingTrailingWhitespace < w) { scroll_ = 0; x0 = in.left + (w - m.widthIncludingTrailingWhitespace) / 2; }
    textX_ = x0;
    rt->PushAxisAlignedClip(D2D1_RECT_F{in.left - 1, r.top + 1, in.right + 1, r.bottom - 1}, D2D1_ANTIALIAS_MODE_ALIASED);
    if (focused && HasSel()) {
        size_t a = std::min(anchor, caret), b = std::max(anchor, caret);
        DWRITE_HIT_TEST_METRICS sm[8];
        UINT32 cnt = 0;
        if (SUCCEEDED(tl_->HitTestTextRange((UINT32)a, (UINT32)(b - a), x0, r.top, sm, 8, &cnt)))
            for (UINT32 k = 0; k < cnt; ++k)
                rt->FillRectangle(D2D1_RECT_F{sm[k].left, r.top + 5, sm[k].left + sm[k].width, r.bottom - 5},
                                  p.Brush(ui::WithAlpha(th.accent, 0.4f)));
    }
    rt->DrawTextLayout(D2D1::Point2F(x0, r.top), tl_.Get(), p.Brush(th.text));
    if (focused) {
        float x = std::round(x0 + cx);
        rt->FillRectangle(D2D1_RECT_F{x, r.top + 7, x + 1, r.bottom - 7}, p.Brush(th.text));
    }
    rt->PopAxisAlignedClip();
}

void TextField::MouseAt(D2D1_POINT_2F p, bool down, bool shift) {
    size_t pos = text.size();
    if (tl_) {
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        tl_->HitTestPoint(p.x - textX_, (rect_.bottom - rect_.top) / 2, &trailing, &inside, &m);
        pos = std::min<size_t>(text.size(), m.textPosition + (trailing ? m.length : 0));
    }
    caret = pos;
    if (down && !shift) anchor = pos;
}

// ---------------------------------------------------------------- FindBar
namespace {
// Panel = Tok::PillPad + field + count + 4 buttons + 2 group gaps + PillPad; the overlay adds room for the shadow.
constexpr float kFindFieldW = 200.f, kFindFieldMin = 90.f, kFindCountW = 76.f;
constexpr float kFindShL = 5, kFindShT = 2, kFindShR = 5, kFindShB = 9;
constexpr float kFindW = kFindShL + 2 * ui::Tok::PillPad + kFindFieldW + kFindCountW + 4 * ui::Tok::Btn + 3 * ui::Tok::BtnGap +
                         2 * ui::Tok::GroupGap + kFindShR;
constexpr float kFindH = kFindShT + ui::Tok::PillH + kFindShB;
}

void FindBar::Open(const std::wstring& seed) {
    if (!ov_) {
        ov_ = host_.CreateOverlay();
        ov_->Place(ui::Anchor::TopRight, kFindW, kFindH, ui::Tok::S2);
        ov_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return Render(rt, sz); };
        ov_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w) { return Mouse(m, p, w); };
        ov_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            c = {{&case_, L"Match case", true}, {&prev_, L"Previous result"}, {&next_, L"Next result"}, {&close_, L"Close find"}};
        };
        ov_->SetAutoHide(false);
        ov_->Keep(true);
    }
    ui::Announce(host_.Window(), L"Find");
    bool changed = !seed.empty() && seed != field_.text;
    if (!seed.empty()) field_.Set(seed);
    field_.SelectAll();
    field_.focused = true;
    ov_->Poke();
    ov_->Invalidate();
    if (changed || !field_.text.empty()) Changed();
}

void FindBar::Close() {
    if (!ov_) return;
    ov_->Keep(false);
    ov_->HideNow();
    ov_.reset();            // destroys the overlay window (the host only holds a weak reference)
    field_.focused = false;
    if (onClosed) onClosed();
}

void FindBar::SetFocus(bool f) {
    if (!ov_ || field_.focused == f) return;
    field_.focused = f;
    ov_->Invalidate();
}

void FindBar::SetResult(int cur, int total, bool busy, bool capped, const wchar_t* none) {
    none_ = none;
    if (!busy && ov_ && !field_.text.empty() && (busy_ || cur != cur_ || total != total_))
        ui::Announce(host_.Window(), total ? Format(L"%d of %d", cur + 1, total) : none_);
    cur_ = cur; total_ = total; busy_ = busy; capped_ = capped;
    if (ov_) ov_->Invalidate();
}

bool FindBar::WantsKey(UINT vk) const {
    if (!ov_) return false;
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    if (vk == VK_ESCAPE || keys::Is(L"doc.find_next", vk, ctrl, shift) || keys::Is(L"doc.find_prev", vk, ctrl, shift)) return true;
    if (!field_.focused) return false;
    return vk == VK_RETURN || vk == VK_UP || vk == VK_DOWN || TextField::EditingKey(vk);
}

bool FindBar::OnKey(UINT vk, bool ctrl, bool shift) {
    if (!ov_) return false;
    if (vk == VK_ESCAPE) { Close(); return true; }
    if (keys::Is(L"doc.find_next", vk, ctrl, shift)) { if (onStep) onStep(1); return true; }
    if (keys::Is(L"doc.find_prev", vk, ctrl, shift)) { if (onStep) onStep(-1); return true; }
    if (!field_.focused) return false;

    if (vk == VK_RETURN) { if (onStep) onStep(shift ? -1 : 1); return true; }
    if (vk == VK_UP || vk == VK_DOWN) { if (onStep) onStep(vk == VK_UP ? -1 : 1); return true; }   // not file navigation while typing
    bool changed = false;
    bool used = field_.Key(vk, ctrl, shift, host_.Window(), &changed);
    if (changed) Changed();
    else if (used) ov_->Invalidate();
    return used;
}

bool FindBar::OnChar(wchar_t ch) {
    if (!ov_ || !field_.focused) return false;
    bool changed = false;
    bool used = field_.Char(ch, &changed);
    if (changed) Changed();
    return used;
}

bool FindBar::Render(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host_.GetTheme();
    ui::Painter p(rt, th, host_.DWrite());
    namespace Tok = ui::Tok;
    D2D1_RECT_F panel{kFindShL, kFindShT, sz.width - kFindShR, kFindShT + Tok::PillH};
    p.Panel(panel, Tok::Radius);
    // [ Find ........ ] [3 of 12] | [Aa] [^] [v] | [x]   (ui::Row + Tok)
    std::wstring count;
    const std::wstring at = FormatCount(cur_ + 1) + L" of " + FormatCount(total_);
    if (busy_ && field_.text.size()) count = total_ ? at + L"…" : L"Searching…";
    else if (!field_.text.empty()) count = total_ ? at + (capped_ ? L"+" : L"") : none_;
    // The count gets the room it needs, the field the rest. Too narrow for all: without Match case, then without the count.
    const D2D1_RECT_F area = D2D1::RectF(panel.left + Tok::PillPad, panel.top + Tok::PillPad, panel.right - Tok::PillPad, panel.bottom - Tok::PillPad);
    float w[6] = {kFindFieldMin, std::max(kFindCountW, std::ceil(p.MeasureText(count, Tok::TextSm)) + 8), Tok::Btn, Tok::Btn, Tok::Btn, Tok::Btn};
    int s[6];
    auto build = [&](ui::Row& r) {
        for (int k = 0; k < 6; ++k) {
            if (k == 2 || k == 5) r.SepLeft();
            s[k] = w[k] > 0 ? r.Left(w[k], k ? Tok::Btn : 32.f) : -1;
        }
    };
    const float used = FitRow(area, w, {2, 1}, build).MinWidth();
    w[0] += std::max(0.f, area.right - area.left - used);
    const ui::Row row = FitRow(area, w, {}, build);
    case_.rect = row.Rect(s[2]);
    prev_.rect = row.Rect(s[3]);
    next_.rect = row.Rect(s[4]);
    close_.rect = row.Rect(s[5]);
    for (auto& line : row.Separators()) p.FillRound(line, 0, th.border);
    case_.toggled = matchCase_;
    bool any = total_ > 0;
    prev_.enabled = next_.enabled = any;
    if (w[1] > 0) p.Text(count, row.Rect(s[1]), Tok::TextSm, (!field_.text.empty() && !total_ && !busy_) ? th.critical : th.textDim, 1);
    field_.Draw(p, rt, host_.DWrite(), row.Rect(s[0]), L"Find", Tok::Text);
    if (Shown(case_)) p.IconButton(case_, ui::Icon::CaseSensitive, Tok::Icon);
    p.IconButton(prev_, ui::Icon::Up, Tok::Icon);
    p.IconButton(next_, ui::Icon::Down, Tok::Icon);
    p.IconButton(close_, ui::Icon::Close, Tok::Icon);
    bool anim = case_.hoverAnim.Running() || prev_.hoverAnim.Running() || next_.hoverAnim.Running() || close_.hoverAnim.Running();
    return anim;
}

bool FindBar::Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    (void)wp;
    if (!ov_) return false;
    bool shift = GetKeyState(VK_SHIFT) < 0;
    if (case_.Track(msg, pt)) { matchCase_ = !matchCase_; Changed(); return true; }
    if (prev_.Track(msg, pt)) { if (onStep) onStep(-1); return true; }
    if (next_.Track(msg, pt)) { if (onStep) onStep(1); return true; }
    if (close_.Track(msg, pt)) {
        // Not now: we're inside the overlay's window procedure, which must not be destroyed under it.
        std::weak_ptr<bool> alive = alive_;
        host_.Post([this, alive] { if (alive.lock()) Close(); });
        return true;
    }
    switch (msg) {
    case WM_LBUTTONDOWN:
        if (case_.Hit(pt) || prev_.Hit(pt) || next_.Hit(pt) || close_.Hit(pt)) return true;
        field_.focused = true;
        if (field_.Hit(pt)) { field_.MouseAt(pt, true, shift); dragField_ = true; }
        ov_->Invalidate();
        return true;
    case WM_LBUTTONDBLCLK:
        if (field_.Hit(pt)) { field_.focused = true; field_.SelectAll(); ov_->Invalidate(); }
        return true;
    case WM_MOUSEMOVE:
        if (dragField_ && (wp & MK_LBUTTON)) { field_.MouseAt(pt, false, false); ov_->Invalidate(); return true; }
        return false;
    case WM_LBUTTONUP:
        dragField_ = false;
        return true;
    }
    return false;
}

} // namespace docs
} // namespace glimpse
