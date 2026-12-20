#pragma once
#include <windows.h>
#include <cstring>
#include <vector>

namespace glimpse::shell::detail {

struct Saved { UINT fmt; std::vector<unsigned char> data; };
inline constexpr size_t kMaxSavedClipboard = 256u << 20;

struct ClipboardCapture {
    HWND foreground;
    DWORD manager, sequence;

    bool Matches(HWND currentWindow, DWORD currentWriter, DWORD currentSequence) const {
        return foreground && manager && sequence && foreground == currentWindow &&
               manager == currentWriter && sequence == currentSequence;
    }
    bool StillCurrent() const {
        DWORD writer = 0;
        GetWindowThreadProcessId(GetClipboardOwner(), &writer);
        return Matches(GetForegroundWindow(), writer, GetClipboardSequenceNumber());
    }
};

class ClipboardLock {
public:
    explicit ClipboardLock(HWND owner) {
        for (int i = 0; i < 25; ++i) {
            if (OpenClipboard(owner)) { open_ = true; break; }
            Sleep(8);
        }
    }
    explicit operator bool() const { return open_; }
    ~ClipboardLock() { if (open_) CloseClipboard(); }
    ClipboardLock(const ClipboardLock&) = delete;
    ClipboardLock& operator=(const ClipboardLock&) = delete;
private:
    bool open_ = false;
};

inline bool IsGdiFormat(UINT f) {
    return f == CF_BITMAP || f == CF_DSPBITMAP || f == CF_ENHMETAFILE || f == CF_DSPENHMETAFILE || f == CF_METAFILEPICT ||
           f == CF_DSPMETAFILEPICT || f == CF_PALETTE || f == CF_OWNERDISPLAY;
}

// Decline handle-based formats that cannot be safely reconstructed from bytes.
inline bool SaveClipboard(HWND owner, std::vector<Saved>& out, DWORD& sequence) {
    ClipboardLock lock(owner);
    if (!lock) return false;
    size_t total = 0;
    bool ok = true;
    UINT f = 0;
    for (;;) {
        SetLastError(ERROR_SUCCESS);
        f = EnumClipboardFormats(f);
        if (!f) { ok = GetLastError() == ERROR_SUCCESS; break; }
        if (IsGdiFormat(f) || (f >= CF_PRIVATEFIRST && f <= CF_GDIOBJLAST)) { ok = false; break; }
        HANDLE h = GetClipboardData(f);
        if (!h) { ok = false; break; }
        SIZE_T n = GlobalSize(h);
        if (!n) { ok = false; break; }
        if (n > kMaxSavedClipboard - total) { ok = false; break; }
        total += n;
        out.push_back({f, std::vector<unsigned char>(n)});
        const void* p = GlobalLock(h);
        if (!p) { ok = false; break; }
        memcpy(out.back().data.data(), p, n);
        GlobalUnlock(h);
    }
    sequence = GetClipboardSequenceNumber();
    return ok;
}

inline void RestoreLockedClipboard(const std::vector<Saved>& saved) {
    // Allocate every movable handle before replacing the clipboard.
    std::vector<HGLOBAL> copies(saved.size(), nullptr);
    for (size_t i = 0; i < saved.size(); ++i) {
        auto g = copies[i] = GlobalAlloc(GMEM_MOVEABLE, saved[i].data.size());
        void* dst = g ? GlobalLock(g) : nullptr;
        if (!dst) {
            for (auto copy : copies) if (copy) GlobalFree(copy);
            return;
        }
        memcpy(dst, saved[i].data.data(), saved[i].data.size());
        GlobalUnlock(g);
    }
    const bool emptied = EmptyClipboard() != FALSE;
    for (size_t i = 0; i < copies.size(); ++i) {
        if (!emptied || !SetClipboardData(saved[i].fmt, copies[i])) GlobalFree(copies[i]);
    }
    if (!emptied) return;
    // The restored content is not new: keep it out of clipboard history / cloud clipboard.
    static UINT exclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (exclude) {
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, 1)) { if (!SetClipboardData(exclude, g)) GlobalFree(g); }
    }
}

} // namespace glimpse::shell::detail
