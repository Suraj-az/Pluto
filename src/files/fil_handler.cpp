// Shell preview handlers (IPreviewHandler): Office, Outlook .msg, RTF, contacts, 3MF, vendor handlers...
//
// Each preview runs the handler on its OWN STA thread with its own child window (parented across
// threads into host.ContentWindow()), so a slow handler never stalls the Pluto UI thread. We prefer
// CLSCTX_LOCAL_SERVER (prevhost.exe surrogate: a crashing handler can't take Pluto down) and fall
// back to in-process. The UI thread only ever talks to that thread with posted messages / async
// window calls, so a hung handler can at worst leak its own thread - never freeze the host.
#include "fil_common.h"
#include <shlwapi.h>
#include <shobjidl.h>
#include <map>
#include <mutex>
#include <thread>

namespace glimpse {
namespace {

const wchar_t kIidPreviewHandler[] = L"{8895b1c6-b41f-4c1c-a562-0d564250836f}";
const wchar_t kFrameClass[] = L"PlutoPreviewHandlerFrame";
constexpr UINT WM_PH_RESIZE = WM_APP + 1;
constexpr UINT WM_PH_CLOSE = WM_APP + 2;
constexpr double kTimeoutMs = 8000;

// Formats other modules preview natively (at higher priority). A handler would only be reached
// if they fail, and for these the handlers are typically the heavy WebView/Edge ones.
bool SkipExt(const std::wstring& e) {
    return ExtIn(e, {
        // images
        L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"gif", L"bmp", L"dib", L"tif", L"tiff", L"webp", L"heic", L"heif",
        L"avif", L"ico", L"cur", L"svg", L"svgz", L"psd", L"ai", L"jxl", L"jxr", L"wdp", L"hdp", L"dds", L"tga", L"exr", L"hdr",
        L"raw", L"cr2", L"cr3", L"nef", L"arw", L"dng", L"orf", L"rw2", L"raf", L"qoi",
        // video / audio
        L"mp4", L"m4v", L"mov", L"mkv", L"avi", L"wmv", L"webm", L"mpg", L"mpeg", L"ts", L"mts", L"m2ts", L"flv",
        L"3gp", L"mxf", L"ogv", L"vob", L"mp3", L"wav", L"flac", L"aac", L"m4a", L"ogg", L"oga", L"opus", L"wma",
        L"aif", L"aiff", L"alac", L"mid", L"midi",
        // ... which Windows' own media preview would take when Pluto finds something else in them, such as a go.mod
        L"qt", L"mk3d", L"asf", L"f4v", L"mpe", L"m1v", L"m2v", L"m2t", L"3g2", L"3gpp", L"3gp2", L"mp4v", L"ogm", L"dv", L"divx", L"xvid", L"rm",
        L"rmvb", L"mod", L"tod", L"wm", L"lrv", L"insv", L"mjpeg", L"mjpg", L"mj2", L"wave", L"m4b", L"m4r", L"aifc", L"mka", L"mp2", L"mpa", L"au", L"snd",
        L"amr", L"ac3", L"eac3", L"dts", L"weba",
        // pdf / text / code
        L"pdf", L"txt", L"log", L"md", L"mkdn", L"markdown", L"json", L"xml", L"html", L"htm", L"xhtml", L"css", L"js", L"mjs",
        L"ts", L"tsx", L"jsx", L"c", L"cc", L"cpp", L"cxx", L"h", L"hpp", L"cs", L"py", L"ps1", L"psm1", L"bat", L"cmd",
        L"ini", L"cfg", L"conf", L"yaml", L"yml", L"toml", L"csv", L"tsv", L"sql", L"java", L"go", L"rs", L"rb",
        L"php", L"sh", L"lua", L"reg", L"gcode", L"bgcode", L"gco", L"nc", L"ngc", L"cnc", L"tap",
        // our own native previewers
        L"ear", L"egg", L"pyz", L"snupkg", L"war", L"ipa", L"xapk", L"crx", L"img", L"torrent",
        L"eps", L"epsf", L"epsi", L"mef", L"p7s", L"ifb", L"zip", L"7z", L"rar", L"tar", L"gz", L"tgz", L"lnk", L"url"});
}

std::wstring RegStr(const std::wstring& key, const wchar_t* value, HKEY root = HKEY_CLASSES_ROOT) {
    wchar_t buf[1024];
    DWORD n = sizeof buf;
    // REG_EXPAND_SZ values are expanded and pass the REG_SZ filter.
    if (RegGetValueW(root, key.c_str(), value, RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS) return buf;
    return {};
}

// Is the server binary of a registration actually present? (Uninstalled Office leaves stale keys.)
bool ServerExists(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    if (s.empty()) return false;
    if (s[0] == L'"') {
        size_t q = s.find(L'"', 1);
        s = s.substr(1, q == std::wstring::npos ? std::wstring::npos : q - 1);
    } else {
        std::wstring low = ToLower(s);
        size_t e = low.find(L".exe");
        if (e == std::wstring::npos) e = low.find(L".dll");
        if (e != std::wstring::npos) s.resize(e + 4);
    }
    if (s.find(L'\\') == std::wstring::npos) return true;   // bare "shell32.dll": system search path
    return GetFileAttributesW(s.c_str()) != INVALID_FILE_ATTRIBUTES;
}

struct HandlerInfo {
    bool ok = false;
    CLSID clsid{};
    std::wstring name;
};

std::mutex g_cacheMx;
std::map<std::wstring, HandlerInfo> g_cache;

HandlerInfo LookupHandler(const std::wstring& ext) {
    {
        std::lock_guard<std::mutex> lk(g_cacheMx);
        auto it = g_cache.find(ext);
        if (it != g_cache.end()) return it->second;
    }
    HandlerInfo hi;
    wchar_t buf[64];
    DWORD n = 64;
    std::wstring dotted = L"." + ext;
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_INIT_DEFAULTTOSTAR, ASSOCSTR_SHELLEXTENSION, dotted.c_str(), kIidPreviewHandler,
                                    buf, &n)) &&
        SUCCEEDED(CLSIDFromString(buf, &hi.clsid))) {
        std::wstring id = buf, key = L"CLSID\\" + id;
        std::wstring inproc = RegStr(key + L"\\InprocServer32", nullptr);
        std::wstring local = RegStr(key + L"\\LocalServer32", nullptr);
        std::wstring assembly = RegStr(key + L"\\InprocServer32", L"Assembly");
        std::wstring appid = RegStr(key, L"AppID");
        std::wstring surrogate = appid.empty() ? std::wstring() : RegStr(L"AppID\\" + appid, L"DllSurrogate");
        std::wstring clsName = RegStr(key, nullptr);
        hi.name = RegStr(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\PreviewHandlers", id.c_str(), HKEY_LOCAL_MACHINE);
        if (hi.name.empty()) hi.name = clsName;
        std::wstring blob = ToLower(inproc + L"|" + local + L"|" + surrogate + L"|" + assembly + L"|" + clsName);
        // WebView2 / Edge based handlers (PowerToys, Edge PDF) are exactly the heavyweight thing
        // Pluto exists to avoid.
        bool blocked = blob.find(L"powertoys") != std::wstring::npos || blob.find(L"msedge") != std::wstring::npos ||
                       blob.find(L"\\edge\\") != std::wstring::npos || blob.find(L"webview") != std::wstring::npos;
        bool present = (!inproc.empty() && ServerExists(inproc)) || (!local.empty() && ServerExists(local));
        hi.ok = present && !blocked;
        Log(L"preview handler for .%s: %s %s (%s)%s", ext.c_str(), id.c_str(), hi.name.c_str(),
            (inproc.empty() ? local : inproc).c_str(), blocked ? L" BLOCKED" : present ? L"" : L" MISSING");
    }
    std::lock_guard<std::mutex> lk(g_cacheMx);
    g_cache[ext] = hi;
    return hi;
}

COLORREF ToRef(const D2D1_COLOR_F& c) { return RGB(int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f)); }

