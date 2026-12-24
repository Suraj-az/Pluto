// Pluto - the version history list ("Changelog"): used by the Changelog window of PlutoSetup and embeddable in a card
// (Settings > Changelog has the same content as cards). Drawn with Direct2D into a rectangle; it has no window and no timer of its own.
//
//   ui::ChangelogView v;  v.rect = ...;  v.card = false;          // flush with the window (true = bordered card)
//   v.SetVersions(L"2.7.0", L"3.0.0");                             // badges: what is installed, what Setup is about to install
//   v.SetFilter(L"blend");                                         // "" = every release
//   v.Draw(rt, dw, painter);                                       // builds the layouts on first use / width change
//   host: WM_MOUSEWHEEL -> v.OnWheel(delta); keys -> v.OnKey(vk, ctrl); mouse -> v.OnMouse(msg, dipPoint)
//         while v.Animating() call v.Tick(NowMs()) from a ~15 ms timer, then redraw. Idle = no timer.
//   v.Release() frees every text layout (call on close).
//
// Efficiency: one IDWriteTextLayout per bullet, created once per (width, filter); only entries that intersect the
// viewport are drawn. Every entry of Changelog() is shown, word for word - nothing is collapsed or shortened.
#pragma once
#include "core/changelog.h"
#include "ui/ui.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace glimpse::ui {

class ChangelogView {
public:
    D2D1_RECT_F rect{};          // viewport
    bool dragging = false;       // the scroll bar thumb is being dragged
    bool card = true;            // draw a bordered card behind the list (embedded use)
    float maxColumn = 860;       // readable width of the text column
    float padX = Tok::S4;        // minimum side margin (the column is centred when the viewport is wider)
    float padTop = Tok::S2;
    float headSize = 20, bodySize = 14;
    std::vector<size_t> drawn;   // Changelog() indices drawn by the last Draw (tests)

    // ---- content
    void SetFilter(const std::wstring& q) {
        std::wstring l = Lower(q);
        if (l == query_ && filtered_) return;
        query_ = l;
        filtered_ = true;
        shown_.clear();
        const auto& all = Changelog();
        for (size_t i = 0; i < all.size(); ++i) if (Matches(all[i], query_)) shown_.push_back(i);
        built_ = false;
        pos_ = target_ = 0;
        animating_ = false;
    }
    size_t Count() { if (!filtered_) SetFilter(L""); return shown_.size(); }
    bool HasQuery() const { return !query_.empty(); }
    bool Shows(const ChangelogEntry& e) const { return Matches(e, query_); }
    // Badges. An empty or unknown version marks nothing; the installed one wins when both name the same entry.
    void SetVersions(const std::wstring& installed, const std::wstring& target) {
        if (installed == installed_ && target == targetVer_) return;
        installed_ = installed;
        targetVer_ = target;
        built_ = false;   // the scroll position stays
    }
    const wchar_t* BadgeOf(const ChangelogEntry& e) const {
        return IsVersion(e, installed_) ? L"Installed version" : IsVersion(e, targetVer_) ? L"New version" : nullptr;
    }

