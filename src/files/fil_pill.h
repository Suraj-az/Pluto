// Pluto "files" module - the floating bar of the book views: previous, page (click to type one), next, zoom, fit to width, two pages.
#pragma once
#include "docs/doc_common.h"
#include "ui/overlay.h"
#include "ui/ui.h"

namespace glimpse::fil {

class BookPill {
public:
    struct State {
        std::wstring label;               // "Page 3 of 12"
        int count = 1, page = 0;          // for typing a page; count < 2: the label can't be clicked
        bool back = true, on = true;      // the left and the right button
        int percent = 100;
        bool fit = false, two = false, canTwo = false;
        bool pages = true;                // false: no fit and no two pages buttons
    };
    enum class Do { Left, Right, Out, Reset, In, Fit, Two };

    std::function<State()> state;
    std::function<void(Do)> act;
    std::function<void(int)> go;
    std::function<void(WPARAM)> wheel;
    std::function<void(const RECT&)> pick;   // instead of typing a page: a list to choose from, at this place on the screen

    void Create(IHost& h, float labelWidth) {
        namespace Tok = ui::Tok;
        host_ = &h;
        if (ov_) return;
        ov_ = h.CreateOverlay();
        const bool two = state().pages;
        int s[8]{};
        auto build = [&](ui::Row& r) {
            s[0] = r.Left(Tok::Btn); s[1] = r.Left(labelWidth); s[2] = r.Left(Tok::Btn);
            r.SepLeft();
            for (int k : {3, 4, 5}) s[k] = r.Left(k == 4 ? 56 : Tok::Btn);
            if (two) for (int k : {6, 7}) s[k] = r.Left(Tok::Btn);
        };
        ui::Row probe(D2D1::RectF(0, 0, 0, Tok::Btn));
        build(probe);
        const float w = probe.MinWidth();
        ui::Row r(D2D1::RectF(kL + Tok::PillPad, kT + Tok::PillPad, kL + Tok::PillPad + w, kT + Tok::PillPad + Tok::Btn));
        build(r);
        r.Layout();
        for (int k = 0; k < (two ? 8 : 6); ++k) b_[k].rect = r.Rect(s[k]);
        seps_ = r.Separators();
        ov_->Place(ui::Anchor::BottomCenter, 2 * kL + w + 2 * Tok::PillPad, kT + Tok::PillH + kB, Tok::S2);
        ov_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return Render(rt, sz); };
        ov_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w2) { return Mouse(m, p, w2); };
        ov_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            const State s = state();
            c = {{&b_[0], L"Previous"}, {s.count < 2 && !pick ? nullptr : &b_[1], pick ? s.label + L", contents" : s.label + L", go to page", false, !pick},
                 {&b_[2], L"Next"}, {&b_[3], L"Zoom out"}, {&b_[4], Format(L"Zoom %d%%, reset", s.percent)}, {&b_[5], L"Zoom in"}};
            if (s.pages) { c.push_back({&b_[6], L"Fit to width", true}); c.push_back({&b_[7], L"Two pages", true}); }
        };
        field_.digitsOnly = true;
        field_.maxLen = 6;
    }
    void Close() { ov_.reset(); typing_ = false; }
    void Refresh() { if (ov_) ov_->Invalidate(); }
    bool Typing() const { return typing_; }
    void Open() {   // the list, from the keyboard
        if (!ov_ || !pick) return;
        RECT r{};
        GetWindowRect(ov_->Hwnd(), &r);
        const float k = host_->Scale();
        const D2D1_RECT_F& b = b_[1].rect;
        pick(RECT{r.left + LONG(b.left * k), r.top + LONG(b.top * k), r.left + LONG(b.right * k), r.top + LONG(b.bottom * k)});
    }

    void Type() {
        const State s = state();
        if (!ov_ || s.count < 2) return;
        typing_ = field_.focused = true;
        field_.Set(std::to_wstring(s.page + 1));
        field_.SelectAll();
        ov_->Keep(true);
        ov_->Poke();
        ov_->Invalidate();
    }
    void End(bool commit) {
        if (!typing_) return;
        typing_ = field_.focused = false;
        if (ov_) { ov_->Keep(false); ov_->Poke(); ov_->Invalidate(); }
        if (commit && !field_.text.empty()) go(_wtoi(field_.text.c_str()) - 1);
    }
    bool WantsKey(UINT vk) const { return typing_ && (vk == VK_ESCAPE || vk == VK_RETURN || docs::TextField::EditingKey(vk)); }
    bool OnChar(wchar_t ch) {
        if (!typing_) return false;
        bool changed = false;
        const bool used = field_.Char(ch, &changed);
        Refresh();
        return used;
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) {
        if (!typing_) return false;
        if (vk == VK_ESCAPE || vk == VK_RETURN) { End(vk == VK_RETURN); return true; }
        bool changed = false;
        const bool used = field_.Key(vk, ctrl, shift, host_->Window(), &changed);
        Refresh();
        return used;
    }