class HandlerPreviewer;

// Shared between the UI thread and the handler thread.
struct Session {
    IHost* host = nullptr;
    std::weak_ptr<HandlerPreviewer> owner;
    CLSID clsid{};
    std::wstring path, uiFont;
    float scale = 1;
    HWND parent = nullptr;
    COLORREF bg = 0, fg = 0;
    std::atomic<int> w{1}, h{1};
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> closing{false};
    // Handler-thread only:
    ComPtr<IPreviewHandler> ph;
    HBRUSH brush = nullptr;
    bool previewed = false, inCall = false, quitPending = false;
};

void Notify(const std::shared_ptr<Session>& s, bool ok, const std::wstring& why);

bool IsHostKey(WPARAM vk) {
    return vk == VK_ESCAPE || vk == VK_SPACE || vk == VK_RETURN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP ||
           vk == VK_DOWN || vk == 'F' || vk == VK_F11;
}

// IPreviewHandlerFrame: lives on the handler thread. Keys the handler doesn't want go to the host.
class Frame final : public IPreviewHandlerFrame {
public:
    Frame(std::shared_ptr<Session> s, HACCEL accel, UINT n) : s_(std::move(s)), accel_(accel), n_(n) {}
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IPreviewHandlerFrame)) {
            *ppv = static_cast<IPreviewHandlerFrame*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return ULONG(r);
    }
    IFACEMETHODIMP GetWindowContext(PREVIEWHANDLERFRAMEINFO* info) override {
        if (!info) return E_POINTER;
        // The table lists the host keys so well-behaved handlers forward them to TranslateAccelerator.
        info->haccel = accel_;
        info->cAccelEntries = n_;
        return S_OK;
    }
    IFACEMETHODIMP TranslateAccelerator(MSG* msg) override {
        if (!msg || (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN) || !IsHostKey(msg->wParam))
            return S_FALSE;
        if (!s_->closing) {
            UINT vk = UINT(msg->wParam);
            IHost* host = s_->host;
            auto s = s_;
            host->Post([s, host, vk] { if (!s->closing) host->HostKey(vk); });
        }
        return S_OK;
    }