    // ---- scrolling (all clamp to [0, MaxScroll])
    void Scroll(float dy) { Jump(pos_ + dy); }                       // immediate
    void ScrollBy(float dy) { SetTarget(target_ + dy); }             // eased (host runs the timer while Animating())
    void ScrollTo(float y, bool animate) { if (animate) SetTarget(y); else Jump(y); }
    float Pos() const { return pos_; }
    float MaxScroll() const { return std::max(0.f, contentH_ - ViewH()); }
    bool Animating() const { return animating_; }
    bool Tick(double nowMs) {                                         // true while still moving
        if (!animating_) return false;
        double dt = last_ > 0 ? std::min(60.0, nowMs - last_) : 16.0;
        last_ = nowMs;
        pos_ += (target_ - pos_) * float(1.0 - std::exp(-dt / 65.0));
        if (std::fabs(target_ - pos_) < 0.5f) { pos_ = target_; animating_ = false; last_ = 0; }
        return animating_;
    }
    bool OnWheel(int delta) { ScrollBy(-float(delta) / WHEEL_DELTA * 72.f); return true; }   // precision touchpads send small deltas
    bool OnKey(UINT vk, bool ctrl) {   // true = handled
        float page = std::max(40.f, ViewH() - 48.f);
        switch (vk) {
        case VK_DOWN: ScrollBy(48.f); return true;
        case VK_UP: ScrollBy(-48.f); return true;
        case VK_NEXT: ScrollBy(page); return true;
        case VK_PRIOR: ScrollBy(-page); return true;
        case VK_HOME: ScrollTo(0, true); return true;
        case VK_END: ScrollTo(MaxScroll(), true); return true;
        }
        (void)ctrl;
        return false;
    }
    bool OnMouse(UINT msg, D2D1_POINT_2F p) {   // the scroll bar; true = consumed / redraw
        bool zone = MaxScroll() > 0 && p.x >= rect.right - 16 && p.x < rect.right && p.y >= rect.top && p.y < rect.bottom;
        switch (msg) {
        case WM_MOUSEMOVE:
            if (dragging) {
                D2D1_RECT_F t = Thumb();
                float th = t.bottom - t.top, tt = rect.top + 2, room = ViewH() - 4 - th;
                float k = room > 0 ? std::clamp((p.y - grab_ - tt) / room, 0.f, 1.f) : 0.f;
                Jump(k * MaxScroll());
                return true;
            }
            if (zone != hover_) { hover_ = zone; return true; }
            return false;
        case WM_MOUSELEAVE:
            if (hover_) { hover_ = false; return true; }
            return false;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
            if (!zone) return false;
            D2D1_RECT_F t = Thumb();
            if (p.y >= t.top && p.y < t.bottom) { dragging = true; grab_ = p.y - t.top; }
            else ScrollBy(p.y < t.top ? -(ViewH() - 48.f) : ViewH() - 48.f);
            return true;
        }
        case WM_LBUTTONUP: { bool d = dragging; dragging = false; return d; }
        }
        return false;
    }

    // ---- drawing
    float ColumnW() const { return std::max(120.f, std::min(maxColumn, rect.right - rect.left - 2 * padX)); }
    void EnsureBuilt(IDWriteFactory* dw, const Theme& th) {
        if (!filtered_) SetFilter(L"");
        float cw = ColumnW();
        if (!built_ || std::fabs(width_ - cw) > 0.5f || font_ != th.uiFont) Build(dw, th, cw);
    }
    void Draw(ID2D1RenderTarget* rt, IDWriteFactory* dw, Painter& p) {
        const Theme& th = p.theme;
        drawn.clear();
        if (card) p.Card(rect, Tok::Radius);
        EnsureBuilt(dw, th);
        if (!built_) return;
        pos_ = std::clamp(pos_, 0.f, MaxScroll());
        target_ = std::clamp(target_, 0.f, MaxScroll());
        D2D1_RECT_F clip = card ? D2D1::RectF(rect.left + 1, rect.top + 1, rect.right - 1, rect.bottom - 1) : rect;
        rt->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float left = rect.left + (rect.right - rect.left - width_) / 2, oy = rect.top - pos_;
        ID2D1SolidColorBrush* tb = p.Brush(th.text);
        D2D1_COLOR_F hl = th.findHit;
        for (size_t i = 0; i < entries_.size(); ++i) {
            Entry& e = entries_[i];
            float top = oy + e.y;
            if (top + e.h < clip.top) continue;
            if (top > clip.bottom) break;
            drawn.push_back(e.src);
            float hy = top + kTopPad;
            Highlight(rt, p, e.head.Get(), e.version, left, hy, hl);
            tb = p.Brush(th.text);
            rt->DrawTextLayout(D2D1::Point2F(left, hy), e.head.Get(), tb);
            if (e.badge) {
                D2D1_RECT_F b = D2D1::RectF(left + e.badgeX, hy + (kHeadH - 20) / 2, left + e.badgeX + e.badgeW, hy + (kHeadH - 20) / 2 + 20);
                p.Badge(D2D1::Point2F(b.left, (b.top + b.bottom) / 2), e.badgeText, e.installed ? BadgeKind::Solid : BadgeKind::Accent);
            }
            rt->DrawTextLayout(D2D1::Point2F(left + e.dateX, hy), e.date.Get(), p.Brush(th.textDim));
            for (Item& it : e.items) {
                float iy = top + it.y;
                if (iy + it.h < clip.top || iy > clip.bottom) continue;
                Highlight(rt, p, it.l.Get(), it.text, left + kIndent, iy, hl);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 9, iy + kLineH / 2.f), 2.f, 2.f), p.Brush(WithAlpha(th.textDim, 0.9f)));
                rt->DrawTextLayout(D2D1::Point2F(left + kIndent, iy), it.l.Get(), p.Brush(th.text));
            }
            if (i + 1 < entries_.size()) p.FillRound(D2D1::RectF(left, top + e.h - 1, left + width_, top + e.h), 0, th.border);
        }
        rt->PopAxisAlignedClip();
        if (MaxScroll() > 0) {
            D2D1_RECT_F t = Thumb();
            if (hover_ || dragging) p.FillRound(D2D1::RectF(rect.right - 12, rect.top, rect.right, rect.bottom), 6, th.subtleHover);
            p.ScrollThumb(D2D1::RectF(rect.right - 12, t.top, rect.right, t.bottom), hover_ || dragging);
        }
    }
    void Release() {   // free all text layouts (window closed)
        entries_.clear();
        entries_.shrink_to_fit();
        built_ = false;
        width_ = 0;
        contentH_ = 0;
        animating_ = false;
        drawn.clear();
    }

