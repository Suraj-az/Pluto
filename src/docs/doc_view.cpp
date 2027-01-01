// ScrollView: anchor-based virtual scrolling shared by the text, markdown and CSV previewers.
#include "doc_common.h"
#include <algorithm>
#include <cmath>
#include <windowsx.h>

namespace glimpse {
namespace docs {

void ScrollView::CopySource() {
    if (!bar_) return;
    PublishSource(SourceText(), PartialSource());
}

void ScrollView::PublishSource(const std::wstring& text, bool partial) {
    if (text.empty()) { host.SetStatusNote(L"No text to copy"); return; }
    if (text.find(L'\0') != std::wstring::npos) { host.SetStatusNote(L"Cannot copy text containing null characters"); return; }
    if (!CopyTextToClipboard(host.Window(), text)) { host.SetStatusNote(L"Could not copy text"); return; }
    host.SetStatusNote(partial ? L"Loaded part copied" : L"Source text copied");
}

void ScrollView::SwitchView() {
    // Closing this viewer also destroys its overlay. Finish dispatching the click first.
    host.Post([this, weak = weak_from_this()] {
        if (auto p = weak.lock(); p && !p->Cancelled()) host.HostAction(L"doc.switch_view");
    });
}

void ScrollView::AddTextActions(Menu& m) {
    if (!bar_) return;   // still loading
    m.Add(kCmdCopySource, PartialSource() ? L"Copy loaded part" : L"Copy source text", nullptr, !SourceText().empty());
    if (switchable_) m.Add(kCmdSwitchView, sourceView_ ? L"Show preview" : L"Show source");
}

void ScrollView::InitTextBar(bool source, const bool* wrap) {
    namespace Tok = ui::Tok;
    sourceView_ = source;
    switchable_ = host.CanSwitchTextView();
    wrapState_ = wrap;
    bar_ = host.CreateOverlay();
    if (!bar_) return;
    const int count = switchable_ ? 3 : wrap ? 2 : 1;
    bar_->Place(ui::Anchor::BottomCenter, count * 102.f + 32, Tok::PillH + 16, Tok::S2);
    bar_->onRender = [this, count](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
        ui::Painter p(rt, host.GetTheme(), host.DWrite());
        p.Panel(D2D1::RectF(8, 5, sz.width - 8, 5 + Tok::PillH), Tok::Radius);
        const float w = (sz.width - 32) / count;
        float x = 16;
        bool animating = false;
        auto draw = [&](ui::Button& b, const wchar_t* label, wchar_t icon, bool active) {
            b.rect = D2D1::RectF(x + 2, 5 + Tok::PillPad, x + w - 2, 5 + Tok::PillPad + Tok::Btn);
            x += w;
            b.toggled = active;
            if (p.TextButtonWidth(label) > w - 4) p.IconButton(b, icon ? icon : ui::Icon::Text);
            else p.TextButton(b, label, active ? ui::BtnKind::Primary : ui::BtnKind::Subtle,
                              p.TextButtonWidth(label, icon) <= w - 4 ? icon : 0);
            animating |= b.hoverAnim.Running();
        };
        if (switchable_) {
            draw(previewBtn_, L"Preview", 0xE7B3, !sourceView_);
            draw(sourceBtn_, L"Source", 0xE943, sourceView_);
        } else if (wrapState_) draw(wrapBtn_, L"Wrap", 0, *wrapState_);
        copyBtn_.enabled = !SourceText().empty();
        draw(copyBtn_, PartialSource() ? L"Copy part" : L"Copy", ui::Icon::Copy, false);
        return animating;
    };
    bar_->onControls = [this](std::vector<ui::Overlay::Control>& out) {
        out.clear();
        if (switchable_) {
            out.push_back({&previewBtn_, L"Preview", true});
            out.push_back({&sourceBtn_, L"Source", true});
        } else if (wrapState_) out.push_back({&wrapBtn_, L"Word wrap", true});
        out.push_back({&copyBtn_, PartialSource() ? L"Copy loaded part" : L"Copy source text"});
    };
    bar_->onMouse = [this](UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) return ScrollView::OnMouse(msg, pt, wp);
        bool preview = previewBtn_.Track(msg, pt), source = sourceBtn_.Track(msg, pt);
        bool copy = copyBtn_.Track(msg, pt), wrap = wrapBtn_.Track(msg, pt);
        bar_->Invalidate();
        if (copy) CopySource();
        if (wrap && wrapState_) OnMenu(kCmdWrap);
        if (switchable_ && (sourceView_ ? preview : source)) SwitchView();
        return msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK || msg == WM_MOUSEMOVE;
    };
    bar_->Poke();
}

void ScrollView::InitView() {
    RECT r = host.ContentRectPx();
    float s = host.Scale();
    viewW_ = r.right / s;
    viewH_ = r.bottom / s;
    maxValid_ = false;
}

void ScrollView::OnResize(const RECT& px) {
    float s = host.Scale();
    float w = px.right / s, h = px.bottom / s;
    bool widthChanged = std::fabs(w - viewW_) > 0.01f;
    viewW_ = w;
    viewH_ = h;
    if (!IsReady()) return;
    if (widthChanged) OnWidthChanged();
    maxValid_ = false;
    ClampBottom();
    ClampX();
    host.Invalidate();
}

float ScrollView::ItemH(int i) {
    int n = Count();
    float h = ItemHeight(i);
    if (i == 0) h += PadTop();
    if (i == n - 1) h += PadBottom();
    return h;
}

void ScrollView::ComputeMax() {
    int n = Count();
    offsets_.clear();
    if (n && MeasureScrollExtent()) {
        offsets_.reserve(size_t(n) + 1);
        offsets_.push_back(0);
        for (int i = 0; i < n; ++i) offsets_.push_back(offsets_.back() + ItemH(i));
    }
    maxTop_ = 0;
    maxOff_ = 0;
    float acc = 0;
    for (int i = n - 1; i >= 0; --i) {
        acc += ItemH(i);
        if (acc >= viewH_) { maxTop_ = i; maxOff_ = acc - viewH_; break; }
    }
    maxValid_ = true;
}

bool ScrollView::AtBottom() {
    if (Count() == 0) return true;
    if (!maxValid_) ComputeMax();
    return pendingY_ >= 0 && (top_ > maxTop_ || (top_ == maxTop_ && topOff_ >= maxOff_ - 1));
}

void ScrollView::ToBottom() {
    pendingY_ = 0;
    if (Count() == 0) return;
    if (!maxValid_) ComputeMax();
    top_ = maxTop_; topOff_ = maxOff_;
    host.Invalidate();
}

void ScrollView::ClampBottom() {
    int n = Count();
    if (n == 0) { top_ = 0; topOff_ = 0; return; }
    if (!maxValid_) ComputeMax();
    top_ = std::clamp(top_, 0, n - 1);
    if (top_ > maxTop_ || (top_ == maxTop_ && topOff_ > maxOff_)) { top_ = maxTop_; topOff_ = maxOff_; }
    if (topOff_ < 0) topOff_ = 0;
    // A resize or zoom can shorten the Markdown block containing the saved anchor.
    if (!offsets_.empty()) topOff_ = std::min(topOff_, offsets_[top_ + 1] - offsets_[top_]);
}

void ScrollView::ScrollBy(float dy) {
    int n = Count();
    if (n == 0) return;
    if (!maxValid_) ComputeMax();
    if (dy > 0) {
        while (dy > 0) {
            if (top_ > maxTop_ || (top_ == maxTop_ && topOff_ >= maxOff_)) break;
            float h = ItemH(top_), rem = h - topOff_;
            if (dy < rem) { topOff_ += dy; dy = 0; }
            else if (top_ + 1 < n) { dy -= rem; ++top_; topOff_ = 0; }
            else { topOff_ = h; dy = 0; }
        }
    } else {
        while (dy < 0) {
            if (-dy <= topOff_) { topOff_ += dy; dy = 0; }
            else if (top_ > 0) { dy += topOff_; --top_; topOff_ = ItemH(top_); }
            else { topOff_ = 0; dy = 0; }
        }
    }
    ClampBottom();
}

void ScrollView::ScrollToItem(int i, float off) {
    top_ = i;
    topOff_ = off;
    ClampBottom();
}

void ScrollView::ClampX() {
    float avail = viewW_ - FixedLeft();
    float maxX = std::max(0.f, ContentWidth() - avail);
    scrollX_ = std::clamp(scrollX_, 0.f, maxX);
}

void ScrollView::ScrollX(float dx) {
    scrollX_ += dx;
    ClampX();
}

float ScrollView::PosOf(int i, float off) {
    if (!offsets_.empty()) return offsets_[i] + std::clamp(off, 0.f, offsets_[i + 1] - offsets_[i]);
    float h = std::max(1.f, ItemH(i));
    return i + std::min(off, h) / h;
}

void ScrollView::SetPos(float pos) {
    int n = Count();
    if (n == 0) return;
    if (!maxValid_) ComputeMax();
    pos = std::clamp(pos, 0.f, PosOf(maxTop_, maxOff_));
    if (offsets_.empty()) {
        top_ = std::clamp(int(pos), 0, n - 1);
        topOff_ = (pos - top_) * ItemH(top_);
    } else {
        auto after = std::upper_bound(offsets_.begin(), offsets_.end(), pos);
        top_ = std::clamp(int(after - offsets_.begin()) - 1, 0, n - 1);
        topOff_ = pos - offsets_[top_];
    }
    ClampBottom();
}

int ScrollView::ItemAtY(float y, float* outTop) {
    int n = Count();
    float y0 = -topOff_;
    for (int i = top_; i < n && y0 < viewH_ + 2000; ++i) {
        float h = ItemH(i);
        if (y < y0 + h) { if (outTop) *outTop = y0; return i; }
        y0 += h;
    }
    return -1;
}

void ScrollView::EnsureTimer() {
    if (!timerOn_) { host.StartTimer(15); timerOn_ = true; }
}

void ScrollView::Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    (void)rc;
    const Theme& th = host.GetTheme();
    if (!brush_) dc->CreateSolidColorBrush(th.text, &brush_);
    BeginFrame(dc);
    ClampBottom();
    int n = Count();
    float y = -topOff_;
    seen_.clear();
    for (int i = top_; i < n && y < viewH_; ++i) {
        float h = ItemHeight(i);
        float pt = ItemTopPad(i);
        DrawItem(dc, i, y + pt, h);
        seen_.push_back({i, y + pt});
        y += h + pt + (i == n - 1 ? PadBottom() : 0.f);
    }
    EndFrame(dc);