private:
    ~Frame() = default;
    LONG ref_ = 1;
    std::shared_ptr<Session> s_;
    HACCEL accel_;
    UINT n_;
};

LRESULT CALLBACK FrameProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        SetWindowLongPtrW(h, GWLP_USERDATA, LONG_PTR(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
        return DefWindowProcW(h, m, w, l);
    }
    auto* s = reinterpret_cast<Session*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (m) {
    case WM_ERASEBKGND:
        if (s && s->brush) {
            RECT rc;
            GetClientRect(h, &rc);
            FillRect(HDC(w), &rc, s->brush);
            return 1;
        }
        break;
    case WM_PH_RESIZE:
        if (s) MoveWindow(h, 0, 0, s->w, s->h, TRUE);
        return 0;
    case WM_SIZE:
        // Never re-enter the handler while DoPreview is running (COM may pump messages meanwhile).
        if (s && s->ph && s->previewed && !s->inCall) {
            RECT rc{0, 0, LOWORD(l), HIWORD(l)};
            s->ph->SetRect(&rc);
        }
        return 0;
    case WM_PH_CLOSE:
        if (s) {
            if (s->inCall) s->quitPending = true;
            else PostQuitMessage(0);
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

HRESULT InitHandler(IPreviewHandler* ph, const std::wstring& path) {
    HRESULT hr = E_NOINTERFACE;
    ComPtr<IInitializeWithStream> ws;
    if (SUCCEEDED(ph->QueryInterface(IID_PPV_ARGS(&ws)))) {
        ComPtr<IStream> st;
        hr = SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &st);
        if (SUCCEEDED(hr)) hr = ws->Initialize(st.Get(), STGM_READ);
        if (SUCCEEDED(hr)) return hr;
    }
    ComPtr<IInitializeWithItem> wi;
    if (SUCCEEDED(ph->QueryInterface(IID_PPV_ARGS(&wi)))) {
        ComPtr<IShellItem> item;
        hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (SUCCEEDED(hr)) hr = wi->Initialize(item.Get(), STGM_READ);
        if (SUCCEEDED(hr)) return hr;
    }
    ComPtr<IInitializeWithFile> wf;
    if (SUCCEEDED(ph->QueryInterface(IID_PPV_ARGS(&wf)))) hr = wf->Initialize(path.c_str(), STGM_READ);
    return hr;
}

void HandlerThread(std::shared_ptr<Session> s) {
    SetThreadDescription(GetCurrentThread(), L"pluto-preview-handler");
    HRESULT hrOle = OleInitialize(nullptr);   // STA (+OLE: RichEdit-based handlers want it)
    static std::once_flag reg;
    std::call_once(reg, [] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = FrameProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = kFrameClass;
        RegisterClassExW(&wc);
    });
    s->brush = CreateSolidBrush(s->bg);
    double t0 = NowMs();
    // WS_EX_NOPARENTNOTIFY: no synchronous WM_PARENTNOTIFY round trips to the UI thread.
    HWND w = CreateWindowExW(WS_EX_NOPARENTNOTIFY, kFrameClass, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                             0, 0, s->w, s->h, s->parent, nullptr, GetModuleHandleW(nullptr), s.get());
    ACCEL keys[] = {{FVIRTKEY, VK_ESCAPE, 1}, {FVIRTKEY, VK_SPACE, 2}, {FVIRTKEY, VK_RETURN, 3}, {FVIRTKEY, VK_LEFT, 4},
                    {FVIRTKEY, VK_RIGHT, 5},  {FVIRTKEY, VK_UP, 6},    {FVIRTKEY, VK_DOWN, 7},   {FVIRTKEY, 'F', 8},
                    {FVIRTKEY, VK_F11, 9}};
    HACCEL accel = CreateAcceleratorTableW(keys, UINT(std::size(keys)));
    auto* frame = new Frame(s, accel, UINT(std::size(keys)));
    HRESULT hr = E_FAIL;
    std::wstring why;
    bool outOfProc = false;
    if (!w) {
        why = L"cannot create handler window";
    } else {
        s->hwnd = w;   // store before checking 'closing' (pairs with Close(): set closing, then read hwnd)
        if (!s->closing) {
            // Out of process first (Windows' prevhost.exe surrogate, like Explorer's preview pane): a crashing or
            // leaking handler then can't touch the preview process. In-process only when the handler simply isn't
            // registered for a surrogate (no AppID / DllSurrogate) - other failures (surrogate busy, access denied,
            // timeouts) are real failures and fall through to the next previewer instead of loading it into us.
            hr = CoCreateInstance(s->clsid, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&s->ph));
            outOfProc = SUCCEEDED(hr);
            if (FAILED(hr)) {
                bool notRegistered = hr == REGDB_E_CLASSNOTREG || hr == CO_E_APPNOTFOUND || hr == CLASS_E_CLASSNOTAVAILABLE ||
                                     hr == REGDB_E_READREGDB || hr == CO_E_DLLNOTFOUND || hr == E_NOINTERFACE;
                Log(L"preview handler: out-of-process create 0x%08X%s", unsigned(hr), notRegistered ? L" (not registered for it: in-process)" : L"");
                if (notRegistered) hr = CoCreateInstance(s->clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s->ph));
            }
            if (FAILED(hr)) why = Format(L"cannot create handler (0x%08X)", unsigned(hr));
        }
        double tCreate = NowMs();
        if (SUCCEEDED(hr) && !s->closing) {
            hr = InitHandler(s->ph.Get(), s->path);
            // Some handlers refuse to initialize inside the (low-IL) surrogate; try in-process once.
            if (FAILED(hr) && outOfProc && !s->closing) {
                s->ph.Reset();
                outOfProc = false;
                hr = CoCreateInstance(s->clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s->ph));
                if (SUCCEEDED(hr)) hr = InitHandler(s->ph.Get(), s->path);
            }
            if (FAILED(hr)) why = Format(L"handler initialization failed (0x%08X)", unsigned(hr));
        }
        if (SUCCEEDED(hr) && !s->closing) {
            ComPtr<IObjectWithSite> site;
            if (SUCCEEDED(s->ph.As(&site))) site->SetSite(frame);
            RECT rc{0, 0, s->w, s->h};
            hr = s->ph->SetWindow(w, &rc);
            ComPtr<IPreviewHandlerVisuals> vis;
            if (SUCCEEDED(s->ph.As(&vis))) {
                vis->SetBackgroundColor(s->bg);
                vis->SetTextColor(s->fg);
                LOGFONTW lf{};
                lf.lfHeight = -int(12 * s->scale + .5f);
                lf.lfWeight = FW_NORMAL;
                lf.lfCharSet = DEFAULT_CHARSET;
                lf.lfQuality = CLEARTYPE_QUALITY;
                wcsncpy_s(lf.lfFaceName, s->uiFont.c_str(), _TRUNCATE);
                vis->SetFont(&lf);
            }
            if (SUCCEEDED(hr) && !s->closing) {
                s->inCall = true;
                hr = s->ph->DoPreview();
                s->inCall = false;
                if (FAILED(hr)) why = Format(L"DoPreview failed (0x%08X)", unsigned(hr));
            }
        }
        Log(L"preview handler %s: create %.1f ms, init+DoPreview %.1f ms, hr 0x%08X", outOfProc ? L"out-of-process" : L"in-process",
            tCreate - t0, NowMs() - tCreate, unsigned(hr));
        if (SUCCEEDED(hr) && !s->closing && !s->quitPending) {
            s->previewed = true;
            // Catch up with resizes that arrived while DoPreview ran.
            RECT cur;
            GetClientRect(w, &cur);
            if (cur.right != s->w || cur.bottom != s->h) MoveWindow(w, 0, 0, s->w, s->h, TRUE);
            else s->ph->SetRect(&cur);
            Notify(s, true, {});
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                // In-process handlers have no message loop of their own: give them their keys first;
                // they hand back what they don't use via IPreviewHandlerFrame::TranslateAccelerator.
                if (!outOfProc && (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) && s->ph &&
                    s->ph->TranslateAccelerator(&msg) == S_OK)
                    continue;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    if (FAILED(hr) && !s->closing) Notify(s, false, why.empty() ? std::wstring(L"preview handler failed") : why);

    // Teardown: all on this thread, never blocking the UI thread.
    s->previewed = false;
    s->hwnd = nullptr;
    if (s->ph) {
        s->ph->Unload();
        ComPtr<IObjectWithSite> site;
        if (SUCCEEDED(s->ph.As(&site))) site->SetSite(nullptr);
        s->ph.Reset();
    }
    frame->Release();
    if (w) DestroyWindow(w);
    if (accel) DestroyAcceleratorTable(accel);
    if (s->brush) DeleteObject(s->brush);
    s->brush = nullptr;
    if (SUCCEEDED(hrOle)) OleUninitialize();
}

