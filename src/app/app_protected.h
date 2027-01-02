// Read-only preview in a sandbox. The files and the lifetime are chosen by the broker.
// No paths, window handles or command lines are accepted from the renderer.
#pragma once
#include <windows.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace glimpse::app::protected_view {
constexpr UINT kFinished = WM_APP + 238;
constexpr UINT kOpened = WM_APP + 240;
constexpr UINT kMove = WM_APP + 241;    // wParam = the request generation, lParam = how many files on
constexpr UINT kFollow = WM_APP + 243;   // current request only, never a key or a path
constexpr UINT kShown = WM_APP + 242;   // the file is on screen
// Only the supervisor consumes these exit values. They never authorize a
// write or a process launch. The original path stays in the supervisor.
constexpr DWORD kEdit = 0x504c0103, kSequence = 0x504c0104, 
                kOpen = 0x504c0105, kOpenWith = 0x504c0106, kReveal = 0x504c0107;
struct Request {
    std::atomic<bool> cancelled{};
    bool verifiedEdit{};  // Written by the supervisor before publishing result.
    DWORD generation{};
    HWND receiver{};
    bool passive{}, test{}, sequence{};
    std::atomic<DWORD> result{STILL_ACTIVE};
    std::wstring path;
    int index{}, count{};         // "3 of 12"
    double asked{};               // when
    bool lab{};                   // tools/test-navigation.py: no real keyboard
    bool over{}, full{}, zoomed{}, sized{};   // where the preview is on screen already
    RECT rect{};
};
using Active = std::shared_ptr<Request>;

// One viewer process that is handed file after file while the user browses. Serve() runs on the background
// thread until the session ends; everything else is called by the coordinator's window thread.
class Session {
public:
    explicit Session(DWORD number) : id(number), wake(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    Session(const Session&) = delete;
    ~Session() { CloseHandle(wake); }
    bool Offer(const Active& r) {   // false: this session has ended, start another
        std::lock_guard lock(mx_);
        if (ended_ || closed_) return false;
        next_ = r;
        rest_ = false;
        SetEvent(wake);
        return true;
    }
    void Rest() { std::lock_guard lock(mx_); next_.reset(); rest_ = true; SetEvent(wake); }   // an ordinary file is shown for now
    void Close() { std::lock_guard lock(mx_); closed_ = true; SetEvent(wake); }
    void Place(int index, int count) { std::lock_guard lock(mx_); index_ = index; count_ = count; placed_ = true; SetEvent(wake); }
    void SyncFollow() { followChanged_ = true; SetEvent(wake); }
    void Serve();
    // Only the serial supervisor queue prepares or consumes the single unused identity.
    static void PrepareNext();
    static void ReleaseNext();   // also safe after the queue joins at shutdown
    const DWORD id;
    std::atomic<bool> sized{};    // the viewer's window has a size the user chose
private:
    struct Work;
    std::atomic<bool> followChanged_{};
    bool Closed() { std::lock_guard lock(mx_); return closed_; }
    bool End(bool anyway) { std::lock_guard lock(mx_); if (next_ && !anyway) return false; return ended_ = true; }
    bool Take(bool file, Active& r, bool& rest, int& index, int& count) {
        std::lock_guard lock(mx_);
        if (file) r = std::move(next_), next_.reset();
        rest = rest_;
        if (!placed_) return false;
        placed_ = false;
        index = index_;
        count = count_;
        return true;
    }
    std::mutex mx_;
    HANDLE wake;
    Active next_;
    int index_ = 0, count_ = 0;
    bool rest_ = false, closed_ = false, ended_ = false, placed_ = false;
};

// Blocking. Run only on a background thread or in the standalone test.
bool Required(const std::wstring& path);
DWORD Run(const Active& request);   // one file (tests)
int Child(HINSTANCE instance, const std::wstring& input, bool passive, bool test);
}