    // overlay scrollbars
    vbarShown_ = false;
    hbarShown_ = false;
    if (n > 0) {
        if (!maxValid_) ComputeMax();
        float maxPos = PosOf(maxTop_, maxOff_);
        if (maxPos > 0.0001f) {
            vbarShown_ = true;
            float frac = std::clamp(PosOf(top_, topOff_) / maxPos, 0.f, 1.f);
            // Use a fixed extent for both wheel scrolling and dragging. Counting visible blocks
            // makes the thumb shrink over a tall table and move backwards as headings enter view.
            const float total = offsets_.empty() ? float(n) : offsets_.back();
            const float track = std::max(0.f, viewH_ - 8);
            float len = std::clamp(track * (1.f - maxPos / total), std::min(28.f, track), track);
            float ty = 4 + frac * (track - len);
            vthumb_ = D2D1::RectF(viewW_ - 9, ty, viewW_ - 3, ty + len);
            ui::DrawScrollThumb(dc, brush_.Get(), th, D2D1::RectF(viewW_ - 12, ty, viewW_, ty + len), barHot_ == 1 || drag_ == Drag::VBar);
        }
        float avail = viewW_ - FixedLeft();
        float cw = ContentWidth();
        if (cw > avail + 0.5f && avail > 20) {
            hbarShown_ = true;
            float frac = std::clamp(scrollX_ / (cw - avail), 0.f, 1.f);
            float len = std::min(avail - 18.f, std::max(28.f, (avail - 18.f) * avail / cw));
            float tx = FixedLeft() + 4 + frac * (avail - 8 - len - 10);
            hthumb_ = D2D1::RectF(tx, viewH_ - 9, tx + len, viewH_ - 3);
            ui::DrawScrollThumb(dc, brush_.Get(), th, D2D1::RectF(tx, viewH_ - 12, tx + len, viewH_), barHot_ == 2 || drag_ == Drag::HBar, true);
        }
    }
}