// ---------------------------------------------------------------- previewer
class HandlerPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    bool DrawsWithD2D() const override { return false; }

    void Open(const FileInfo& f) override {
        HandlerInfo hi = LookupHandler(f.ext);
        if (!hi.ok) { host.Fail(L"no usable preview handler"); return; }
        name_ = hi.name;
        // Office Open XML / OpenDocument properties for the info panel, read natively beside the handler.
        if (fil::IsOfficeZip(f.ext)) {
            auto res = std::make_shared<std::vector<InfoSection>>();
            std::wstring path = f.path;
            Async([res, path] { *res = fil::ReadOfficeInfo(path); },
                  [this, res] { officeInfo_ = std::move(*res); host.InfoChanged(); });
        }
        float sc = host.Scale();
        bool page = ExtIn(f.ext, {L"doc", L"docx", L"docm", L"dot", L"dotx", L"rtf", L"odt", L"msg", L"eml", L"contact",
                                  L"vcf", L"vcard", L"mht", L"mhtml", L"pub"});
        host.SetContentSize(int((page ? 860 : 1100) * sc), int((page ? 1000 : 760) * sc));

        const Theme& th = host.GetTheme();
        s_ = std::make_shared<Session>();
        s_->host = &host;
        s_->owner = std::static_pointer_cast<HandlerPreviewer>(shared_from_this());
        s_->clsid = hi.clsid;
        s_->path = f.path;
        s_->uiFont = th.uiFont;
        s_->scale = sc;
        s_->parent = host.ContentWindow();
        s_->bg = ToRef(th.bg);
        s_->fg = ToRef(th.text);
        RECT rc = host.ContentRectPx();
        s_->w = std::max<LONG>(rc.right, 1);
        s_->h = std::max<LONG>(rc.bottom, 1);
        t0_ = NowMs();
        std::thread(HandlerThread, s_).detach();
        host.StartTimer(250);   // watchdog
    }

    void OnResize(const RECT& rc) override {
        if (!s_) return;
        s_->w = std::max<LONG>(rc.right, 1);
        s_->h = std::max<LONG>(rc.bottom, 1);
        if (HWND w = s_->hwnd) PostMessageW(w, WM_PH_RESIZE, 0, 0);
    }

    void OnTimer() override {
        if (IsReady()) { host.StopTimer(); return; }
        if (NowMs() - t0_ > kTimeoutMs) {
            host.StopTimer();
            host.Fail(L"preview handler timed out");
        }
    }

    void BuildInfo(std::vector<InfoSection>& out) override { out.insert(out.end(), officeInfo_.begin(), officeInfo_.end()); }

    void Close() override {
        host.StopTimer();
        if (!s_) return;
        s_->closing = true;
        if (HWND w = s_->hwnd) {
            ShowWindowAsync(w, SW_HIDE);   // async: never wait on the handler thread
            PostMessageW(w, WM_PH_CLOSE, 0, 0);
        }
        s_.reset();
    }

    void OnHandlerReady() {
        if (!s_) return;
        host.SetStatus(name_.empty() ? L"Preview handler" : name_);
        SetReady();
        // Some handlers grab focus in DoPreview; keep keys flowing to the host window.
        HWND top = host.Window();
        if (GetForegroundWindow() == top) {
            HWND f = GetFocus();
            if (f && f != top) SetFocus(top);
        }
    }
    void OnHandlerFailed(const std::wstring& why) { host.Fail(why); }

