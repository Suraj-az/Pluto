// Pluto - the open preview follows its file: when a program saves it again, the new content appears and the view stays where it was.
//
// The file is asked for its size and time once in a while, on a worker and only while the preview is on screen. A folder watch would be
// told sooner, but it keeps the folder open, and then the folder can't be renamed and a USB drive can't be ejected.
#include "host.h"
#include "config.h"
#include "registry.h"
#include "ui/flyout.h"
#include "util.h"

namespace glimpse {

constexpr UINT kLiveMs = 700, kLiveRemoteMs = 3000;
constexpr int kLiveRetries = 5;
constexpr uint64_t kLiveLog = 8u << 20;   // a text file that never stops growing is read again up to this size

// Called when a preview is ready. What was read is what file_ says, also when the file changed while it was being read.
void PreviewHost::WatchFile() {
    KillTimer(hwnd_, kTimerLive);
    live_.asking = false;
    live_.same = 0;
    live_.since = 0;
    live_.seen = {file_.size, file_.modified};
    // Windows' own preview handlers may hold their file open and flash when they start.
    if (readOnlyPreview || gridMode_ || file_.isDir || !file_.attrs || OnlineOnly(file_) || curName_ == L"files.handler" || file_.ext == L"gseq" ||
        !CfgBool(L"live_refresh", true) || (testMode_ && !_wgetenv(L"PLUTO_TEST_LIVE"))) return;
    const bool remote = file_.path.rfind(L"\\\\", 0) == 0 || GetDriveTypeW(file_.path.substr(0, 3).c_str()) == DRIVE_REMOTE;
    SetTimer(hwnd_, kTimerLive, remote ? kLiveRemoteMs : kLiveMs, nullptr);
}

void PreviewHost::LiveTick() {
    if (!IsVisible() || selectionPending_ || live_.asking || gridMode_) return;
    if (live_.retryAt) {   // the new content couldn't be read yet
        if (NowMs() >= live_.retryAt) { live_.retryAt = 0; Reload(); }
        return;
    }
    live_.asking = true;
    metadata_.Push([this, gen = selectionGen_.load(), path = file_.path] {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        const bool there = gen == selectionGen_ && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        Post([this, gen, there, now = FileStamp{uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow, a.ftLastWriteTime}] {
            if (gen != selectionGen_) return;
            live_.asking = false;
            if (there) LiveSeen(now);   // gone: a program is replacing it, or it was deleted. What is shown stays
        });
    });
}

void PreviewHost::LiveSeen(const FileStamp& now) {
    if (now == FileStamp{file_.size, file_.modified}) { live_.same = 0; live_.since = 0; live_.seen = now; return; }
    if (now.size > file_.size && cur_ && cur_->IsReady() && !live_.reloading) {
        if (GetCapture() || ui::Flyout::IsOpen()) return;
        if (cur_->Grew(now.size)) {
            file_.size = now.size;
            file_.modified = now.time;
            live_.seen = now;
            live_.since = 0;
            live_.same = 0;
            return;
        }
    }
    if (!live_.since) live_.since = NowMs();
    live_.same = now == live_.seen ? live_.same + 1 : 0;
    live_.seen = now;
    // Finished when it stands still for a moment (an empty file: longer, it is usually about to be filled).
    bool go = live_.same >= (now.size ? 1 : 4);
    if (!go && curName_.rfind(L"docs.", 0) == 0 && curName_ != L"docs.pdf") go = NowMs() - live_.since > 3000 && now.size < kLiveLog;
    // Not in the middle of a drag or with a menu open: the next look will do.
    if (go && !GetCapture() && !ui::Flyout::IsOpen()) Reload();
}

// Opens the same file again. The picture on screen stays until the new one can be drawn, and the window keeps its size.
void PreviewHost::Reload() {
    if (!live_.reloading) {
        live_.viewer = curName_;
        live_.view.clear();
        live_.tries = 0;
        if (cur_ && cur_->IsReady()) {
            try { live_.view = cur_->SaveView(); } catch (...) {}
            if (cur_->DrawsWithD2D()) {
                live_.keep = true;
                PaintCanvas();
                live_.keep = false;
            }
        }
    }
    live_.reloading = live_.mine = true;
    OpenCurrent(false);
    live_.mine = false;
}

// true: nothing more to try now, the old picture stays and the file is read again in a moment.
bool PreviewHost::RetryReload() {
    if (!live_.reloading || live_.tries >= kLiveRetries || live_.viewer.find(L".info") != std::wstring::npos) return false;
    ++live_.tries;
    Log(L"live: %s can't read the changed file yet (try %d)", live_.viewer.c_str(), live_.tries);
    live_.retryAt = NowMs() + 1200;
    SetTimer(hwnd_, kTimerLive, 300, nullptr);
    return true;
}

void PreviewHost::ReloadDone() {
    if (live_.reloading) {
        if (cur_ && curName_ == live_.viewer && !live_.view.empty()) { try { cur_->RestoreView(live_.view); } catch (...) {} }
        Log(L"live: the changed file is shown (%s)", curName_.c_str());
        if (scriptOut) scriptOut(L"live: reloaded with " + curName_);
    }
    ForgetReload();
    WatchFile();
}

void PreviewHost::ForgetReload() {
    KillTimer(hwnd_, kTimerLive);
    live_.reloading = live_.asking = false;
    live_.retryAt = 0;
    live_.tries = 0;
    live_.view.clear();
    live_.old.Reset();
}

} // namespace glimpse