bool ScrollView::WantsKey(UINT vk) { return find_ && find_->WantsKey(vk); }

bool ScrollView::OnChar(wchar_t ch) { return find_ && find_->OnChar(ch); }

bool ScrollView::OnKey(UINT vk, bool ctrl, bool shift) {
    if (find_ && find_->IsOpen() && find_->OnKey(vk, ctrl, shift)) return true;
    if (keys::Is(L"doc.find", vk, ctrl, shift)) {
        if (!MakeSearch(L"x", false)) return false;
        if (find_ && find_->Focused()) CloseFind();
        else OpenFind();
        return true;
    }
    bool next = keys::Is(L"doc.find_next", vk, ctrl, shift), prev = keys::Is(L"doc.find_prev", vk, ctrl, shift);
    if ((next || prev) && MakeSearch(L"x", false)) {
        if (!find_ || !find_->IsOpen()) OpenFind(); else FindStep(prev ? -1 : 1);
        return true;
    }
    if (DocKey(vk, ctrl, shift)) return true;
    float page = std::max(LineStep(), viewH_ - LineStep() * 2);
    if (keys::Is(L"doc.page_up", vk, ctrl, shift)) { pendingY_ -= page; EnsureTimer(); return true; }
    if (keys::Is(L"doc.page_down", vk, ctrl, shift)) { pendingY_ += page; EnsureTimer(); return true; }
    if (keys::Is(L"doc.top", vk, ctrl, shift)) { pendingY_ = 0; top_ = 0; topOff_ = 0; scrollX_ = 0; host.Invalidate(); return true; }
    if (keys::Is(L"doc.bottom", vk, ctrl, shift)) { ToBottom(); return true; }
    if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Zoom(+1); host.Invalidate(); return true; }
    if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Zoom(-1); host.Invalidate(); return true; }
    if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Zoom(0); host.Invalidate(); return true; }
    // Fine scrolling with Ctrl+arrows (plain arrows belong to file navigation).
    switch (vk) {
    case VK_UP: if (ctrl) { pendingY_ -= LineStep(); EnsureTimer(); return true; } break;
    case VK_DOWN: if (ctrl) { pendingY_ += LineStep(); EnsureTimer(); return true; } break;
    case VK_LEFT: if (ctrl) { pendingX_ -= LineStep() * 3; EnsureTimer(); return true; } break;
    case VK_RIGHT: if (ctrl) { pendingX_ += LineStep() * 3; EnsureTimer(); return true; } break;
    }
    return false;
}