private:
    std::shared_ptr<Session> s_;
    std::wstring name_;
    std::vector<InfoSection> officeInfo_;   // fil::ReadOfficeInfo
    double t0_ = 0;
};

void Notify(const std::shared_ptr<Session>& s, bool ok, const std::wstring& why) {
    std::weak_ptr<HandlerPreviewer> o = s->owner;
    s->host->Post([o, ok, why] {
        auto p = o.lock();
        if (!p || p->Cancelled()) return;
        if (ok) p->OnHandlerReady();
        else p->OnHandlerFailed(why);
    });
}

} // namespace

void RegisterHandlerPreviewer() {
    PreviewerDesc d{L"files.handler", kPrioHandler,
                    [](const FileInfo& f) {
                        if (f.isDir || f.ext.empty() || SkipExt(f.ext)) return false;
                        return LookupHandler(f.ext).ok;
                    },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<HandlerPreviewer>(h); }};
    // Not a fixed category: which types it covers depends on the preview handlers installed on the PC.
    d.category = nullptr;
    d.exts = nullptr;
    d.about = L"Any file type that has a Windows preview handler installed (the same ones Explorer's preview pane "
              L"uses): Word, Excel, PowerPoint, Visio, Outlook .msg/.eml, RTF, contacts, 3D models, vendor formats... "
              L"Handlers run out of process where possible, on their own thread with an 8 s watchdog, so a slow or "
              L"crashing handler never freezes Pluto. Edge/WebView2-based handlers are skipped on purpose.";
    AddPreviewer(d);
}

} // namespace glimpse