private:
    static constexpr float kTopPad = 16, kBottomPad = 20, kHeadH = 28, kHeadGap = 8, kItemGap = 6, kIndent = 24, kLineH = 20;
    struct Item { Microsoft::WRL::ComPtr<IDWriteTextLayout> l; float y = 0, h = 0; std::wstring text; };
    struct Entry {
        size_t src = 0;
        float y = 0, h = 0, badgeX = 0, badgeW = 0, dateX = 0;
        std::wstring version, badgeText;
        bool installed = false;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> head, date, badge;
        std::vector<Item> items;
    };

    static std::wstring Lower(std::wstring s) { for (auto& c : s) c = wchar_t(towlower(c)); return s; }
    static bool Matches(const ChangelogEntry& e, const std::wstring& q) {
        if (q.empty()) return true;
        if (Lower(e.version).find(q) != std::wstring::npos || Lower(e.date).find(q) != std::wstring::npos) return true;
        for (auto* i : e.items) if (Lower(i).find(q) != std::wstring::npos) return true;
        return false;
    }
    float ViewH() const { return rect.bottom - rect.top; }
    D2D1_RECT_F Thumb() const {
        float H = ViewH() - 4, max = MaxScroll();
        float t = std::max(32.f, H * ViewH() / std::max(1.f, contentH_));
        float y = rect.top + 2 + (H - t) * (max > 0 ? pos_ / max : 0.f);
        return D2D1::RectF(rect.right - 14, y, rect.right - 2, y + t);
    }
    void Jump(float y) { pos_ = target_ = std::clamp(y, 0.f, MaxScroll()); animating_ = false; last_ = 0; }
    void SetTarget(float y) {
        if (!AnimationsEnabled()) { Jump(y); return; }
        target_ = std::clamp(y, 0.f, MaxScroll());
        if (std::fabs(target_ - pos_) > 0.5f) animating_ = true;
    }
    void Highlight(ID2D1RenderTarget* rt, Painter& p, IDWriteTextLayout* l, const std::wstring& text, float ox, float oy, const D2D1_COLOR_F& c) {
        if (query_.empty() || !l) return;
        std::wstring low = Lower(text);
        for (size_t at = low.find(query_); at != std::wstring::npos; at = low.find(query_, at + query_.size())) {
            UINT32 n = 0;
            l->HitTestTextRange(UINT32(at), UINT32(query_.size()), ox, oy, nullptr, 0, &n);
            if (!n) continue;
            std::vector<DWRITE_HIT_TEST_METRICS> m(n);
            if (FAILED(l->HitTestTextRange(UINT32(at), UINT32(query_.size()), ox, oy, m.data(), n, &n))) continue;
            for (UINT32 k = 0; k < n; ++k)
                p.FillRound(D2D1::RectF(m[k].left - 1, m[k].top + 1, m[k].left + m[k].width + 1, m[k].top + m[k].height - 1), 3, c);
        }
        (void)rt;
    }
    void Build(IDWriteFactory* dw, const Theme& th, float cw) {
        Release();
        font_ = th.uiFont;
        width_ = cw;
        using Microsoft::WRL::ComPtr;
        auto fmt = [&](float size, DWRITE_FONT_WEIGHT w, bool nowrap, ComPtr<IDWriteTextFormat>& f) {
            if (FAILED(dw->CreateTextFormat(th.uiFont, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f))) return false;
            if (nowrap) { f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); }
            return true;
        };
        ComPtr<IDWriteTextFormat> fHead, fDate, fBadge, fBody;
        if (!fmt(headSize, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, fHead) || !fmt(12.f, DWRITE_FONT_WEIGHT_NORMAL, true, fDate) ||
            !fmt(12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, fBadge) || !fmt(bodySize, DWRITE_FONT_WEIGHT_NORMAL, false, fBody))
            return;
        fBadge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fBody->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, kLineH, kLineH * 0.8f);
        const auto& all = Changelog();
        float y = padTop;
        auto width = [](IDWriteTextLayout* l) { DWRITE_TEXT_METRICS m{}; l->GetMetrics(&m); return m.widthIncludingTrailingWhitespace; };
        for (size_t idx : shown_) {
            const ChangelogEntry& ce = all[idx];
            Entry e;
            e.src = idx;
            e.y = y;
            e.version = ce.version;
            dw->CreateTextLayout(ce.version, UINT32(wcslen(ce.version)), fHead.Get(), 400.f, kHeadH, &e.head);
            float x = e.head ? width(e.head.Get()) : 0;
            if (const wchar_t* t = BadgeOf(ce)) {
                e.badgeText = t;
                e.installed = IsVersion(ce, installed_);
                dw->CreateTextLayout(t, UINT32(wcslen(t)), fBadge.Get(), 1000.f, 20.f, &e.badge);
                e.badgeW = (e.badge ? width(e.badge.Get()) : 40.f) + 18;
                if (e.badge) e.badge->SetMaxWidth(e.badgeW);
                if (e.badge) e.badge->SetMaxHeight(20.f);
                e.badgeX = x + 10;
                x = e.badgeX + e.badgeW;
            }
            e.dateX = x + 12;
            dw->CreateTextLayout(ce.date, UINT32(wcslen(ce.date)), fDate.Get(), 400.f, kHeadH, &e.date);
            float cy = y + kTopPad + kHeadH + kHeadGap;
            for (auto* s : ce.items) {
                Item it;
                it.text = s;
                dw->CreateTextLayout(s, UINT32(wcslen(s)), fBody.Get(), std::max(40.f, cw - kIndent), 10000.f, &it.l);
                DWRITE_TEXT_METRICS m{};
                if (it.l) it.l->GetMetrics(&m);
                it.h = std::max(kLineH, std::ceil(m.height));
                it.y = cy - y;
                cy += it.h + kItemGap;
                e.items.push_back(std::move(it));
            }
            if (!ce.items.empty()) cy -= kItemGap;
            e.h = cy + kBottomPad - y;
            y += e.h;
            entries_.push_back(std::move(e));
        }
        contentH_ = y + padTop;
        built_ = true;
    }

    std::vector<Entry> entries_;
    std::vector<size_t> shown_;
    std::wstring query_, font_, installed_, targetVer_;
    bool filtered_ = false, built_ = false, hover_ = false, animating_ = false;
    float width_ = 0, contentH_ = 0, pos_ = 0, target_ = 0, grab_ = 0;
    double last_ = 0;
};

} // namespace glimpse::ui