bool ScrollView::OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEWHEEL: {
        float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
        UINT keys = GET_KEYSTATE_WPARAM(wp);
        if (keys & MK_CONTROL) {
            static float acc = 0;
            acc += d;
            while (acc >= 1) { Zoom(+1); acc -= 1; }
            while (acc <= -1) { Zoom(-1); acc += 1; }
            host.Invalidate();
            return true;
        }
        if (keys & MK_SHIFT) pendingX_ -= d * LineStep() * 6;
        else pendingY_ -= d * LineStep() * 3;
        EnsureTimer();
        return true;
    }
    case WM_MOUSEHWHEEL:
        pendingX_ += GET_WHEEL_DELTA_WPARAM(wp) / 120.f * LineStep() * 6;
        EnsureTimer();
        return true;
    case WM_RBUTTONDOWN:
        if (find_) find_->SetFocus(false);
        ContextPoint(pt);
        host.Invalidate();
        return false;   // the host shows the context menu on button-up
    case WM_LBUTTONDBLCLK:
        if (!HitVBar(pt) && !HitHBar(pt) && SelectWordAt(pt)) { host.Invalidate(); return true; }
        return false;
    case WM_LBUTTONDOWN: {
        lastPt_ = pt;
        if (find_) find_->SetFocus(false);
        if (HitVBar(pt)) {
            if (pt.y >= vthumb_.top && pt.y <= vthumb_.bottom) { pendingY_ = 0; drag_ = Drag::VBar; dragGrab_ = pt.y - vthumb_.top; }
            else { pendingY_ += (pt.y < vthumb_.top ? -1 : 1) * (viewH_ - LineStep() * 2); EnsureTimer(); }
            host.Invalidate();
            return true;
        }
        if (HitHBar(pt)) {
            if (pt.x >= hthumb_.left && pt.x <= hthumb_.right) { drag_ = Drag::HBar; dragGrab_ = pt.x - hthumb_.left; }
            else { pendingX_ += (pt.x < hthumb_.left ? -1 : 1) * (viewW_ - FixedLeft()) * 0.8f; EnsureTimer(); }
            host.Invalidate();
            return true;
        }
        if (SelectBegin(pt, (GetKeyState(VK_SHIFT) & 0x8000) != 0)) { drag_ = Drag::Select; host.Invalidate(); return true; }
        return false;
    }
    case WM_MOUSEMOVE:
        lastPt_ = pt;
        if (int hot = HitVBar(pt) ? 1 : HitHBar(pt) ? 2 : 0; hot != barHot_) { barHot_ = hot; host.Invalidate(); }
        if (drag_ == Drag::VBar) {
            float len = vthumb_.bottom - vthumb_.top, track = viewH_ - 8 - len;
            if (track > 0) {
                if (!maxValid_) ComputeMax();
                float frac = std::clamp((pt.y - dragGrab_ - 4) / track, 0.f, 1.f);
                SetPos(frac * PosOf(maxTop_, maxOff_));
                pendingY_ = 0;
            }
            host.Invalidate();
            return true;
        }
        if (drag_ == Drag::HBar) {
            float avail = viewW_ - FixedLeft(), cw = ContentWidth();
            float len = hthumb_.right - hthumb_.left, track = avail - 8 - len - 10;
            if (track > 0 && cw > avail) {
                float frac = std::clamp((pt.x - dragGrab_ - FixedLeft() - 4) / track, 0.f, 1.f);
                scrollX_ = frac * (cw - avail);
                ClampX();
            }
            host.Invalidate();
            return true;
        }
        if (drag_ == Drag::Select) {
            SelectMove(pt);
            if (pt.y < 0 || pt.y > viewH_ || pt.x < FixedLeft() || pt.x > viewW_) EnsureTimer();
            host.Invalidate();
            return true;
        }
        return false;
    case WM_LBUTTONUP:
        if (drag_ != Drag::None) {
            if (drag_ == Drag::Select) SelectEnd();
            drag_ = Drag::None;
            host.Invalidate();
            return true;
        }
        return false;
    case WM_MOUSELEAVE:
        if (barHot_) { barHot_ = 0; host.Invalidate(); }
        return false;
    }
    return false;
}