private:
    static constexpr float kL = 5, kT = 2, kB = 9;   // the shadow Painter::Panel draws

    bool Render(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
        namespace Tok = ui::Tok;
        const Theme& th = host_->GetTheme();
        ui::Painter p(rt, th, host_->DWrite());
        const State s = state();
        const D2D1_RECT_F panel{kL, kT, sz.width - kL, kT + Tok::PillH};
        p.Panel(panel, Tok::Radius);
        b_[0].enabled = s.back;
        b_[2].enabled = s.on;
        for (auto& r : seps_) p.FillRound(r, 0, th.border);
        p.IconButton(b_[0], ui::Icon::Left, Tok::Icon);
        p.IconButton(b_[2], ui::Icon::Right, Tok::Icon);
        auto hover = [&](ui::Button& b) {
            const float h = std::max(b.hoverAnim.Value(), b.pressed ? 1.f : 0.f);
            if (h > 0.01f) p.FillRound(b.rect, Tok::RadiusSm, ui::WithAlpha(th.subtleHover, th.subtleHover.a * h));
        };
        const D2D1_RECT_F l = b_[1].rect;
        if (typing_) {
            const float cy = (panel.top + panel.bottom) / 2, w = 16.f + 8.f * std::max<size_t>(2, std::to_wstring(s.count).size());
            const D2D1_RECT_F f = D2D1::RectF(l.left + Tok::S1, cy - 14, l.left + Tok::S1 + w, cy + 14);
            field_.Draw(p, rt, host_->DWrite(), f, L"", Tok::Text, true, 1);
            p.Text(Format(L"of %d", s.count), D2D1::RectF(f.right + Tok::S2, panel.top, l.right, panel.bottom), Tok::Text, th.textDim, 0);
        } else {
            if (s.count > 1 || pick) hover(b_[1]);
            p.Text(s.label, pick ? D2D1::RectF(l.left + Tok::S2, l.top, l.right - Tok::S2, l.bottom) : l, Tok::Text, th.text, 1);
        }
        p.IconButton(b_[3], ui::Icon::ZoomOut, Tok::Icon);
        hover(b_[4]);
        p.Text(Format(L"%d%%", s.percent), b_[4].rect, Tok::Text, th.text, 1);
        p.IconButton(b_[5], ui::Icon::ZoomIn, Tok::Icon);
        if (s.pages) {
            b_[6].toggled = s.fit;
            p.IconButton(b_[6], ui::Icon::FitPage, Tok::Icon);
            // Two page outlines: Segoe Fluent Icons has no glyph for it
            ui::Button& b = b_[7];
            b.enabled = s.canTwo;
            b.toggled = s.two;
            p.IconButton(b, L' ', Tok::Icon);
            const D2D1_COLOR_F c = !b.enabled ? th.textDisabled : s.two ? th.accent : th.text;
            const float x = (b.rect.left + b.rect.right) / 2, y = (b.rect.top + b.rect.bottom) / 2;
            p.StrokeRound(D2D1::RectF(x - 7.5f, y - 5.5f, x - 0.75f, y + 5.5f), 1.5f, c, 1.5f);
            p.StrokeRound(D2D1::RectF(x + 0.75f, y - 5.5f, x + 7.5f, y + 5.5f), 1.5f, c, 1.5f);
        }
        for (auto& b : b_) if (b.hoverAnim.Running()) return true;
        return false;
    }
    bool Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_MOUSEWHEEL) { if (wheel) wheel(wp); return true; }
        static constexpr Do kDo[8] = {Do::Left, Do::Left, Do::Right, Do::Out, Do::Reset, Do::In, Do::Fit, Do::Two};
        for (int k : {0, 2, 3, 4, 5, 6, 7}) if (b_[k].Track(msg, pt)) { End(false); act(kDo[k]); Refresh(); return true; }
        const bool label = b_[1].Track(msg, pt);
        if (typing_) {
            if ((msg == WM_LBUTTONDOWN || (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON))) && field_.Hit(pt)) { field_.MouseAt(pt, msg == WM_LBUTTONDOWN, GetKeyState(VK_SHIFT) < 0); Refresh(); return true; }
            if (msg == WM_LBUTTONDOWN && !ui::InRect(b_[1].rect, pt)) { End(false); return true; }
            return msg != WM_MOUSELEAVE;
        }
        if (label) { if (pick) Open(); else Type(); return true; }
        return msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK;
    }

    IHost* host_ = nullptr;
    std::shared_ptr<ui::Overlay> ov_;
    ui::Button b_[8];
    std::vector<D2D1_RECT_F> seps_;
    docs::TextField field_;
    bool typing_ = false;
};

} // namespace glimpse::fil
