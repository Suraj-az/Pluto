// Pluto - moving from file to file without a blink: the picture on screen stays until the next one can be drawn, window and picture
// change together, and a window that takes over from another one appears finished, in its place.
#include "host.h"
#include "ready.h"
#include "registry.h"
#include "util.h"
#include "thumbs.h"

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

void PreviewHost::ReadAhead() {
    if (!visible_ || readOnlyPreview || gridMode_ || !grid_.empty() || !subStack_.empty() || live_.reloading || items_.size() < 2 || !CurrentReady()) return;
    // Following File Explorer there is only the file before to tell the direction.
    for (int d : {1, -1})
        if (const int i = index_ + d; !cameFrom_.empty() && i >= 0 && i < int(items_.size()) && !_wcsicmp(items_[i].c_str(), cameFrom_.c_str())) dir_ = -d;
    int next = index_ + dir_;
    if (next < 0 || next >= int(items_.size())) next = index_ - dir_;
    const std::wstring path = items_[next];
    if (aheadStop_ && aheadPath_ == path && !*aheadStop_) return;
    if (aheadStop_) *aheadStop_ = true;
    aheadPath_ = path;
    aheadStop_ = std::make_shared<std::atomic<bool>>(false);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
    const SIZE box{mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top};
    if (!ahead_.Started()) ahead_.Start(1, false, L"pluto-ahead");
    ahead_.Push([this, path, box, stop = aheadStop_, gen = selectionGen_.load()] {
        // Only what costs nothing to look at: not from a slow or sleeping drive, on battery, or when memory is short. A marked file isn't opened here at all.
        if (gen != selectionGen_ || *stop || path.size() < 4 || path[1] != L':' || GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED ||
            !MemoryNow().roomy || OnConstrainedPower() || thumbs::CpuBusy() || (needsIsolation && needsIsolation(path))) return;
        if (gen != selectionGen_ || *stop) return;
        FileInfo f;
        if (!MakeFileInfo(path, f) || f.isDir || OnlineOnly(f) || (f.attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return;
        if (gen != selectionGen_ || *stop) return;
        const auto c = FindPreviewers(f, false);
        if (!c.empty() && c.front()->ahead) c.front()->ahead(&f, WIC(), box, [stop] { return stop->load(); });
    }, true);
}

void PreviewHost::ForgetAhead() {
    if (aheadStop_) *aheadStop_ = true;
    aheadStop_.reset();
    aheadPath_.clear();
    cameFrom_.clear();
    dir_ = 1;
    for (auto& d : AllPreviewers()) if (d.ahead) d.ahead(nullptr, nullptr, {}, {});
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
    requestedPlace_ = -1;
    if (place_ == index && places_ == count) return;
    place_ = index;
    places_ = count;
    InvalidateRect(title_, nullptr, FALSE);
}

} // namespace glimpse