HCURSOR ScrollView::CursorAt(D2D1_POINT_2F pt) {
    if (HitVBar(pt) || HitHBar(pt)) return nullptr;
    if (InTextArea(pt)) return LoadCursor(nullptr, IDC_IBEAM);
    return nullptr;
}

void ScrollView::OnTimer() {
    bool active = false;
    if (std::fabs(pendingY_) > 0.5f) {
        float step = pendingY_ * 0.32f;
        if (std::fabs(step) < 1.f) step = std::copysign(std::min(1.f, std::fabs(pendingY_)), pendingY_);
        int t0 = top_; float o0 = topOff_;
        ScrollBy(step);
        pendingY_ -= step;
        if (t0 == top_ && o0 == topOff_) pendingY_ = 0;   // hit an end
        else active = true;
    } else {
        pendingY_ = 0;
    }
    if (std::fabs(pendingX_) > 0.5f) {
        float step = pendingX_ * 0.32f;
        if (std::fabs(step) < 1.f) step = std::copysign(std::min(1.f, std::fabs(pendingX_)), pendingX_);
        float x0 = scrollX_;
        ScrollX(step);
        pendingX_ -= step;
        if (x0 == scrollX_) pendingX_ = 0; else active = true;
    } else {
        pendingX_ = 0;
    }
    if (drag_ == Drag::Select) {
        // auto-scroll while dragging a selection outside the view
        float dy = lastPt_.y < 0 ? lastPt_.y : lastPt_.y > viewH_ ? lastPt_.y - viewH_ : 0;
        float dx = lastPt_.x < FixedLeft() ? lastPt_.x - FixedLeft() : lastPt_.x > viewW_ ? lastPt_.x - viewW_ : 0;
        if (dy) ScrollBy(std::clamp(dy, -60.f, 60.f) * 0.5f);
        if (dx) ScrollX(std::clamp(dx, -60.f, 60.f) * 0.5f);
        if (dx || dy) { SelectMove(lastPt_); active = true; }
    }
    if (!active) { host.StopTimer(); timerOn_ = false; }
    host.Invalidate();
}

} // namespace docs
} // namespace glimpse


