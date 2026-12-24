// Pluto - moving from file to file without a blink: the picture on screen stays until the next one can be drawn, window and picture
// change together, and a window that takes over from another one appears finished, in its place.
#include "host.h"
#include "registry.h"
#include "util.h"

namespace glimpse {

bool PreviewHost::PictureNext() const {
    return candIdx_ < cands_.size() && cands_[candIdx_]->category && !wcscmp(cands_[candIdx_]->category, L"Images");
}

// Before the file on screen is closed. What a player or a Windows handler shows in its own window can't be kept.
void PreviewHost::HoldPicture() {
    const bool drawn = cur_ && cur_->IsReady() && cur_->DrawsWithD2D() && drawnMs_ >= 0;
    if (!visible_ || gridMode_ || live_.reloading || IsIconic(hwnd_) || (!drawn && !hold_.on)) { hold_ = {}; return; }
    if (!hold_.on) hold_.since = NowMs();
    hold_.on = true;
    hold_.fit = false;
    SetTimer(hwnd_, kTimerHold, 80, nullptr);   // a slower file: its name is shown before its picture
}

void PreviewHost::ReleasePicture(bool now) {
    if (!hold_.on) return;
    const bool fit = hold_.fit;
    hold_ = {};
    KillTimer(hwnd_, kTimerHold);
    if (fit && visible_ && !fullscreen_ && !userSized_ && !IsZoomed(hwnd_)) {
        const RECT r = FitRect();
        SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(title_, nullptr, FALSE);
    InvalidateRect(canvas_, nullptr, FALSE);
    if (now) {
        UpdateWindow(canvas_);
        UpdateWindow(title_);
    }
}

PreviewHost::Stance PreviewHost::CurrentStance() const {
    Stance s;
    if (!visible_ || IsIconic(hwnd_)) return s;
    s.on = true;
    s.full = fullscreen_;
    s.zoomed = IsZoomed(hwnd_) != FALSE;
    s.sized = userSized_;
    s.window = hwnd_;
    GetWindowRect(hwnd_, &s.rect);
    return s;
}

void PreviewHost::TakeOverFrom(const Stance& s) {
    if (visible_) return;
    from_ = s;
    if (s.rect.right <= s.rect.left || s.rect.bottom <= s.rect.top) from_ = {};
}

void PreviewHost::ShowRefused(PreviewIssue why) {
    if (items_.empty()) return;
    refused_ = why;
    Show(std::vector(items_), index_, explorer_, activateOnShow_);
    refused_ = PreviewIssue::None;
}

void PreviewHost::LeaveOnScreen() {
    if (!visible_) return;
    HoldPicture();
    CloseCurrent();
}

void PreviewHost::SetPosition(int index, int count) {
    if (place_ == index && places_ == count) return;
    place_ = index;
    places_ = count;
    InvalidateRect(title_, nullptr, FALSE);
}

} // namespace glimpse
