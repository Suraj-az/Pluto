// Windows file transfers. The input window owns the gesture; virtual content is served by a worker STA.
#include "file_drag.h"
#include "util.h"
#include <algorithm>
#include <commctrl.h>
#include <windowsx.h>
#include <atomic>
#include <shlobj.h>
#include <shlwapi.h>
#include <objidl.h>
#include <set>
#include "files/fil_extract.h"

namespace glimpse::filedrag {
struct Gesture {
    HWND source = nullptr;
    POINT down{};
    std::function<void(Ticket)> start;
    bool crossed = false, running = false, cancelled = false;
    UINT_PTR timer = 0;
};

namespace {
std::wstring BaseName(const std::wstring& p) { return p.substr(p.find_last_of(L"\\\\/") + 1); }

CLIPFORMAT g_cfDesc, g_cfContents, g_cfEffect;
void InitFormats() {
    static const bool ready = [] {
        g_cfDesc = (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
        g_cfContents = (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_FILECONTENTS);
        g_cfEffect = (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
        return true;
    }();
    (void)ready;
}

std::wstring TestDir() {
    wchar_t b[MAX_PATH + 1] = {};
    GetEnvironmentVariableW(L"PLUTO_TEST_DRAG_DIR", b, MAX_PATH);
    return b;
}

std::wstring DragBase() {
    wchar_t tmp[MAX_PATH + 1] = {};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (!n || n >= MAX_PATH) return {};
    std::wstring base = std::wstring(tmp) + L"Pluto";
    CreateDirectoryW(base.c_str(), nullptr);
    return base + L"\\drag";
}

std::wstring NewDragDir() {
    std::wstring base = DragBase();
    if (base.empty()) return {};
    CreateDirectoryW(base.c_str(), nullptr);
    extract::DirectoryChain parents;
    if (!parents.Open(base)) return {};
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned r = unsigned(q.QuadPart) * 2654435761u ^ (GetCurrentThreadId() << 12) ^ (i * 7919u);
        std::wstring d = base + Format(L"\\%08x", r);
        if (CreateDirectoryW(d.c_str(), nullptr)) return d;
    }
    return {};
}

std::wstring Backslashes(std::wstring s) {
    for (auto& c : s) if (c == L'/') c = L'\\';
    while (s.rfind(L".\\", 0) == 0) s.erase(0, 2);
    return s;
}

// Creates every missing folder of a file path.
void MakeParents(const std::wstring& file) {
    for (size_t p = file.find(L'\\', 3); p != std::wstring::npos; p = file.find(L'\\', p + 1))
        CreateDirectoryW(file.substr(0, p).c_str(), nullptr);
}

HGLOBAL MakeHDrop(const std::vector<std::wstring>& paths) {
    size_t chars = 1;
    for (auto& p : paths) chars += p.size() + 1;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    if (!g) return nullptr;
    auto* df = static_cast<DROPFILES*>(GlobalLock(g));
    if (!df) { GlobalFree(g); return nullptr; }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    auto* w = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
    for (auto& p : paths) { memcpy(w, p.c_str(), (p.size() + 1) * sizeof(wchar_t)); w += p.size() + 1; }
    GlobalUnlock(g);
    return g;
}

class DragData final : public IDataObject {
public:
    // folder mode (entries empty): real paths
    std::vector<std::wstring> paths;
    // virtual mode
    std::vector<DragEntry> entries;
    bool descriptors = true;
    bool discard = false;
    DragExtract extract;
    std::function<void(const std::wstring&)> onError;

    bool Virtual() const { return !entries.empty(); }

    bool Validate() {
        if (entries.empty() || entries.size() > extract::kEntryLimit) return false;
        std::set<std::wstring> names;
        std::vector<std::wstring> parts;
        uint64_t remaining = extract::kTotalBytes;
        for (const auto& entry : entries) {
            if (!extract::SplitName(entry.rel, entry.dir, parts) ||
                !names.insert(ToLower(Backslashes(entry.rel))).second || entry.size > remaining) return false;
            remaining -= entry.size;
            if (entry.rel.size() >= MAX_PATH) descriptors = false;
        }
        return true;
    }

    void MarkClipboard(DWORD sequence) {
        // A pasted file must outlive the preview, even after an idle worker exits.
        HANDLE marker = CreateFileW((root_ + L"\\.clipboard").c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
        if (marker == INVALID_HANDLE_VALUE) return;
        DWORD written;
        WriteFile(marker, &sequence, sizeof sequence, &written, nullptr);
        CloseHandle(marker);
    }

    // ---- IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDataObject) { *ppv = static_cast<IDataObject*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (!r) delete this; return r; }

    // ---- IDataObject
    STDMETHODIMP GetData(FORMATETC* fe, STGMEDIUM* sm) override {
        InitFormats();
        *sm = {};
        if (fe->cfFormat == CF_HDROP && (fe->tymed & TYMED_HGLOBAL)) {
            std::vector<std::wstring> list = paths;
            if (Virtual() && !ExtractAll(list)) return E_FAIL;
            HGLOBAL g = MakeHDrop(list);
            if (!g) return E_OUTOFMEMORY;
            sm->tymed = TYMED_HGLOBAL; sm->hGlobal = g;
            return S_OK;
        }
        if (Virtual() && descriptors && fe->cfFormat == g_cfDesc && (fe->tymed & TYMED_HGLOBAL)) {
            size_t n = entries.size();
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(UINT) + n * sizeof(FILEDESCRIPTORW));
            if (!g) return E_OUTOFMEMORY;
            auto* gd = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(g));
            if (!gd) { GlobalFree(g); return E_OUTOFMEMORY; }
            gd->cItems = (UINT)n;
            for (size_t i = 0; i < n; ++i) {
                FILEDESCRIPTORW& d = gd->fgd[i];
                std::wstring rel = Backslashes(entries[i].rel);
                wcsncpy_s(d.cFileName, rel.c_str(), _TRUNCATE);
                d.dwFlags = FD_ATTRIBUTES | FD_PROGRESSUI;
                d.dwFileAttributes = entries[i].dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                if (!entries[i].dir) {
                    d.dwFlags |= FD_FILESIZE;
                    d.nFileSizeHigh = DWORD(entries[i].size >> 32);
                    d.nFileSizeLow = DWORD(entries[i].size & 0xFFFFFFFF);
                }
            }
            GlobalUnlock(g);
            sm->tymed = TYMED_HGLOBAL; sm->hGlobal = g;
            return S_OK;
        }
        if (Virtual() && descriptors && fe->cfFormat == g_cfContents && (fe->tymed & TYMED_ISTREAM)) {
            if (fe->lindex < 0 || size_t(fe->lindex) >= entries.size() || entries[size_t(fe->lindex)].dir) return DV_E_LINDEX;
            std::wstring file;
            if (!ExtractOne(size_t(fe->lindex), file)) return E_FAIL;
            IStream* st = nullptr;
            if (FAILED(SHCreateStreamOnFileEx(file.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &st))) return E_FAIL;
            sm->tymed = TYMED_ISTREAM; sm->pstm = st;
            return S_OK;
        }
        if (fe->cfFormat == g_cfEffect && (fe->tymed & TYMED_HGLOBAL)) {
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!g) return E_OUTOFMEMORY;
            auto* value = static_cast<DWORD*>(GlobalLock(g));
            if (!value) { GlobalFree(g); return E_OUTOFMEMORY; }
            *value = DROPEFFECT_COPY;   // copy is the default: nothing is moved by accident
            GlobalUnlock(g);
            sm->tymed = TYMED_HGLOBAL; sm->hGlobal = g;
            return S_OK;
        }
        for (auto& x : extras_)   // drag image helper data
            if (x.fe.cfFormat == fe->cfFormat && (x.fe.tymed & fe->tymed)) {
                sm->tymed = x.sm.tymed;
                return CopyStg(x.sm, sm) ? S_OK : E_OUTOFMEMORY;
            }
        return DV_E_FORMATETC;
    }
    STDMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    STDMETHODIMP QueryGetData(FORMATETC* fe) override {
        InitFormats();
        if (fe->cfFormat == CF_HDROP) return (fe->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        if (Virtual() && descriptors && fe->cfFormat == g_cfDesc) return (fe->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        if (Virtual() && descriptors && fe->cfFormat == g_cfContents) return (fe->tymed & TYMED_ISTREAM) ? S_OK : DV_E_TYMED;
        if (fe->cfFormat == g_cfEffect) return (fe->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        for (auto& x : extras_) if (x.fe.cfFormat == fe->cfFormat && (x.fe.tymed & fe->tymed)) return S_OK;
        return DV_E_FORMATETC;
    }
    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override { out->ptd = nullptr; return DATA_S_SAMEFORMATETC; }
    STDMETHODIMP SetData(FORMATETC* fe, STGMEDIUM* sm, BOOL release) override {
        Extra x;
        x.fe = *fe;
        x.fe.ptd = nullptr;
        if (release) x.sm = *sm;
        else if (!CopyStg(*sm, &x.sm)) return E_OUTOFMEMORY;
        for (auto& e : extras_)
            if (e.fe.cfFormat == fe->cfFormat) { ReleaseStgMedium(&e.sm); e = x; return S_OK; }
        extras_.push_back(x);
        return S_OK;
    }
    STDMETHODIMP EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
        InitFormats();
        if (dir != DATADIR_GET) return E_NOTIMPL;
        std::vector<FORMATETC> f;
        auto add = [&](CLIPFORMAT cf, DWORD tymed) { f.push_back({cf, nullptr, DVASPECT_CONTENT, -1, tymed}); };
        if (Virtual() && descriptors) {
            add(g_cfDesc, TYMED_HGLOBAL);
            for (size_t i = 0; i < entries.size(); ++i)
                if (!entries[i].dir) f.push_back({g_cfContents, nullptr, DVASPECT_CONTENT, LONG(i), TYMED_ISTREAM});
        }
        add(CF_HDROP, TYMED_HGLOBAL);   // last: a target that understands virtual files prefers those
        add(g_cfEffect, TYMED_HGLOBAL);
        for (auto& x : extras_) f.push_back(x.fe);
        return SHCreateStdEnumFmtEtc((UINT)f.size(), f.data(), out);
    }
    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    ~DragData() {
        for (auto& x : extras_) ReleaseStgMedium(&x.sm);
        ReleaseWorkspace(root_, lease_);
        if (discard && !root_.empty()) extract::RemoveStage(root_);
    }

    // Test hook: what a target would see. Returns the summary line.
    std::wstring SelfTest(const std::wstring& outDir, IDataObject* target) {
        InitFormats();
        std::wstring s = L"drag test:";
        CreateDirectoryW(outDir.c_str(), nullptr);
        IEnumFORMATETC* en = nullptr;
        std::wstring names;
        if (SUCCEEDED(target->EnumFormatEtc(DATADIR_GET, &en))) {
            FORMATETC fe;
            int contents = 0;
            while (en->Next(1, &fe, nullptr) == S_OK) {
                if (fe.cfFormat == g_cfContents) { ++contents; continue; }
                names += (names.empty() ? L"" : L", ") + (fe.cfFormat == CF_HDROP ? std::wstring(L"CF_HDROP") : fe.cfFormat == g_cfDesc ? std::wstring(L"FileGroupDescriptorW")
                         : fe.cfFormat == g_cfEffect ? std::wstring(L"PreferredDropEffect") : Format(L"format %u", fe.cfFormat));
            }
            if (contents) names += Format(L", FileContents x%d", contents);
            en->Release();
        }
        s += L" formats [" + names + L"]";
        int files = 0, dirs = 0;
        uint64_t bytes = 0;
        std::wstring fail;
        if (Virtual()) {
            for (size_t i = 0; i < entries.size(); ++i) {
                std::wstring dest = outDir + L"\\" + Backslashes(entries[i].rel);
                if (entries[i].dir) { MakeParents(dest + L"\\x"); ++dirs; continue; }
                FORMATETC fe{g_cfContents, nullptr, DVASPECT_CONTENT, LONG(i), TYMED_ISTREAM};
                STGMEDIUM sm{};
                if (FAILED(target->GetData(&fe, &sm))) { fail += L" FAILED " + entries[i].rel; continue; }
                MakeParents(dest);
                HANDLE h = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                char buf[65536];
                ULONG got = 0;
                while (h != INVALID_HANDLE_VALUE && SUCCEEDED(sm.pstm->Read(buf, sizeof buf, &got)) && got) {
                    DWORD w; WriteFile(h, buf, got, &w, nullptr); bytes += got;
                }
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                ReleaseStgMedium(&sm);
                ++files;
            }
            s += Format(L" virtual files %d, folders %d, %llu bytes written", files, dirs, (unsigned long long)bytes);
        }
        FORMATETC hf{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM hm{};
        if (SUCCEEDED(target->GetData(&hf, &hm))) {
            auto transferred = ReadPaths(static_cast<HDROP>(hm.hGlobal));
            std::wstring list;
            for (auto& p : transferred) list += p + L"; ";
            ReleaseStgMedium(&hm);
            s += Format(L" hdrop %zu path(s)", transferred.size());
            Log(L"drag test hdrop: %s", list.c_str());
        } else s += L" hdrop FAILED";
        return s + fail;
    }

private:
    struct Extra { FORMATETC fe{}; STGMEDIUM sm{}; };
    std::vector<Extra> extras_;
    std::atomic<ULONG> ref_{1};
    std::wstring root_;
    HANDLE lease_ = INVALID_HANDLE_VALUE;
    std::vector<std::wstring> done_;   // extracted file per entry ("" = not yet)

    static bool CopyStg(const STGMEDIUM& src, STGMEDIUM* dst) {
        *dst = src;
        if (src.pUnkForRelease) { src.pUnkForRelease->AddRef(); return true; }
        if (src.tymed == TYMED_HGLOBAL) {
            SIZE_T n = GlobalSize(src.hGlobal);
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
            if (!g) return false;
            void* to = GlobalLock(g);
            void* from = GlobalLock(src.hGlobal);
            if (!to || !from) {
                if (to) GlobalUnlock(g);
                if (from) GlobalUnlock(src.hGlobal);
                GlobalFree(g);
                return false;
            }
            memcpy(to, from, n);
            GlobalUnlock(g); GlobalUnlock(src.hGlobal);
            dst->hGlobal = g;
            dst->pUnkForRelease = nullptr;
            return true;
        }
        if (src.tymed == TYMED_ISTREAM) { dst->pstm->AddRef(); return true; }
        return false;
    }
    bool Root() {
        if (root_.empty()) { SweepDragTemp(); root_ = NewWorkspace(lease_); }
        if (root_.empty()) { Fail(L"cannot create a temp folder"); return false; }
        return true;
    }
    void Fail(const std::wstring& m) { if (onError) onError(m); }
    // Pin the workspace and each parent before creating the next path component.
    bool PrepareDirectory(std::wstring_view relative, extract::DirectoryChain& parents) {
        if (!parents.Open(root_)) return false;
        auto path = root_;
        while (!relative.empty()) {
            auto slash = relative.find(L'\\');
            auto part = relative.substr(0, slash);
            if (!extract::SafeComponent(part)) return false;
            path = extract::Join(path, part);
            if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
            if (!parents.Pin(path)) return false;
            if (slash == std::wstring_view::npos) break;
            relative.remove_prefix(slash + 1);
        }
        return true;
    }
    bool ExtractOne(size_t i, std::wstring& file) {
        if (done_.size() != entries.size()) done_.assign(entries.size(), L"");
        if (!done_[i].empty()) { file = done_[i]; return true; }
        if (!Root()) return false;
        const auto rel = L"h\\" + Backslashes(entries[i].rel);
        const auto dest = extract::Join(root_, rel);
        extract::DirectoryChain parents;
        if (!PrepareDirectory(rel.substr(0, rel.rfind(L'\\')), parents)) { Fail(L"Cannot create the drag folder"); return false; }
        std::wstring err;
        if (!extract || !extract(entries[i], dest, err)) {
            Fail(L"Couldn't extract " + BaseName(entries[i].rel) + L": " + (err.empty() ? std::wstring(L"unknown error") : err));
            return false;
        }
        done_[i] = file = dest;
        return true;
    }
    // CF_HDROP of a virtual set: everything below <root>\h, top-level items listed.
    bool ExtractAll(std::vector<std::wstring>& list) {
        if (!Root()) return false;
        std::wstring base = root_ + L"\\h";
        list.clear();
        std::set<std::wstring> seen;
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            auto rel = Backslashes(e.rel);
            auto top = base + L"\\" + rel.substr(0, rel.find(L'\\'));
            if (seen.insert(ToLower(top)).second) list.push_back(top);
            if (e.dir) {
                extract::DirectoryChain parents;
                if (!PrepareDirectory(L"h\\" + rel, parents)) return false;
            } else {
                std::wstring file;
                if (!ExtractOne(i, file)) return false;
            }
        }
        return true;
    }
};

class Source final : public IDropSource {
    Ticket ticket_;
public:
    explicit Source(Ticket t) : ticket_(std::move(t)) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDropSource) { *ppv = static_cast<IDropSource*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    STDMETHODIMP QueryContinueDrag(BOOL esc, DWORD keys) override {
        if (esc || ticket_->cancelled || !IsWindowVisible(ticket_->source) ||
            IsIconic(GetAncestor(ticket_->source, GA_ROOT))) return DRAGDROP_S_CANCEL;
        if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    STDMETHODIMP GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
private:
    std::atomic<ULONG> ref_{1};
};

// Small dark pill with the label: the drag image (GDI, opaque; no per-pixel work beyond setting alpha).
HBITMAP MakeDragImage(const std::wstring& label, SIZE& size) {
    UINT dpi = GetDpiForSystem();
    auto px = [&](int v) { return MulDiv(v, (int)dpi, 96); };
    HDC dc = CreateCompatibleDC(nullptr);
    LOGFONTW lf{};
    lf.lfHeight = -px(13);
    lf.lfWeight = FW_NORMAL;
    wcscpy_s(lf.lfFaceName, L"Segoe UI Variable Text");
    HFONT font = CreateFontIndirectW(&lf);
    HGDIOBJ old = SelectObject(dc, font);
    RECT tr{0, 0, px(260), 0};
    DrawTextW(dc, label.c_str(), -1, &tr, DT_CALCRECT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    int w = (tr.right - tr.left) + px(24), h = px(32);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    uint32_t* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    if (bmp) {
        HGDIOBJ ob = SelectObject(dc, bmp);
        for (int i = 0; i < w * h; ++i) bits[i] = 0xFF2B2B2B;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT r{px(12), 0, w - px(12), h};
        DrawTextW(dc, label.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        GdiFlush();
        for (int i = 0; i < w * h; ++i) bits[i] |= 0xFF000000;   // GDI text leaves alpha 0
        SelectObject(dc, ob);
    }
    SelectObject(dc, old);
    DeleteObject(font);
    DeleteDC(dc);
    size = {w, h};
    return bmp;
}

thread_local bool inOleDrag = false;
std::atomic<void (*)()> g_beat{nullptr};

// Beats for as long as a transfer can reasonably take, then stops so the broker can end a transfer that is stuck for good.
class KeepAlive {
    PTP_TIMER timer_ = nullptr;
    std::atomic<int> left_{30 * 60 / 2};
    static void CALLBACK Beat(PTP_CALLBACK_INSTANCE, void* self, PTP_TIMER) {
        auto beat = g_beat.load();
        if (beat && static_cast<KeepAlive*>(self)->left_-- > 0) beat();
    }
public:
    KeepAlive() {
        if (!g_beat.load() || !(timer_ = CreateThreadpoolTimer(Beat, this, nullptr))) return;
        FILETIME now{};   // zero: the first beat at once
        SetThreadpoolTimer(timer_, &now, 2000, 200);
    }
    ~KeepAlive() {
        if (!timer_) return;
        SetThreadpoolTimer(timer_, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer_, TRUE);
        CloseThreadpoolTimer(timer_);
    }
};

bool PrimaryDown() {
    return GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) < 0;
}
bool OwnsPress(const Ticket& ticket) {
    HWND h = ticket->source;
    return !ticket->cancelled && IsWindowVisible(h) && GetCapture() == h &&
           GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId() && PrimaryDown();
}

void RunDrag(Ticket ticket, IDataObject* data, DWORD allowed, const std::wstring& label) {
    if (inOleDrag || !OwnsPress(ticket)) return;
    struct Guard {
        Guard() { inOleDrag = true; }
        ~Guard() { inOleDrag = false; }
    } guard;
    ComPtr<Source> drag;
    drag.Attach(new Source(ticket));
    SIZE sz{};
    HBITMAP bmp = MakeDragImage(label, sz);
    ComPtr<IDragSourceHelper> helper;
    if (bmp && SUCCEEDED(CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper)))) {
        SHDRAGIMAGE image{sz, {sz.cx / 2, sz.cy / 2}, bmp, CLR_NONE};
        if (SUCCEEDED(helper->InitializeFromBitmap(&image, data))) bmp = nullptr;
    }
    if (bmp) DeleteObject(bmp);
    DWORD effect = 0;
    if (!OwnsPress(ticket)) return;  // the shell helper can pump messages
    ticket->running = true;
    ReleaseCapture();   // OLE now tracks the button on this same UI thread
    if (ticket->cancelled || GetCapture() || !PrimaryDown()) return;
    Log(L"drag: entering OLE on source thread %lu", GetCurrentThreadId());
    KeepAlive alive;
    HRESULT hr = DoDragDrop(data, drag.Get(), allowed, &effect);
    Log(L"drag: completed hr=0x%08lx effect=%lu", (unsigned long)hr, effect);
}

constexpr UINT_PTR kSourceSubclass = 1;
LRESULT CALLBACK Track(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
bool Detach(const Ticket& t) {
    t->cancelled = true;
    DWORD_PTR ref = 0;
    if (GetWindowSubclass(t->source, Track, kSourceSubclass, &ref) && *reinterpret_cast<Ticket*>(ref) == t) {
        if (t->timer) KillTimer(t->source, t->timer);
        RemoveWindowSubclass(t->source, Track, kSourceSubclass);
        delete reinterpret_cast<Ticket*>(ref);
        return true;
    }
    return false;
}

void Finish(const Ticket& t) {
    // A late worker completion must never release a later press on the same HWND.
    if (Detach(t) && GetCapture() == t->source) ReleaseCapture();
}

LRESULT CALLBACK Track(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    Ticket t = *reinterpret_cast<Ticket*>(ref);   // OLE pumps messages, including destruction of this window
    if (m == WM_TIMER && t->timer && w == t->timer) {
        // A lost button-up must not leave a hidden or abandoned source holding the pointer.
        if (!t->running && (!PrimaryDown() || !IsWindowVisible(h))) {
            Finish(t);
        }
        return 0;
    }
    if (m == WM_NCDESTROY || m == WM_CANCELMODE || (m == WM_SHOWWINDOW && !w) ||
        (!t->running && (m == WM_CAPTURECHANGED || m == WM_LBUTTONUP || m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK))) {
        Detach(t);
    } else if (m == WM_MOUSEMOVE && !t->crossed && (w & MK_LBUTTON) && GetCapture() == h) {
        UINT dpi = GetDpiForWindow(h);
        if (abs(GET_X_LPARAM(l) - t->down.x) >= GetSystemMetricsForDpi(SM_CXDRAG, dpi) ||
            abs(GET_Y_LPARAM(l) - t->down.y) >= GetSystemMetricsForDpi(SM_CYDRAG, dpi)) {
            t->crossed = true;
            auto start = std::move(t->start);
            if (PrimaryDown() || !TestDir().empty()) start(t);
            return 0;
        }
    }
    return DefSubclassProc(h, m, w, l);
}

// The archive data object lives on the host's pumping STA worker. Shell format requests,
// including extraction, execute there even though the initiating UI thread owns DoDragDrop.
struct Registration {
    ComPtr<IGlobalInterfaceTable> table;
    DWORD cookie = 0;
    ~Registration() { if (cookie) table->RevokeInterfaceFromGlobal(cookie); }
};
std::wstring LabelFor(const std::vector<std::wstring>& names) {
    if (names.size() == 1) return names[0];
    return std::to_wstring(names.size()) + L" items";
}

bool StillOnClipboard(const std::wstring& dir) {
    HANDLE marker = CreateFileW((dir + L"\\.clipboard").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (marker == INVALID_HANDLE_VALUE) return false;
    DWORD sequence = 0, count = 0;
    bool current = ReadFile(marker, &sequence, sizeof sequence, &count, nullptr) &&
                   count == sizeof sequence && sequence == GetClipboardSequenceNumber();
    CloseHandle(marker);
    return current;
}

} // namespace

void SetKeepAlive(void (*beat)()) { g_beat = beat; }

void SweepDragTemp() {
    std::wstring base = DragBase();
    extract::DirectoryChain safe;
    if (base.empty() || !safe.Open(base)) return;
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    uint64_t now = (uint64_t(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            wcslen(fd.cFileName) != 8 || wcsspn(fd.cFileName, L"0123456789abcdef") != 8) continue;
        uint64_t t = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (now > t && now - t > 36000000000ull) {
            const auto dir = base + L"\\" + fd.cFileName;
            if (GetFileAttributesW((dir + L"\\.active").c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetLastError() == ERROR_FILE_NOT_FOUND && !StillOnClipboard(dir)) extract::RemoveStage(dir);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::wstring NewWorkspace(HANDLE& lease) {
    auto dir = NewDragDir();
    if (dir.empty()) return {};
    lease = CreateFileW((dir + L"\\.active").c_str(), DELETE, 0, nullptr, CREATE_NEW,
                        FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (lease != INVALID_HANDLE_VALUE) return dir;
    RemoveDirectoryW(dir.c_str());
    return {};
}

void ReleaseWorkspace(const std::wstring& path, HANDLE lease) {
    if (lease == INVALID_HANDLE_VALUE) return;
    HANDLE dir = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir != INVALID_HANDLE_VALUE) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        SetFileTime(dir, nullptr, nullptr, &now);
        CloseHandle(dir);
    }
    CloseHandle(lease);
}

void Arm(HWND source, POINT down, std::function<void(Ticket)> start) {
    if (inOleDrag || !source || GetCapture() != source || GetWindowThreadProcessId(source, nullptr) != GetCurrentThreadId()) return;
    DWORD_PTR previous = 0;
    if (GetWindowSubclass(source, Track, kSourceSubclass, &previous)) {
        Ticket old = *reinterpret_cast<Ticket*>(previous);
        Detach(old);  // the caller has already captured the new press
    }
    auto t = std::make_shared<Gesture>();
    t->source = source; t->down = down; t->start = std::move(start);
    auto ref = std::make_unique<Ticket>(t);
    if (SetWindowSubclass(source, Track, kSourceSubclass, reinterpret_cast<DWORD_PTR>(ref.get()))) {
        ref.release();
        if (TestDir().empty()) t->timer = SetTimer(source, reinterpret_cast<UINT_PTR>(t.get()), 250, nullptr);
    }
}

void Cancel(HWND source) {
    DWORD_PTR ref = 0;
    if (source && GetWindowSubclass(source, Track, kSourceSubclass, &ref)) {
        Ticket t = *reinterpret_cast<Ticket*>(ref);
        Finish(t);
    }
}

std::vector<std::wstring> ReadPaths(HDROP drop) {
    std::vector<std::wstring> files;
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < n; ++i) {
        UINT len = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring path(len + 1, L'\0');
        if (len && DragQueryFileW(drop, i, path.data(), len + 1) == len) {
            path.resize(len);
            files.push_back(std::move(path));
        }
    }
    return files;
}

bool InnerCopy(const std::wstring& path) {
    wchar_t tmp[MAX_PATH + 1] = {};
    if (!GetTempPathW(MAX_PATH, tmp)) return false;
    const std::wstring base = std::wstring(tmp) + L"Pluto\\preview\\";
    return path.size() > base.size() && !_wcsnicmp(path.c_str(), base.c_str(), base.size());
}

std::wstring KeepCopy(const std::wstring& path) {
    SweepDragTemp();
    const auto dir = NewDragDir();
    if (dir.empty()) return {};
    auto kept = extract::Join(dir, BaseName(path));
    if (CopyFileW(path.c_str(), kept.c_str(), TRUE)) return kept;
    RemoveDirectoryW(dir.c_str());
    return {};
}

bool CopyFilePath(HWND owner, const std::wstring& path) {
    if (path.empty()) return false;
    HGLOBAL files = MakeHDrop({path});
    if (!files) return false;
    bool copied = false;
    if (OpenClipboardSoon(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_HDROP, files);
        CloseClipboard();
    }
    if (!copied) GlobalFree(files);
    return copied;
}

static std::atomic<int> g_copying{0};
bool Copying() { return g_copying > 0; }

bool CopyVirtual(HWND owner, std::vector<DragEntry> entries, DragExtract extract, DWORD sequence,
                 const std::function<bool()>& superseded, std::wstring& error) {
    struct Busy { Busy() { ++g_copying; } ~Busy() { --g_copying; } } busy;
    DragData data;
    data.discard = true;  // Partial or superseded clipboard requests need no paste window.
    data.entries = std::move(entries);
    data.extract = std::move(extract);
    data.onError = [&error](const std::wstring& message) { error = message; };
    if (!data.Validate()) { error = L"These archive entries cannot be copied safely"; return false; }

    // Use the same staged files as drag-out. Do all I/O before opening the clipboard.
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM files{};
    if (FAILED(data.GetData(&format, &files))) {
        if (error.empty()) error = L"Couldn't prepare the selected files";
        return false;
    }
    bool opened = false;
    // Clipboard managers and remote desktops can hold it for a while; the files took longer to prepare than this wait.
    for (int i = 0; i < 60 && !superseded() && sequence == GetClipboardSequenceNumber(); ++i) {
        if (OpenClipboard(owner)) { opened = true; break; }
        Sleep(25);
    }
    if (!opened && sequence != GetClipboardSequenceNumber()) error = L"The clipboard changed during extraction";
    bool copied = false;
    DWORD published = 0;
    if (opened) {
        // A later copy in Pluto or another app always wins over this slower request.
        if (superseded() || sequence != GetClipboardSequenceNumber()) error = L"The clipboard changed during extraction";
        else if (EmptyClipboard() && SetClipboardData(CF_HDROP, files.hGlobal)) {
            copied = true;
            FORMATETC preferred{g_cfEffect, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM effect{};
            if (SUCCEEDED(data.GetData(&preferred, &effect)) && !SetClipboardData(g_cfEffect, effect.hGlobal))
                ReleaseStgMedium(&effect);
            published = GetClipboardSequenceNumber();
        }
        CloseClipboard();
    }
    if (copied) {
        data.discard = false;
        data.MarkClipboard(published);
    } else {
        ReleaseStgMedium(&files);
        if (error.empty()) error = L"Couldn't copy to the clipboard";
    }
    return copied;
}

void Files(Ticket ticket, std::vector<std::wstring> paths, bool move, IHost* preview) {
    if (paths.empty() || ticket->cancelled) return;
    ComPtr<DragData> d;
    d.Attach(new DragData);
    d->paths = std::move(paths);
    auto test = TestDir();
    if (!test.empty()) {
        if (preview) preview->Async([d, test, preview] {
            auto s = d->SelfTest(test, d.Get());
            preview->Post([s, preview] { preview->SetStatus(s); });
        });
        else Log(L"drag test: %s", d->SelfTest(test, d.Get()).c_str());
    } else {
        auto label = d->paths.size() == 1 ? BaseName(d->paths[0]) : LabelFor(d->paths);
        RunDrag(ticket, d.Get(), DROPEFFECT_COPY | (move ? DROPEFFECT_MOVE : 0), label);
    }
    Finish(ticket);
}

void Virtual(Ticket ticket, IHost& host, std::vector<DragEntry> entries, DragExtract extract, const std::wstring& label) {
    if (entries.empty()) return;
    ComPtr<DragData> d;
    d.Attach(new DragData);
    d->entries = std::move(entries);
    d->extract = std::move(extract);
    d->onError = [&host](const std::wstring& m) { host.Post([&host, m] { host.SetStatus(m); }); };
    host.AsyncSta([ticket, d, label, &host] {
        if (!d->Validate()) {
            host.Post([ticket, &host] { host.SetStatus(L"These archive entries cannot be copied safely"); Finish(ticket); });
            return;
        }
        auto reg = std::make_shared<Registration>();
        HRESULT hr = CoCreateInstance(CLSID_StdGlobalInterfaceTable, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&reg->table));
        if (SUCCEEDED(hr)) hr = reg->table->RegisterInterfaceInGlobal(d.Get(), IID_IDataObject, &reg->cookie);
        const auto test = TestDir();
        if (!test.empty() && SUCCEEDED(hr)) {
            host.Async([ticket, d, reg, test, &host] {
                ComPtr<IDataObject> proxy;
                auto result = SUCCEEDED(reg->table->GetInterfaceFromGlobal(reg->cookie, IID_PPV_ARGS(&proxy)))
                    ? d->SelfTest(test, proxy.Get()) : std::wstring(L"drag test: marshal FAILED");
                host.Post([ticket, result, &host] { host.SetStatus(result); Finish(ticket); });
            });
            return;
        }
        host.Post([ticket, reg, label, hr, &host] {
            if (ticket->cancelled) return;
            ComPtr<IDataObject> proxy;
            if (SUCCEEDED(hr) && SUCCEEDED(reg->table->GetInterfaceFromGlobal(reg->cookie, IID_PPV_ARGS(&proxy)))) {
                RunDrag(ticket, proxy.Get(), DROPEFFECT_COPY, label);
            } else host.SetStatus(L"Windows could not start the file drag");
            Finish(ticket);
        });
    });
}

} // namespace glimpse::filedrag