namespace glimpse {
namespace docs {

// ---------------------------------------------------------------- find plumbing
void ScrollView::OpenFind() {
    if (!MakeSearch(L"x", false)) return;
    if (!find_) {
        find_ = std::make_unique<FindBar>(host);
        find_->onChange = [this] { Research(); };
        find_->onStep = [this](int d) { FindStep(d); };
        find_->onClosed = [this] {
            searchGen_->fetch_add(1);
            matches_.clear();
            curMatch_ = -1;
            host.Invalidate();
        };
    }
    find_->Open(FindSeed());
    host.Invalidate();
}

void ScrollView::CloseFind() {
    if (find_) find_->Close();
}

void ScrollView::Research() {
    if (!find_ || !find_->IsOpen()) return;
    uint64_t gen = searchGen_->fetch_add(1) + 1;
    std::wstring q = find_->Query();
    bool mc = find_->MatchCase();
    if (q.empty()) {
        matches_.clear();
        curMatch_ = -1;
        find_->SetResult(-1, 0, false, false);
        host.Invalidate();
        return;
    }
    std::wstring fq = q;
    if (!mc) for (auto& c : fq) c = Fold(c);
    SearchFn fn = MakeSearch(fq, mc);
    if (!fn) return;
    find_->SetResult(curMatch_, (int)matches_.size(), true, false);
    auto out = std::make_shared<std::vector<FindMatch>>();
    auto live = searchGen_;
    double t0 = NowMs();
    Async(
        [fn, out, live, gen] {
            auto stop = [&] { return live->load(std::memory_order_relaxed) != gen; };
            fn(*out, stop);
            std::sort(out->begin(), out->end());
        },
        [this, out, live, gen, t0] {
            if (live->load() != gen || !find_ || !find_->IsOpen()) return;
            Log(L"docs find: %zu matches in %.1f ms", out->size(), NowMs() - t0);
            matches_ = std::move(*out);
            curMatch_ = -1;
            if (!matches_.empty()) {
                // first match at or after the top of the view
                FindMatch key{FindFrom(), 0, 0};
                auto it = std::lower_bound(matches_.begin(), matches_.end(), key);
                // ... also when a tall item starts above it
                it = std::partition_point(it, matches_.end(), [&](const FindMatch& m) { return m.item == top_ && ItemTopPad(top_) + MatchSpan(m).second <= topOff_; });
                curMatch_ = it == matches_.end() ? 0 : int(it - matches_.begin());
                RevealMatch(matches_[curMatch_]);
            }
            find_->SetResult(curMatch_, (int)matches_.size(), false, matches_.size() >= kMaxMatches);
            host.Invalidate();
        });
}

void ScrollView::FindInNew(int dropped) {
    if (!find_ || !find_->IsOpen() || find_->Query().empty()) return;
    std::wstring q = find_->Query();
    const bool mc = find_->MatchCase();
    if (!mc) for (auto& c : q) c = Fold(c);
    const SearchFn fn = MakeSearch(q, mc);
    if (!fn) return;
    searchGen_->fetch_add(1);
    auto out = std::make_shared<std::vector<FindMatch>>();
    auto live = searchGen_;
    Async([fn, out, live, gen = live->load()] { fn(*out, [&] { return live->load(std::memory_order_relaxed) != gen; }); std::sort(out->begin(), out->end()); },
          [this, out, live, gen = live->load(), was = curMatch_ >= 0 && curMatch_ < int(matches_.size()) ? matches_[curMatch_] : FindMatch{-1, 0, 0}, dropped] {
              if (live->load() != gen || !find_ || !find_->IsOpen()) return;
              matches_ = std::move(*out);
              FindMatch key = was;
              key.item -= dropped;
              auto it = std::lower_bound(matches_.begin(), matches_.end(), key);
              curMatch_ = was.item < 0 || matches_.empty() ? -1 : it == matches_.end() ? int(matches_.size()) - 1 : int(it - matches_.begin());
              find_->SetResult(curMatch_, int(matches_.size()), false, matches_.size() >= kMaxMatches);
              host.Invalidate();
          });
}

void ScrollView::FindStep(int dir) {
    if (!find_ || matches_.empty()) return;
    int n = (int)matches_.size();
    curMatch_ = curMatch_ < 0 ? (dir > 0 ? 0 : n - 1) : (curMatch_ + dir + n) % n;
    RevealMatch(matches_[curMatch_]);
    find_->SetResult(curMatch_, n, false, matches_.size() >= kMaxMatches);
    host.Invalidate();
}

std::pair<const FindMatch*, const FindMatch*> ScrollView::MatchesIn(int item) const {
    if (matches_.empty()) return {nullptr, nullptr};
    FindMatch a{item, 0, 0}, b{item + 1, 0, 0};
    auto lo = std::lower_bound(matches_.begin(), matches_.end(), a);
    auto hi = std::lower_bound(lo, matches_.end(), b);
    if (lo == hi) return {nullptr, nullptr};
    return {&*lo, &*lo + (hi - lo)};
}

bool ScrollView::SpanVisible(int i, float top, float bottom) {
    if (i < top_) return false;
    float y = -topOff_;
    // The open find bar covers the top of the view: a match there counts as hidden.
    float minY = find_ && find_->IsOpen() ? 58.f : -0.5f;
    for (int k = top_; k < Count() && y < viewH_; ++k) {
        if (k == i) return y + ItemTopPad(k) + top >= minY && y + ItemTopPad(k) + bottom <= viewH_ - 16;   // room for a horizontal scrollbar
        y += ItemH(k);
    }
    return false;
}

void ScrollView::RevealMatch(const FindMatch& m) {
    const auto [top, bottom] = MatchSpan(m);
    if (SpanVisible(m.item, top, bottom)) return;
    top_ = m.item;
    topOff_ = ItemTopPad(m.item) + top;
    ScrollBy(-viewH_ / 3);   // keeps to the end of the document only now, or a match near it would be pushed out again
}

void ScrollView::EnsureHitBrushes(ID2D1DeviceContext* dc) {
    const Theme& th = host.GetTheme();
    if (!hitBrush_) dc->CreateSolidColorBrush(th.findHit, &hitBrush_);
    if (!curHitBrush_) dc->CreateSolidColorBrush(th.findCurrent, &curHitBrush_);
    if (!curInk_) dc->CreateSolidColorBrush(ui::OnFindCurrent(th), &curInk_);
}

void ScrollView::AddFindItem(Menu& m) {
    m.Add(kCmdFind, L"Find…", keys::First(L"doc.find").c_str());
}

void ScrollView::AddFontMenu(Menu& m) {
    Menu& f = m.Sub(L"Font size");
    f.Add(kCmdFontLarger, L"Larger", keys::First(L"zoom_in").c_str());
    f.Add(kCmdFontSmaller, L"Smaller", keys::First(L"zoom_out").c_str());
    f.Add(kCmdFontReset, L"Reset", keys::First(L"zoom_fit").c_str());
}


void ScrollView::OnMenu(UINT id) {
    switch (id) {
    case kCmdCopySource: CopySource(); break;
    case kCmdSwitchView: SwitchView(); return;
    case kCmdFind: OpenFind(); break;
    case kCmdFontLarger: Zoom(+1); break;
    case kCmdFontSmaller: Zoom(-1); break;
    case kCmdFontReset: Zoom(0); break;
    }
    host.Invalidate();
}

} // namespace docs
} // namespace glimpse
