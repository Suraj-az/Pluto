#include "ui/strings.h"
#include "ui/ui_accessible.h"
#include "host.h"
#include "core/isolated_edit.h"
#include "core/quick_actions.h"
#include "file_drag.h"
#include "core/crash_context.h"
#include "ui/flyout.h"
#include "ui/ui.h"
#include <d2d1_3.h>
#include <dxgi1_3.h>
#include "config.h"
#include "ready.h"
#include "preview_temp.h"
#include "keymap.h"
#include "menu.h"
#include "places.h"
#include "registry.h"
#include "thumb_reg.h"
#include "thumbs.h"
#include "ui/overlay.h"
#include "ui/ui_tree.h"
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <windowsx.h>
#include "setup/setup_confetti.h"
#include <algorithm>
#include <cmath>
#include <map>

namespace glimpse {

namespace {
constexpr UINT WM_HOST_ASSOC = WM_APP + 103;
constexpr UINT WM_HOST_RUN = WM_APP + 100;
constexpr UINT WM_HOST_FAIL = WM_APP + 101;
constexpr UINT WM_HOST_INFO = WM_APP + 102;   // InfoChanged from any thread
constexpr UINT_PTR TIMER_GPU_DROP = 21, TIMER_SHOW = 1, TIMER_PREV = 2, TIMER_LOADING = 3, TIMER_STEP = 4, TIMER_IDLE_TRIM = 5, TIMER_OVERLAY = 6,
                   TIMER_NOTE = 7, TIMER_THUMB = 8, TIMER_INFO = 9,
                   TIMER_OVERLAY_FRAME = 10;   // OverlayTick once per display frame while anything moves (ui::SetFrameTimer)
enum HostMenu : UINT {
    kHmOpen = kMenuHostBase, kHmOpenWith, kHmShowInFolder, kHmCopy, kHmCopyPath, kHmProperties, kHmFullscreen, kHmClose,
    kHmOnTop, kHmInfo, kHmInfoCopyValue, kHmInfoCopyRow, kHmInfoCopyAll, kHmCenter, kHmEdit, kHmSequence, kHmMinimize,
    kHmCopyView, kHmKeepSize, kHmPlace, kHmKeepPosition, kHmFollowSelection,
};
constexpr UINT kInfoDebounceMs = 120;   // metadata often arrives in bursts (ffprobe, EXIF, ...)
constexpr int kIdleTrimMs = 15000;   // default; Settings > Performance "trim_delay" (seconds)
constexpr float kTitleDip = 48.f;   // Windows' tall title bar: room for standard controls
constexpr float kInsetDip = 5.f;
constexpr int kShowWaitMs = 80;
// Wait briefly before displaying a cached thumbnail. Most simple previews
// will be ready by then and never need an intermediate frame.
constexpr UINT kThumbDecideMs = 60;
constexpr UINT kLoadingTextMs = 400;   // "Loading…" only for slow files; nothing before that
constexpr float kOpenChevronDip = 26.f;   // dropdown half of the Open split button
constexpr int kOpenAppsMax = 18;          // apps listed in the Open dropdown (the dialog has the rest)

D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
COLORREF ToColorRef(const D2D1_COLOR_F& c) {
    return RGB(int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f));
}
// The kind of file in the title bar, with the Guide's icons.
wchar_t TitleIcon(const FileInfo& f) {
    if (f.isDir) return ui::Icon::Folder;
    switch (qa::KindOfName(f.name.c_str())) {
    case qa::kVideo: return ui::Icon::Video;
    case qa::kAudio: return ui::Icon::Audio;
    case qa::kImage: return ui::Icon::Picture;
    case qa::kModel: case qa::kBlend: return ui::Icon::Cube;
    default: return ui::Icon::Document;
    }
}
struct AppName { std::wstring text; ULONGLONG at; };
thread_local std::map<std::wstring, AppName> g_appNames;
std::wstring FriendlyAppFor(const FileInfo& f) {
    if (f.isDir) return L"File Explorer";
    if (f.ext.empty() || f.ext == L"exe" || f.ext == L"lnk" || f.ext == L"bat" || f.ext == L"cmd") return {};
    const auto now = GetTickCount64();
    auto it = g_appNames.find(f.ext);
    if (it != g_appNames.end() && now - it->second.at < 300000) return it->second.text;
    wchar_t buf[256]; DWORD n = 256;
    std::wstring dotted = L"." + f.ext, name;
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYAPPNAME, dotted.c_str(), nullptr, buf, &n)))
        name = buf;
    if (g_appNames.size() >= 48) g_appNames.clear();
    g_appNames[f.ext] = {name, now};
    return name;
}
void ActivatePreview(HWND hwnd, HWND requester) {
    HWND foreground = GetForegroundWindow();
    if (foreground == hwnd || ForegroundGestureActive()) return;
    if (requester && GetAncestor(foreground, GA_ROOT) != GetAncestor(requester, GA_ROOT)) return;
    if (SetForegroundWindow(hwnd) && GetForegroundWindow() == hwnd) return;
    // The broker only sees Space through its low-level hook, so its foreground grant can be void and Esc / arrows would go
    // to Explorer. One zero-length mouse input (no move, no button) lifts the lock. Only for a preview that was asked for,
    // with no button, capture or modal loop active and the requesting window still in front (all checked above).
    INPUT in{};
    in.type = INPUT_MOUSE;
    SendInput(1, &in, sizeof in);
    bool ok = SetForegroundWindow(hwnd) && GetForegroundWindow() == hwnd;
    Log(L"preview: Windows refused the foreground, second try %s", ok ? L"worked" : L"refused too");
}

void ReleasePreviewCapture(HWND preview) {
    HWND capture = GetCapture();
    if (preview && capture && GetAncestor(capture, GA_ROOTOWNER) == preview) ReleaseCapture();
}

// ---- N6 "Open with" list. IAssocHandler objects are apartment-bound: they are created, kept and invoked only on the
// host's single STA thread (sta_), the UI thread only gets names / icons.
std::map<std::wstring, std::vector<ComPtr<IAssocHandler>>> g_staHandlers;   // STA thread only; key = extension

HICON IconFromImageFile(const std::wstring& file, int px) {
    // Packaged (Store) apps give a PNG via an indirect string; turn it into an HICON of px x px.
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return nullptr;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICBitmapScaler> sc;
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(wic->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &fr)) || FAILED(wic->CreateBitmapScaler(&sc)) ||
        FAILED(sc->Initialize(fr.Get(), px, px, WICBitmapInterpolationModeFant)) || FAILED(wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(sc.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return nullptr;
    BITMAPV5HEADER bh{};
    bh.bV5Size = sizeof bh;
    bh.bV5Width = px; bh.bV5Height = -px;
    bh.bV5Planes = 1; bh.bV5BitCount = 32; bh.bV5Compression = BI_BITFIELDS;
    bh.bV5RedMask = 0x00FF0000; bh.bV5GreenMask = 0x0000FF00; bh.bV5BlueMask = 0x000000FF; bh.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bh), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return nullptr;
    HICON ic = nullptr;
    if (SUCCEEDED(cv->CopyPixels(nullptr, px * 4, px * px * 4, static_cast<BYTE*>(bits)))) {
        HBITMAP mask = CreateBitmap(px, px, 1, 1, nullptr);
        ICONINFO ii{TRUE, 0, 0, mask, color};
        ic = CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(color);
    return ic;
}

HICON IconForHandler(IAssocHandler* h, int px) {
    LPWSTR loc = nullptr;
    int idx = 0;
    if (FAILED(h->GetIconLocation(&loc, &idx)) || !loc) return nullptr;
    std::wstring where = loc;
    CoTaskMemFree(loc);
    if (where.empty()) return nullptr;
    if (where[0] == L'@') {
        wchar_t file[MAX_PATH * 2];
        if (SUCCEEDED(SHLoadIndirectString(where.c_str(), file, _countof(file), nullptr))) return IconFromImageFile(file, px);
        return nullptr;
    }
    // Some Store apps (KDE Connect ...) give the PNG path itself.
    if (where.size() > 4 && _wcsicmp(where.c_str() + where.size() - 4, L".png") == 0) return IconFromImageFile(where, px);
    HICON ic = nullptr;
    if (SHDefExtractIconW(where.c_str(), idx, 0, &ic, nullptr, MAKELONG(px, px)) != S_OK) ic = nullptr;
    if (!ic) {
        // App execution aliases (0-byte exe) and exes without an icon: what Explorer shows, so no row is left blank.
        SHFILEINFOW fi{};
        if (SHGetFileInfoW(where.c_str(), FILE_ATTRIBUTE_NORMAL, &fi, sizeof fi, SHGFI_ICON | SHGFI_SMALLICON)) ic = fi.hIcon;
        else if (SHGetFileInfoW(L"app.exe", FILE_ATTRIBUTE_NORMAL, &fi, sizeof fi, SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) ic = fi.hIcon;
    }
    return ic;
}
} // namespace

// =============================================================== TaskQueue
void TaskQueue::Start(int n, bool sta, const wchar_t* name, int priority) {
    evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt_) throw std::runtime_error("Cannot create preview queue event");
    stop_ = false;
    for (int i = 0; i < n; ++i) {
        threads_.emplace_back([this, sta, name, priority] {
            SetThreadPriority(GetCurrentThread(), priority);
            SetThreadDescription(GetCurrentThread(), name);
            Run(sta);
        });
    }
}
void TaskQueue::Push(std::function<void()> fn, bool replaceQueued) {
    std::lock_guard<std::mutex> lk(mx_);
    if (stop_ || !evt_) return;
    if (replaceQueued) q_.clear();
    q_.push_back(std::move(fn));
    SetEvent(evt_);
}
void TaskQueue::RequestStop() {
    std::lock_guard<std::mutex> lk(mx_);
    stop_ = true;
    q_.clear();
    if (evt_) SetEvent(evt_);
}
void TaskQueue::Stop() {
    RequestStop();
    for (auto& t : threads_) t.join();
    threads_.clear();
    std::lock_guard<std::mutex> lk(mx_);
    if (evt_) CloseHandle(evt_);
    evt_ = nullptr;
}
void TaskQueue::Run(bool sta) {
    ComInit com(sta ? COINIT_APARTMENTTHREADED : COINIT_MULTITHREADED);
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (stop_) return;
            if (!q_.empty()) { fn = std::move(q_.front()); q_.pop_front(); }
            if (q_.empty()) ResetEvent(evt_);
        }
        if (fn) {
            try { fn(); } catch (...) { Log(L"task threw an exception"); }
            continue;
        }
        MsgWaitForMultipleObjectsEx(1, &evt_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
}

// =============================================================== create / destroy
bool PreviewHost::Create(HINSTANCE inst, bool testMode, bool prestart) {
    inst_ = inst;
    testMode_ = testMode;
    softwareRender_ = CfgBool(L"software_render", false);

    D2D1_FACTORY_OPTIONS fo{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo,
                                 reinterpret_cast<void**>(d2d_.GetAddressOf())))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw_.GetAddressOf())))) return false;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_)))) return false;

    LoadTheme();
    LogDebug(L"host mem: factories %.1f MB", PrivateMemoryMB());

    WNDCLASSEXW wc{sizeof wc};
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = L"PlutoHost";
    wc.hbrBackground = nullptr;
    RegisterClassExW(&wc);
    wc.hIcon = nullptr;
    wc.lpfnWndProc = TitleProc;  wc.lpszClassName = L"PlutoTitle";   RegisterClassExW(&wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = CanvasProc; wc.lpszClassName = L"PlutoCanvas";  RegisterClassExW(&wc);
    wc.style = 0;
    wc.lpfnWndProc = ContentProc; wc.lpszClassName = L"PlutoContent"; RegisterClassExW(&wc);
    wc.lpfnWndProc = InfoProc;    wc.lpszClassName = L"PlutoInfo";    RegisterClassExW(&wc);
    infoOpen_ = CfgBool(L"info_panel", false);

    onTop_ = CfgBool(L"on_top", true);
    keepSize_ = CfgBool(L"keep_size", false);
    // On top: a tool window (no taskbar button, like Quick Look). Not on top: a normal app window, so it can't get
    // lost behind Explorer without a taskbar button / Alt+Tab entry.
    DWORD ex = (testMode || onTop_) ? WS_EX_TOOLWINDOW | (testMode ? 0 : WS_EX_TOPMOST) : WS_EX_APPWINDOW;
    hwnd_ = CreateWindowExW(ex, L"PlutoHost", L"Pluto",
                            WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN | WS_SYSMENU | WS_MAXIMIZEBOX | WS_MINIMIZEBOX,
                            CW_USEDEFAULT, CW_USEDEFAULT, 1000, 700, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    title_ = CreateWindowExW(0, L"PlutoTitle", L"Title bar", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd_, nullptr, inst, this);
    canvas_ = CreateWindowExW(0, L"PlutoCanvas", nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd_, nullptr, inst, this);
    content_ = CreateWindowExW(0, L"PlutoContent", nullptr, WS_CHILD | WS_CLIPCHILDREN, 0, 0, 10, 10, hwnd_, nullptr, inst, this);
    info_ = CreateWindowExW(0, L"PlutoInfo", nullptr, WS_CHILD | (infoOpen_ ? WS_VISIBLE : 0), 0, 0, 10, 10, hwnd_, nullptr, inst, this);

    ui::DescribeWindow(info_, {L"File details", ui::TreeKind::Window, [this](std::vector<ui::Node>& out) { DescribeInfo(out); },
                               [this](int id, ui::NodeAct act, double, const std::wstring&) {
                                   if (id < 1 || id > (int)infoHits_.size()) return;
                                   if (act == ui::NodeAct::Focus) { SetFocus(info_); InfoFocusRow(id - 1); }
                                   else if (act == ui::NodeAct::Press) InfoRowClicked(id - 1);
                               }});
    ui::DescribeWindow(canvas_, {L"Preview", ui::TreeKind::Window, [this](std::vector<ui::Node>& out) { DescribeCanvas(out); },
                                 [this](int id, ui::NodeAct act, double, const std::wstring&) {
                                     if (!gridMode_ || id < 100) return;
                                     GridSelect(id - 100);
                                     if (act == ui::NodeAct::Press) OpenFromGrid(gridSel_);
                                 }});
    scale_ = GetDpiForWindow(hwnd_) / 96.f;
    if (float t = TestScale(); t > 0) scale_ = t;
    CreateTextFormats();

    BOOL dark = theme_.dark;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(hwnd_, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    ApplyTitleGlass();
    UpdateTitleAccent();

    SetMenuDarkMode(theme_.dark, hwnd_);
    workers_.Start(3, false, L"pluto-worker");
    sta_.Start(1, true, L"pluto-sta");

    LogDebug(L"host mem: windows + threads %.1f MB", PrivateMemoryMB());
    // The long-lived worker warms its surfaces ahead of Space. A single-use
    // renderer already has a request waiting, so start decoding first.
    // --snap may opt into the same trial for an independent correctness check.
    if (testMode && !readOnlyPreview && !softwareRender_ && ReadyMode() == Ready::Auto) {
        if (const auto* trial = _wgetenv(L"PLUTO_TEST_GRAPHICS")) {
            if (!wcscmp(trial, L"trim")) trial_ = GraphicsTrial::Trim;
            if (!wcscmp(trial, L"light")) trial_ = GraphicsTrial::Light;
            if (!wcscmp(trial, L"warm")) trial_ = GraphicsTrial::Warm;
            if (!wcscmp(trial, L"standby")) trial_ = GraphicsTrial::Standby;
            // If Space hasn't been pressed yet, prepare hardware now. Deferring
            // startup here would charge the first photo or video for device setup.
            if (!wcscmp(trial, L"staged")) trial_ = prestart ? GraphicsTrial::Standby : GraphicsTrial::Staged;
        }
    }
    if (readOnlyPreview || trial_ == GraphicsTrial::Light || trial_ == GraphicsTrial::Warm ||
        trial_ == GraphicsTrial::Staged) return true;
    EnsureSurface(canvas_, canvasSurf_);
    LogDebug(L"host mem: canvas render target %.1f MB", PrivateMemoryMB());
    EnsureSurface(title_, titleSurf_);
    LogDebug(L"host mem: title render target %.1f MB", PrivateMemoryMB());
    return true;
}

void PreviewHost::Destroy() {
    ReleasePreviewCapture(hwnd_);
    CloseCurrent();
    if (aheadStop_) *aheadStop_ = true;
    ahead_.RequestStop();
    metadata_.RequestStop();
    gridSta_.RequestStop();
    workers_.RequestStop();
    sta_.RequestStop();
    assoc_.RequestStop();
    ahead_.Stop();
    metadata_.Stop();
    gridSta_.Stop();
    workers_.Stop();
    sta_.Stop();
    assoc_.Stop();
    if (assocNotify_) { SHChangeNotifyDeregister(assocNotify_); assocNotify_ = 0; }
    auto left = preview_temp::Retire();
    preview_temp::Clean(left);
    titleSurf_ = {};
    canvasSurf_ = {};
    infoSurf_ = {};
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    if (bgBrush_) DeleteObject(bgBrush_);
}

void PreviewHost::ApplyOnTop() {
    if (!hwnd_ || testMode_) return;
    bool top = onTop_ || fullscreen_;
    SetWindowPos(hwnd_, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    bool toolLook = onTop_ && !minimized_;   // a minimized window needs a taskbar button to come back
    LONG_PTR want = toolLook ? ((ex | WS_EX_TOOLWINDOW) & ~LONG_PTR(WS_EX_APPWINDOW)) : ((ex & ~LONG_PTR(WS_EX_TOOLWINDOW)) | WS_EX_APPWINDOW);
    if (want == ex) return;
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, want);
    // The taskbar only re-reads the style when a window is shown; tell it directly while we are visible.
    if (IsWindowVisible(hwnd_)) {
        ComPtr<ITaskbarList> tb;
        if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tb))) && SUCCEEDED(tb->HrInit())) {
            if (toolLook) tb->DeleteTab(hwnd_); else tb->AddTab(hwnd_);
        }
    }
}

void PreviewHost::Minimize() {
    if (!hwnd_ || testMode_) return;
    ReleasePreviewCapture(hwnd_);
    minimized_ = true;
    ApplyOnTop();                        // taskbar button first, so the window has somewhere to go
    ShowWindow(hwnd_, SW_MINIMIZE);
    HideOverlays();
    if (onVisibility) onVisibility(false);   // treated like hidden: Explorer gets the focus, Space shows it again
}

void PreviewHost::ToggleOnTop() {
    onTop_ = !onTop_;
    if (!testMode_) {   // tests never write the user's settings
        CfgSetInt(L"on_top", onTop_ ? 1 : 0);
        if (onSettingWritten) onSettingWritten();   // the resident re-reads it, so Settings shows the same choice
    }
    ApplyOnTop();
    SetStatusNote(onTop_ ? L"Stays on top" : L"Normal window (not on top)");
}

void PreviewHost::SetFollowSelection(bool enabled) {
    if (readOnlyPreview || !WritesSettings()) {
        CfgGiven(L"follow_selection", enabled ? L"1" : L"0");
        if (onFollowSelection) onFollowSelection(enabled);
    } else {
        CfgSetInt(L"follow_selection", enabled);
        if (onSettingWritten) onSettingWritten();
    }
    if (visible_) SetStatusNote(enabled ? L"Following Explorer selection" : L"Following Explorer selection is off");
}

void PreviewHost::ReloadSettings() {
    if (bool t = CfgBool(L"on_top", true); t != onTop_) { onTop_ = t; ApplyOnTop(); }
    if (bool k = CfgBool(L"keep_size", false); k != keepSize_) KeepSizeChanged(k);
    softwareRender_ = CfgBool(L"software_render", false);
    LoadTheme();
    CreateTextFormats();
    BOOL dark = theme_.dark;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    glassPx_ = -1;
    ApplyTitleGlass();
    UpdateTitleAccent();   // also after Windows' accent / "accent on title bars" changed (IsLookChange)
    titleSurf_ = {}; canvasSurf_ = {}; infoSurf_ = {}; phBmp_.Reset();
    SetMenuDarkMode(theme_.dark, hwnd_);
    if (cur_) { try { cur_->OnDeviceLost(); } catch (...) {} }
    for (auto& w : overlays_) if (auto o = w.lock()) o->Invalidate();
    InvalidateRect(hwnd_, nullptr, TRUE);
    InvalidateRect(title_, nullptr, FALSE);
    InvalidateRect(canvas_, nullptr, FALSE);
    if (info_) InvalidateRect(info_, nullptr, FALSE);
}

void PreviewHost::LoadTheme() {
    Theme th = ui::MakeTheme(AppUsesDark(), dw_.Get());
    theme_ = th;
    titleTheme_ = ui::MakeTheme(th.dark, dw_.Get(), true);
    if (bgBrush_) DeleteObject(bgBrush_);
    bgBrush_ = CreateSolidBrush(ToColorRef(theme_.bg));
}

// Subtle / Glass: the title bar shows the DWM backdrop (frame extended over its height only, so previewers' own windows and
// the canvas below stay exactly as they are).
void PreviewHost::ApplyTitleGlass() {
    if (!hwnd_) return;
    int px = int(kTitleDip * scale_ + .5f);
    if (px == glassPx_) return;
    glassPx_ = px;
    if (!ui::ApplyWindowLook(hwnd_, titleTheme_, px, false) && titleTheme_.backdrop) {
        titleTheme_ = theme_;   // DWM said no: an opaque title bar
        titleSurf_ = {};
    }
}

// With "Show accent colour on title bars" on, DWM paints the accent into the caption of the extended frame - only as tall as
// a standard caption, so behind our 48 px see-through title bar it showed as a band through the buttons. Like the
// windows with a standard title bar: the whole bar in the accent while active (opaque, DWM's caption set to the same colour),
// the material while inactive. Only where the title bar shows the material (solid title bars cover the caption already).
void PreviewHost::UpdateTitleAccent() {
    if (!hwnd_) return;
    UINT32 rgb = 0;
    bool accentEnabled = ui::AccentTitleBars(&rgb);
    wchar_t color[8]{};
    if (readOnlyPreview && GetEnvironmentVariableW(L"PLUTO_CAPTION_RGB", color, 8) == 6) {
        rgb = wcstoul(color, nullptr, 16) & 0xffffff;
        accentEnabled = true;
    }
    bool on = (active_ || testMode_) && accentEnabled && !theme_.highContrast;
    COLORREF accent = RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
    // Never leave the native half-height caption to pick its own tint
    // behind an isolated or inactive custom title.
    COLORREF cap = on ? accent : (readOnlyPreview || accentEnabled || !titleTheme_.backdrop)
        ? ToColorRef(theme_.bg) : 0xFFFFFFFF /*DWMWA_COLOR_DEFAULT*/;
    DwmSetWindowAttribute(hwnd_, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof cap);
    COLORREF border = on ? accent : ToColorRef(ui::Mix(theme_.bg, theme_.text, theme_.dark ? 0.16f : 0.14f));
    DwmSetWindowAttribute(hwnd_, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof border);
    if (on) {
        barColor_ = D2D1::ColorF(rgb);
        float luma = 0.2126f * barColor_.r + 0.7152f * barColor_.g + 0.0722f * barColor_.b;
        barTheme_ = ui::MakeTheme(luma < 0.6f /*light text, as Windows does on dark accents*/, dw_.Get());
    }
    if (title_ && (on != barAccent_ || on || solidCaption_ != accentEnabled)) InvalidateRect(title_, nullptr, FALSE);
    solidCaption_ = accentEnabled;
    barAccent_ = on;
}

void PreviewHost::CreateTextFormats() {
    auto mk = [&](ComPtr<IDWriteTextFormat>& f, const wchar_t* fam, float size, DWRITE_FONT_WEIGHT w) {
        f.Reset();
        dw_->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
        if (f) {
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw_->CreateEllipsisTrimmingSign(f.Get(), &ell);
            f->SetTrimming(&tr, ell.Get());
        }
    };
    mk(fmtName_, theme_.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fmtStatus_, theme_.uiFont, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtButton_, theme_.uiFont, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtIcon_, theme_.iconFont, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtLoading_, theme_.uiFont, 12.f, DWRITE_FONT_WEIGHT_NORMAL);
    if (fmtIcon_) fmtIcon_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (fmtButton_) fmtButton_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (fmtLoading_) fmtLoading_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmtGrid_.Reset();   // made again on the next grid paint (font / theme may have changed)
    // Info panel: wrapping formats (values wrap inside their column; paths break anywhere).
    auto mkWrap = [&](ComPtr<IDWriteTextFormat>& f, const wchar_t* fam, float size, DWRITE_FONT_WEIGHT w, DWRITE_WORD_WRAPPING wrap) {
        f.Reset();
        dw_->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
        if (f) f->SetWordWrapping(wrap);
    };
    mkWrap(fmtInfoKey_, theme_.uiFont, ui::Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_WORD_WRAPPING_WRAP);
    mkWrap(fmtInfoVal_, theme_.uiFont, ui::Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    mkWrap(fmtInfoMono_, theme_.uiFont, ui::Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    mkWrap(fmtInfoHead_, theme_.uiFont, ui::Tok::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_WORD_WRAPPING_NO_WRAP);
}

// =============================================================== show / hide / open
std::wstring PreviewHost::CurrentPath() const {
    return index_ >= 0 && index_ < (int)items_.size() ? items_[index_] : std::wstring();
}

void PreviewHost::Show(const std::vector<std::wstring>& items, int index, HWND explorer, bool activate) {
    if (items.empty()) return;
    activateOnShow_ = activate;
    if (std::wstring was = visible_ && !items_.empty() ? CurrentPath() : std::wstring(); was != items[std::clamp(index, 0, int(items.size()) - 1)]) cameFrom_ = std::move(was);
    items_ = items;
    index_ = std::clamp(index, 0, (int)items_.size() - 1);
    explorer_ = explorer;
    subStack_.clear();
    if (gridMode_ || !grid_.empty()) { gridMode_ = false; GridRelease(); grid_.clear(); }   // a single file: no grid session
    ++trimEpoch_;
    KillTimer(hwnd_, TIMER_IDLE_TRIM);
    KillTimer(hwnd_, TIMER_GPU_DROP);
    mayStartFull_ = !visible_ && !pendingShow_ && !from_.on;
    startFull_ = false;
    OpenCurrent();
    if (activate && visible_ && IsIconic(hwnd_) && !ForegroundGestureActive()) {   // minimized: Space brings it back
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        if (!testMode_) ActivatePreview(hwnd_, explorer_);
    }
    if (!visible_ && !pendingShow_) {
        pendingShow_ = true;
        SetTimer(hwnd_, TIMER_SHOW, from_.on ? kLoadingTextMs : kShowWaitMs, nullptr);
        // If the previewer already knows its size / is ready synchronously, show right away.
        if ((contentSize_.cx && !from_.on) || CurrentReady()) ShowNow();
    }
}

void PreviewHost::UpdateItems(const std::vector<std::wstring>& items, int index) {
    std::wstring cur = CurrentPath();
    if (items.empty() || !grid_.empty()) return;   // a grid session keeps its own item list
    // A full Explorer answer may arrive after the user has moved again.
    // Anchor to the file actually being shown, never a stale numeric index.
    if (index < 0 || index >= int(items.size()) || _wcsicmp(items[index].c_str(), cur.c_str())) {
        auto it = std::find_if(items.begin(), items.end(), [&](const auto& p) { return !_wcsicmp(p.c_str(), cur.c_str()); });
        if (it == items.end()) return;
        index = int(it - items.begin());
    }
    items_ = items;
    index_ = index;
    InvalidateRect(title_, nullptr, FALSE);
    ReadAhead();
}

void PreviewHost::Raise() {
    if (!visible_ || testMode_ || ForegroundGestureActive()) return;
    SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ActivatePreview(hwnd_, explorer_);
}

void PreviewHost::Hide() {
    ReleasePreviewCapture(hwnd_);
    ui::Flyout::CloseAll();
    KillTimer(hwnd_, TIMER_SHOW);
    KillTimer(hwnd_, TIMER_LOADING);
    bool was = visible_ || pendingShow_;
    if (visible_) SaveSpot();   // "where I left it": before full screen is undone below
    pendingShow_ = false;
    HideOverlays();
    KillTimer(hwnd_, TIMER_OVERLAY);
    ui::KillFrameTimer(hwnd_, TIMER_OVERLAY_FRAME);
    overlayTimer_ = false;
    CloseCurrent();
    KillTimer(hwnd_, TIMER_THUMB);
    phWic_.Reset(); phBmp_.Reset();
    phShow_ = false;
    ++thumbGen_;
    gridMode_ = false;   // the grid's thumbnails go with the window
    GridRelease();
    grid_.clear();
    grid_.shrink_to_fit();
    fullscreen_ = refit_ = mayStartFull_ = startFull_ = false;
    from_ = {};
    hold_ = {};
    KillTimer(hwnd_, kTimerHold);
    ForgetAhead();
    ++session_;
    textView_ = {};
    ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
    userSized_ = sizing_ = false;
    subStack_.clear();
    if (was) SetTimer(hwnd_, TIMER_IDLE_TRIM, std::clamp(CfgInt(L"trim_delay", kIdleTrimMs / 1000), 5, 600) * 1000, nullptr);
    if (was && onVisibility) onVisibility(false);
}

void PreviewHost::IdleTrim(bool dropGpu) {
    const double t0 = NowMs();
    const unsigned epoch = ++trimEpoch_;
    const bool cold = dropGpu || !KeepReady() || !MemoryNow().roomy;
    // Keep the current path, but release the potentially very large folder
    // and sequence listings after close. Protected navigation still uses
    // the hidden host. Never touch a new selection from the deferred job.
    if (!IsVisible() && !cur_ && !selectionPending_ && subStack_.empty() &&
        !(selectionInUse && selectionInUse())) {
        if (items_.size() > 1 || items_.capacity() > 64 || seq_) {
            auto path = CurrentPath();
            auto old = std::make_shared<std::vector<std::wstring>>();
            items_.swap(*old);
            index_ = 0;
            if (!path.empty()) items_.push_back(std::move(path));
            workers_.Push([old, frames = std::move(seq_)] {});
        }
        info_s_.clear();
        infoHits_.clear();
        infoHover_ = infoSel_ = -1;
    }
    // Snapshot *before* queuing. The worker may run after the next Show.
    if (subStack_.empty()) {
        auto old = std::make_shared<preview_temp::Batch>(preview_temp::Retire());
        if (!old->empty()) workers_.Push([old] { preview_temp::Clean(*old); });
    }
    if (cold) ResetOpenApps();
    const auto size = canvasSurf_.rt ? canvasSurf_.rt->GetPixelSize() : D2D1_SIZE_U{};
    // A large hardware upload pool can stay committed until the device dies.
    // Prepare a small replacement away from the UI only after a costly session.
    // Small views, minimized windows and short gaps keep their warm surfaces.
    const bool automatic = trial_ == GraphicsTrial::None && !readOnlyPreview && !softwareRender_ &&
        !cold && !IsVisible() && !cur_ && !selectionPending_ && !gridMode_ && !IsIconic(hwnd_) &&
        !(selectionInUse && selectionInUse()) && ReadyMode() == Ready::Auto && titleSurf_.dc &&
        (!lastStandby_ || GetTickCount64() - lastStandby_ >= 60000);
    const bool swap = automatic || trial_ == GraphicsTrial::Standby || trial_ == GraphicsTrial::Staged;
    const bool high = (automatic || trial_ != GraphicsTrial::None) && ReadyMode() == Ready::Auto &&
                      PrivateMemoryMB() > (automatic ? 160. : 112.);
    const bool reset = cold || (high && !swap) || uint64_t(size.width) * size.height >= 8000000;
    if (trial_ == GraphicsTrial::Warm || swap) {
        ++deviceCycle_;
        warming_ = false;
        warmed_.Reset();
    }
    ComPtr<ID2D1Device> dev;
    if (canvasSurf_.dc) canvasSurf_.dc->GetDevice(&dev);
    else if (titleSurf_.dc) titleSurf_.dc->GetDevice(&dev);
    // Keep just the small title target warm on a roomy PC. The large
    // canvas and all content surfaces go away at every trim.
    if (reset) titleSurf_ = {};
    canvasSurf_ = {};
    infoSurf_ = {};
    phBmp_.Reset();
    if (dev) {
        dev->ClearResources(0);
        ComPtr<ID2D1Device2> dev2;
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIDevice3> dx3;
        if (SUCCEEDED(dev.As(&dev2)) && SUCCEEDED(dev2->GetDxgiDevice(&dx)) && SUCCEEDED(dx.As(&dx3))) dx3->Trim();
        dev.Reset();
    }
    // The GPU driver keeps its upload / staging pools for as long as the D3D device lives (~45 MB after one
    // photo), and Trim() doesn't return them. Nothing is open now, so start over with a fresh factory: its new
    // device is small, and creating it costs a few ms on the next paint, not on Space.
    if (reset && !softwareRender_) {
        ComPtr<ID2D1Factory1> fresh;
        D2D1_FACTORY_OPTIONS fo{};
        if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo,
                                        reinterpret_cast<void**>(fresh.GetAddressOf()))))
            d2d_ = fresh;
    }
    if (swap && high && !reset && !lightTarget_ && !softwareRender_ && titleSurf_.rt)
        PrepareNextDevice(true);
    // Release memory on a worker. Skip each optional stage if a new preview
    // has arrived. Never enumerate process heaps while codecs can unload.
    workers_.Push([this, epoch] {
        if (trimEpoch_ != epoch) return;
        const double start = NowMs();
        CoFreeUnusedLibrariesEx(0, 0);
        if (trimEpoch_ != epoch) return;
        HEAP_OPTIMIZE_RESOURCES_INFORMATION ho{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
        HeapSetInformation(nullptr, HeapOptimizeResources, &ho, sizeof ho);
        LogDebug(L"idle background trim in %.1f ms", NowMs() - start);
    });
    if (dropGpu) Log(L"idle: graphics device released");
    else SetTimer(hwnd_, TIMER_GPU_DROP, 105000, nullptr);
    Log(L"idle trim in %.1f ms", NowMs() - t0);
}

void PreviewHost::ShowNow() {
    KillTimer(hwnd_, TIMER_SHOW);
    if (!pendingShow_) return;
    const double showStart = bench ? NowMs() : 0;
    pendingShow_ = false;
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);   // hidden while minimized: open normal-sized
    if (IsZoomed(hwnd_)) SetWindowLongPtrW(hwnd_, GWL_STYLE, GetWindowLongPtrW(hwnd_, GWL_STYLE) & ~LONG_PTR(WS_MAXIMIZE));   // or closed while maximized
    const Stance from = from_;
    userSized_ = userSized_ || from.sized;
    if (from.on) startFull_ = from.full;
    RECT r = FitRect();
    if (startFull_) {   // "Open videos in full screen"
        startFull_ = false;
        fullscreen_ = true;
        preFullscreen_ = r;
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
        r = mi.rcMonitor;
    }
    UINT flags = SWP_SHOWWINDOW | SWP_FRAMECHANGED | SWP_NOACTIVATE;
    BOOL cloak = TRUE;
    if (from.on) DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &cloak, sizeof cloak);
    // Not on top: NOTOPMOST still puts it above the other normal windows (Explorer) when it opens.
    SetWindowPos(hwnd_, testMode_ ? HWND_TOP : onTop_ || fullscreen_ ? HWND_TOPMOST : HWND_NOTOPMOST, r.left, r.top, r.right - r.left,
                 r.bottom - r.top, flags);
    visible_ = true;
    from_ = {};
    if (!from.on && !testMode_ && activateOnShow_) ActivatePreview(hwnd_, explorer_);
    UpdateContentVisibility();
    if (from.on) {   // drawn before anyone sees it, over the window it takes over from
        if (from.zoomed) ShowWindow(hwnd_, activateOnShow_ ? SW_MAXIMIZE : SW_SHOWNOACTIVATE);
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        BOOL off = FALSE;
        DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &off, sizeof off);
        if (!testMode_ && activateOnShow_) ActivatePreview(hwnd_, from.window);
    }
    RepositionOverlays();
    PokeOverlays();
    if (bench) {
        bench->showAt = showStart - openT0_;
        bench->showDuration = NowMs() - showStart;
    }
    if (onVisibility) onVisibility(true);
}

// ---- window position
bool PreviewHost::RememberPos() const { return ToLower(CfgStr(L"window.pos", L"center")) == L"remember"; }

bool PreviewHost::RememberedSpot(POINT* c) const {
    if (spotSet_) { *c = spot_; return true; }
    std::wstring x = CfgStr(L"window.x", L""), y = CfgStr(L"window.y", L"");
    if (x.empty() || y.empty()) return false;
    *c = POINT{CfgInt(L"window.x", 0), CfgInt(L"window.y", 0)};
    return true;
}

void PreviewHost::SaveSpot(bool force) {
    if (!hwnd_ || fullscreen_ || IsZoomed(hwnd_) || IsIconic(hwnd_) || (!force && !RememberPos())) return;
    RECT r; GetWindowRect(hwnd_, &r);
    POINT c{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    POINT old{};
    if (RememberedSpot(&old) && old.x == c.x && old.y == c.y) return;
    spot_ = c;
    spotSet_ = true;
    Log(L"window: remembered spot %ld,%ld", c.x, c.y);
    if (WritesSettings()) { CfgSetInt(L"window.x", c.x); CfgSetInt(L"window.y", c.y); }
}

void PreviewHost::CenterNow() {
    if (!visible_ || fullscreen_) return;
    if (IsZoomed(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
    RECT r; GetWindowRect(hwnd_, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    const RECT& wa = mi.rcWork;
    int x = wa.left + (wa.right - wa.left - w) / 2, y = wa.top + (wa.bottom - wa.top - h) / 2;
    SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    Log(L"window: centred at %d,%d %dx%d", x, y, w, h);
    if (RememberPos()) SaveSpot(true);
    SetStatusNote(L"Window centred");
}

// ---- window size
bool PreviewHost::WritesSettings() const {   // tests keep the choice in memory, unless they brought their own pluto.ini
    return !testMode_ || GetEnvironmentVariableW(L"PLUTO_TEST_WRITE_SETTINGS", nullptr, 0) > 0;
}

bool PreviewHost::KeptSize(SIZE* dip) const {
    const SIZE s = keptDip_.cx ? keptDip_ : SIZE{CfgInt(L"window.w", 0), CfgInt(L"window.h", 0)};
    if (s.cx < 360 || s.cy < 240 || s.cx > 20000 || s.cy > 20000) return false;   // none yet, or a damaged entry
    *dip = s;
    return true;
}

void PreviewHost::SaveSize() {
    if (!hwnd_ || fullscreen_ || IsZoomed(hwnd_) || IsIconic(hwnd_)) return;
    RECT r; GetWindowRect(hwnd_, &r);
    const SIZE s{std::max(360L, std::lround((r.right - r.left) / scale_ - InfoWidthDip())), std::max(240L, std::lround((r.bottom - r.top) / scale_))};
    SIZE old{};
    if (KeptSize(&old) && old.cx == s.cx && old.cy == s.cy) return;
    keptDip_ = s;
    Log(L"window: remembered size %ldx%ld", s.cx, s.cy);
    if (WritesSettings()) { CfgSetInt(L"window.w", s.cx); CfgSetInt(L"window.h", s.cy); }
}

void PreviewHost::Refit() {
    if (!visible_ || IsZoomed(hwnd_) || IsIconic(hwnd_)) return;
    if (fullscreen_) { refit_ = true; return; }
    const RECT r = FitRect(true);
    SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

void PreviewHost::KeepSizeChanged(bool on) {
    keepSize_ = on;
    if (on && visible_ && userSized_) { SaveSize(); return; }   // the size in front of the user is the one they chose
    if (!on) { keptDip_ = {}; userSized_ = false; }
    Refit();
}

void PreviewHost::ToggleKeepSize() {
    const bool on = !keepSize_;
    if (WritesSettings()) {
        CfgSetInt(L"keep_size", on);
        if (onSettingWritten) onSettingWritten();
    }
    KeepSizeChanged(on);
    SIZE s{};
    SetStatusNote(!on ? L"The window fits each file" : KeptSize(&s) ? L"Window size remembered" : L"Now resize the window to the size you want");
}

RECT PreviewHost::FitRect(bool again) {
    RECT cur{};
    const bool open = visible_ || from_.on;   // on screen already, as this window or as the one it takes over from
    if (fullscreen_) cur = preFullscreen_;
    else if (visible_) GetWindowRect(hwnd_, &cur);
    else if (from_.on) cur = from_.rect;
    HMONITOR mon = nullptr;
    POINT spot{};
    // "Where I left it": the remembered centre (on whichever monitor it is, or the nearest one if that monitor is gone).
    bool useSpot = !open && RememberPos() && RememberedSpot(&spot);
    if (visible_) mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    else if (from_.on) mon = MonitorFromRect(&cur, MONITOR_DEFAULTTONEAREST);
    else if (useSpot) mon = MonitorFromPoint(spot, MONITOR_DEFAULTTONEAREST);
    else if (explorer_ && IsWindow(explorer_)) mon = MonitorFromWindow(explorer_, MONITOR_DEFAULTTONEAREST);
    else { POINT p; GetCursorPos(&p); mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST); }
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static auto pGetDpi = (GetDpiForMonitorFn)GetProcAddress(LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "GetDpiForMonitor");
    if (pGetDpi) pGetDpi(mon, 0, &dx, &dy);
    float s = dx / 96.f;
    if (float t = TestScale(); t > 0) s = t;
    RECT work = mi.rcWork;
    int workW = work.right - work.left, workH = work.bottom - work.top;
    int title = int(kTitleDip * s + .5f), inset = int(kInsetDip * s + .5f);
    int maxW = int(workW * 0.88f), maxH = int(workH * 0.88f);
    int panel = int(InfoWidthDip() * s + .5f);   // the info panel adds to the window, the content keeps its size
    int w, h;

    SIZE kept{};
    const bool keep = keepSize_ && KeptSize(&kept);
    if (open && !from_.full && (userSized_ || (keep && !again))) return cur;
    if (keep) {
        maxW = workW; maxH = workH;
        w = std::max(int(kept.cx * s + .5f), int(360 * s)) + panel;
        h = std::max(int(kept.cy * s + .5f), int(240 * s));
    } else if (contentSize_.cx > 0 && contentSize_.cy > 0) {
        double cw = contentSize_.cx, ch = contentSize_.cy;
        double availW = maxW - 2.0 * inset - panel, availH = maxH - title - inset;
        double k = std::min({1.0, availW / cw, availH / ch});
        cw *= k; ch *= k;
        w = int(std::max(cw, 480.0 * s) + 2 * inset + panel + .5);
        h = int(std::max(ch, 320.0 * s) + title + inset + .5);
    } else {
        w = int(1000 * s) + panel; h = int(720 * s);
    }
    // Never cut off the title bar: small content still gets a window wide enough for the full
    // name + details + buttons (the extra space is plain background around the content).
    if (!keep) w = std::max(w, int(TitleMinWidthDip() * s + .5f));
    w = std::min(w, maxW); h = std::min(h, maxH);

    int cx, cy;
    if (open) { cx = (cur.left + cur.right) / 2; cy = (cur.top + cur.bottom) / 2; }
    else if (useSpot) { cx = spot.x; cy = spot.y; }
    else { cx = work.left + workW / 2; cy = work.top + workH / 2; }
    RECT r{cx - w / 2, cy - h / 2, cx - w / 2 + w, cy - h / 2 + h};
    // Always fully inside the work area (a remembered spot on a monitor that moved or went away included).
    if (r.left < work.left) OffsetRect(&r, work.left - r.left, 0);
    if (r.top < work.top) OffsetRect(&r, 0, work.top - r.top);
    if (r.right > work.right) OffsetRect(&r, work.right - r.right, 0);
    if (r.bottom > work.bottom) OffsetRect(&r, 0, work.bottom - r.bottom);
    if (!visible_)
        Log(L"window: open %s at %ld,%ld %ldx%ld (work %ld,%ld..%ld,%ld)", useSpot ? L"where it was left" : L"centred", r.left, r.top,
            r.right - r.left, r.bottom - r.top, work.left, work.top, work.right, work.bottom);
    return r;
}

// The process behind Explorer's thumbnails starts nothing new while a preview opens (core/thumb_server.cpp).
static void Opening(bool on) {
    if (auto* p = thumbs::PreviewOpening(ExeDir())) InterlockedExchange64(p, on ? LONG64(GetTickCount64()) : 0);
}

void PreviewHost::CloseCurrent() {
    KillTimer(hwnd_, TIMER_STEP);
    repeatSteps_ = 0;
    if (!live_.mine) ForgetReload();
    Opening(false);
    filedrag::Cancel(canvas_);
    filedrag::Cancel(title_);
    drawnMs_ = -1;
    ++selectionGen_;
    selectionPending_ = false;   // cancelled metadata can no longer finish this generation
    ++thumbGen_;
    ++infoGen_;
    ++seqGen_;
    KillTimer(hwnd_, TIMER_PREV);
    HideOverlays();
    if (cur_ && cur_->IsReady() && !live_.mine) {
        int at = -1;
        try { at = cur_->Place(); } catch (...) {}
        if (at >= 0) {
            if (readOnlyPreview) { book.seen = true; book.at = at; }
            else if (places::On()) places::Put(file_.path, at);
        }
    }
    if (cur_) {
        auto p = std::move(cur_);
        p->Cancel();
        try { p->Close(); } catch (...) {}
    }
    curName_.clear();
    if (content_ && contentShown_) { ShowWindow(content_, SW_HIDE); contentShown_ = false; }
    ShowWindow(canvas_, SW_SHOWNA);
}

void PreviewHost::OpenCurrent() {
    if (onSelectionStart) onSelectionStart();
    ui::Flyout::CloseAll();   // dropdowns belong to the file that is going away
    HoldPicture();
    CloseCurrent();
    if (aheadStop_ && CurrentPath() != aheadPath_) *aheadStop_ = true;   // another one than expected
    KillTimer(hwnd_, TIMER_THUMB);
    phShow_ = false;
    phBmp_.Reset();
    phWic_.Reset();
    seq_.reset();
    editor_ = nullptr;
    cands_.clear();
    contentSize_ = {};
    readyMs_ = -1;
    openT0_ = NowMs();
    if (bench) *bench = {};
    Opening(true);
    status_.clear();
    previewIssue_ = PreviewIssue::None;
    LoadSelection(false);
    SetTimer(hwnd_, TIMER_LOADING, kLoadingTextMs, nullptr);
    Invalidate();
}

void PreviewHost::LoadSelection(bool grid) {
    const UINT gen = ++selectionGen_;
    FileInfo initial{};
    initial.path = CurrentPath();
    if ((trial_ == GraphicsTrial::Light || trial_ == GraphicsTrial::Warm || trial_ == GraphicsTrial::Staged) &&
        (lightTarget_ || (!canvasSurf_.rt && !titleSurf_.rt && !softwareRender_ && ReadyMode() == Ready::Auto))) {
        const auto dot = initial.path.find_last_of(L".\\/");
        const auto ext = dot != std::wstring::npos && initial.path[dot] == L'.' && initial.path.size() - dot <= 10
            ? ToLower(initial.path.substr(dot + 1)) : std::wstring{};
        // While the device is starting, rapid navigation to another table or
        // text view can reuse the existing CPU target. Starting a second
        // device on the UI thread here stalls the second selection.
        const bool reuse = trial_ == GraphicsTrial::Staged && lightTarget_ && warming_ &&
            ExtIn(ext, {L"xlsx", L"xlsm", L"xltx", L"xltm", L"xlsb", L"xls", L"xlt", L"ods", L"ots",
                        L"msg", L"eml", L"rtf", L"vcf", L"contact", L"tsv", L"pdf"});
        const bool simple = !warmed_ && !grid && (reuse ||
            ExtIn(ext, {L"txt", L"log", L"csv", L"zip", L"json", L"geojson", L"md"}));
        if (lightTarget_ && !simple) {
            titleSurf_ = {}; canvasSurf_ = {}; infoSurf_ = {}; phBmp_.Reset();
            live_.old.Reset();
            if (warmed_) d2d_ = std::move(warmed_);
        }
        lightTarget_ = simple;
        // After the first hardware selection, retain the primed standby
        // factory on subsequent reopens even when there is no canvas yet.
        if (!simple && trial_ == GraphicsTrial::Staged) trial_ = GraphicsTrial::Standby;
    }
    const auto slash = initial.path.find_last_of(L"\\/");
    initial.name = initial.path.substr(slash == std::wstring::npos ? 0 : slash + 1);
    if (initial.name.empty()) initial.name = initial.path;
    file_ = initial;
    selectionPending_ = true;
    isolated_ = false;
    openWith_.clear();
    fileTypeName_.clear();
    if (!metadata_.Started()) metadata_.Start(2, false, L"pluto-selection");
    const bool simulateSlowRead = testMode_ && !testSlowMetadataName_.empty() && initial.name == testSlowMetadataName_;
    previewIssue_ = refused_;
    metadata_.Push([this, gen, initial, grid, simulateSlowRead, refused = refused_ != PreviewIssue::None]() mutable {
        if (gen != selectionGen_) return;
        if (simulateSlowRead) Sleep(900); // an uncancellable provider call on a worker
        if (gen != selectionGen_) return;
        const auto path = initial.path;
        if (!grid && !refused && needsIsolation && needsIsolation(path)) {
            Post([this, gen, path] {
                if (gen != selectionGen_) return;
                selectionPending_ = false;
                isolated_ = true;
                if (onIsolate) onIsolate(path, !activateOnShow_, false);
                // With lazy startup a protected first selection never draws
                // in this host. Prime an empty target while the other process
                // owns the view, without reading any of its content here.
                if (!canvasSurf_.rt && !titleSurf_.rt && !cur_ &&
                    (trial_ == GraphicsTrial::Staged || trial_ == GraphicsTrial::Standby))
                    PrepareNextDevice(!lightTarget_);
            });
            return;
        }
        if (gen != selectionGen_) return;
        const DWORD error = MakeFileInfo(path, initial) ? ERROR_SUCCESS : GetLastError();
        if (gen != selectionGen_) return;
        if (error && !refused) Log(L"preview: metadata lookup failed (Windows error %lu)", error);
        if (!error && !grid && !refused && gen == selectionGen_) ProbeAmbiguousType(initial);
        Post([this, gen, f = std::move(initial), grid, error]() mutable {
            if (gen != selectionGen_) return;
            selectionPending_ = false;
            file_ = std::move(f);
            if (error == ERROR_ACCESS_DENIED && previewIssue_ == PreviewIssue::None) previewIssue_ = PreviewIssue::AccessDenied;
            if (!readOnlyPreview) AssocQueue().Push([this, gen, epoch = assocEpoch_, f = file_] {
                if (gen != selectionGen_) return;
                auto name = FriendlyAppFor(f);
                Post([this, gen, epoch, name] {
                    if (gen == selectionGen_ && epoch == assocEpoch_) { openWith_ = name; Invalidate(); }
                });
            });
            if (grid) {
                EnumOpenAppsAsync();
                RebuildInfo();
                Invalidate();
            } else OpenResolved();
        });
    }, true);
}

bool PreviewHost::CanSwitchTextView() const {
    bool text = false, rendered = false;
    for (auto* d : cands_) {
        if (!wcscmp(d->name, L"docs.text")) text = true;
        if (!wcscmp(d->name, L"docs.markdown") || !wcscmp(d->name, L"docs.csv")) rendered = true;
    }
    return text && rendered;
}

void PreviewHost::OpenResolved() {
    if (live_.reloading && !file_.attrs && RetryReload()) return;   // just being replaced
    bool metadataOnly = !file_.attrs || OnlineOnly(file_) || KeptClosed(previewIssue_);
    cands_ = FindPreviewers(file_, metadataOnly);
    // Use only registered, enabled viewers for this selection, including in the protected host.
    if (textView_.path != file_.path || !CanSwitchTextView()) textView_ = {};
    if (textView_.source) {
        auto text = std::find_if(cands_.begin(), cands_.end(), [](auto* d) { return !wcscmp(d->name, L"docs.text"); });
        if (text != cands_.end()) std::rotate(cands_.begin(), text, text + 1);
    }
    candIdx_ = 0;
    // An empty image has no pixels or thumbnail. Avoid dispatching it to a
    // shell extension or starting a media engine to find that out.
    if (!metadataOnly && !file_.isDir && !file_.size && PictureNext()) {
        metadataOnly = true;
        previewIssue_ = PreviewIssue::Empty;
        cands_ = FindPreviewers(file_, true);
    }
    contentSize_ = {};
    status_.clear();
    editor_ = metadataOnly || file_.ext == L"gseq" ? nullptr : FindEditor(file_);
    if (!metadataOnly && !readOnlyPreview) {
        // A short archive decode can overlap device startup. For text,
        // starting graphics here delayed first paint in the cold test.
        if (lightTarget_ && trial_ == GraphicsTrial::Staged && file_.ext == L"zip")
            PrepareNextDevice();
        DetectSequenceAsync();
        if (!live_.reloading) FetchPlaceholder();
    }
    // Info panel: new file, start at the top; the shell type name comes from the STA (it may touch the registry).
    infoSel_ = infoHover_ = -1;
    infoScroll_ = 0;
    fileTypeName_.clear();
    if (infoOpen_) {
        UINT gen = ++infoGen_;
        std::wstring p = file_.path;
        sta_.Push([this, gen, p] {
            if (gen != infoGen_) return;
            std::wstring t = ShellTypeName(p);
            Post([this, gen, t] { if (gen == infoGen_) { fileTypeName_ = t; RebuildInfo(); } });
        });
    }
    RebuildInfo();
    SetTimer(hwnd_, TIMER_LOADING, kLoadingTextMs, nullptr);
    InvalidateRect(title_, nullptr, FALSE);
    InvalidateRect(canvas_, nullptr, FALSE);
    StartCandidate();
}

void PreviewHost::StartCandidate() {
    if (candIdx_ >= cands_.size()) return;
    const PreviewerDesc* d = cands_[candIdx_];
    if (std::exchange(mayStartFull_, false) && d->category && !wcscmp(d->category, L"Video") && CfgBool(L"fullscreen_video", false)) {
        if (visible_) ToggleFullscreen(); else startFull_ = true;
    }
    ++serial_;
    curName_ = d->name;
    Log(L"open %s with %s", file_.path.c_str(), d->name);
    SetCrashFile(file_.path);
    try {
        cur_ = d->create(*this);
        if (cur_) cur_->Open(file_);
        else Fail(L"factory returned null");
    } catch (const std::exception& e) {
        Fail(Utf8ToWide(e.what()));
    } catch (...) {
        Fail(L"exception in Open");
    }
}

void PreviewHost::FetchPlaceholder() {
    // never an icon (the generic file-type icon flashing before every preview while arrowing is what users
    // noticed). A delayed cache hit is still useful for a slow model or photo.
    // Never show it over final content or after changing the selection.
    KillTimer(hwnd_, TIMER_THUMB);
    phWic_.Reset(); phBmp_.Reset();
    phDecided_ = phShow_ = false;
    UINT gen = ++thumbGen_;
    if (file_.isDir || file_.path.empty() || OnlineOnly(file_) || (file_.attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        phDecided_ = true;
        return;
    }
    std::wstring path = file_.path;
    int px = int(512 * scale_);
    sta_.Push([this, gen, path, px] {
        if (gen != thumbGen_ || MemoryNow().tight || path.size() < 3 || path[1] != L':' ||
            GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) return;
        ComPtr<IWICBitmap> bmp;
        // INCACHEONLY: never run a thumbnail extractor here - the real previewer is doing the heavy work.
        HRESULT hr = GetShellImage(path, px, SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY | SIIGBF_BIGGERSIZEOK, &bmp);
        if (FAILED(hr) || gen != thumbGen_) return;
        Post([this, gen, bmp] {
            if (gen != thumbGen_ || CurrentReady() || !IsVisible()) return;
            phWic_ = bmp;
            phBmp_.Reset();
            if (phDecided_) { phShow_ = true; ReleasePicture(); Invalidate(); }
        });
    });
    SetTimer(hwnd_, TIMER_THUMB, kThumbDecideMs, nullptr);
}

void PreviewHost::PreviewPath(const std::wstring& path) {
    if (path.empty()) return;
    subStack_.push_back({items_, index_, file_.name});
    items_ = {path};
    index_ = 0;
    OpenCurrent();
}

bool PreviewHost::PopSub() {
    if (subStack_.empty()) return false;
    SubFrame f = std::move(subStack_.back());
    subStack_.pop_back();
    items_ = std::move(f.items);
    index_ = f.index;
    OpenCurrent();
    return true;
}

std::wstring PreviewHost::DisplayName() const {
    auto clean = [](const std::wstring& s) {   // sequence lists show as "shot_[0001-0240].exr"
        return s.size() > 5 && _wcsicmp(s.c_str() + s.size() - 5, L".gseq") == 0 ? s.substr(0, s.size() - 5) : s;
    };
    if (gridMode_ && gridSel_ >= 0 && gridSel_ < int(grid_.size()))
        return clean(grid_[gridSel_].name);
    std::wstring n;
    for (auto& f : subStack_) n += clean(f.name) + L"  \u203A  ";
    return n + clean(file_.name);
}

void PreviewHost::DetectSequenceAsync() {
    seq_.reset();
    UINT gen = ++seqGen_;
    if (file_.isDir || !LooksLikeFrame(file_.path)) return;
    std::wstring path = file_.path;
    workers_.Push([this, gen, path] {
        if (gen != seqGen_) return;
        auto s = DetectSequence(path);
        if (!s || gen != seqGen_) return;
        Post([this, gen, s] {
            if (gen != seqGen_) return;
            seq_ = s;
            Log(L"sequence: %s, %d frames", s->Range().c_str(), s->count);
            if (scriptOut) scriptOut(L"sequence: " + SequenceLabel());
            InvalidateRect(title_, nullptr, FALSE);
        });
    });
}

std::wstring PreviewHost::SequenceLabel() const {
    if (!seq_) return L"";
    std::wstring s = L"Play " + std::to_wstring(seq_->count) + L" frames";
    if (seq_->missing > 0) s += L" (" + std::to_wstring(seq_->missing) + L" missing)";
    return s;
}

void PreviewHost::ResumeSelection(int delta) {
    if (items_.empty()) return;
    int next = std::clamp(index_ + delta, 0, int(items_.size()) - 1);
    bool moved = next != index_;
    Show(items_, next, explorer_, true);
    if (moved && onNavigate) onNavigate(explorer_, CurrentPath());
}

void PreviewHost::Navigate(int delta, bool repeat) {
    if (readOnlyPreview && !onStep) return;
    // Keep the destination, even when a large file is still being decoded.
    // An isolated viewer has to hand a relative move to another process.
    // Collapse keys already in the input queue before that handoff. A key-up
    // queues a flush. A held key goes out on the first timer tick.
    const bool handoff = readOnlyPreview && repeatKey_;
    if (handoff || repeat || repeatSteps_) {
        auto [at, count] = Position();
        // A reverse tap can arrive while the previous arrow is still being
        // staged. Clamp against the requested cursor, not the old title.
        if (readOnlyPreview && requestedPlace_ >= 0) at = requestedPlace_ + 1;
        if (count > 1) delta = std::clamp(repeatSteps_ + delta, 1 - at, count - at);
        const double left = repeat && !CurrentReady() ? 95 - (NowMs() - openT0_) : 0;
        if (delta && std::abs(delta) < kMaxStepBatch && (handoff || left > 0)) {
            const UINT delay = UINT(std::clamp(left, 0.0, 48.0)) + 1;
            if (repeatSteps_ || SetTimer(hwnd_, TIMER_STEP, delay, nullptr)) {
                repeatSteps_ = delta;
                return;
            }
        }
        KillTimer(hwnd_, TIMER_STEP);
        repeatSteps_ = 0;
    }
    if (delta) CommitStep(delta);
}

void PreviewHost::FinishRepeat() {
    KillTimer(hwnd_, TIMER_STEP);
    const int delta = repeatSteps_;
    repeatSteps_ = 0;
    if (delta) CommitStep(delta);
}

void PreviewHost::CommitStep(int delta) {
    if (readOnlyPreview) {
        if (places_ > 1)
            requestedPlace_ = std::clamp((requestedPlace_ < 0 ? place_ : requestedPlace_) + delta, 0, places_ - 1);
        if (onStep) onStep(delta);
        return;
    }
    if (items_.size() < 2) return;
    int ni = std::clamp(index_ + delta, 0, (int)items_.size() - 1);
    if (ni == index_) return;
    // Keep key repeat on the host if the old viewer destroys its focused
    // child window. A selection following Explorer must never take focus.
    if (GetForegroundWindow() == hwnd_ && IsChild(hwnd_, GetFocus())) SetFocus(hwnd_);
    cameFrom_ = CurrentPath();
    dir_ = delta < 0 ? -1 : 1;
    index_ = ni;
    OpenCurrent();
    // Trial only. Use just the extension already present in the selection.
    // No attribute reads, decoding or access to a neighboring file. Do not
    // speculate in ordinary builds until a latency win has been demonstrated.
    const int ahead = ni + delta;
    if (testMode_ && !repeatKey_ && ahead >= 0 && ahead < int(items_.size()) &&
        !readOnlyPreview && _wgetenv(L"PLUTO_TEST_WARM_ASSOC")) {
        const auto& next = items_[ahead];
        const auto dot = next.find_last_of(L".\\/");
        if (next.size() > 3 && next[1] == L':' && dot != std::wstring::npos &&
            next[dot] == L'.' && next.size() - dot <= 16) {
            const UINT gen = selectionGen_;
            AssocQueue().Push([this, gen, root = next.substr(0, 3), ext = ToLower(next.substr(dot + 1))] {
                if (gen != selectionGen_ || !MemoryNow().roomy || OnConstrainedPower() || thumbs::CpuBusy() ||
                    GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return;
                FileInfo hint;
                hint.ext = ext;
                if (gen == selectionGen_) FriendlyAppFor(hint);
            });
        }
    }
    // Not inside a grid session: selecting one file in Explorer would throw away the user's multi-selection.
    if (onNavigate && subStack_.empty() && grid_.empty()) onNavigate(explorer_, CurrentPath());
}

void PreviewHost::ToggleFullscreen() {
    if (!fullscreen_) {
        GetWindowRect(hwnd_, &preFullscreen_);
        refit_ = false;
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        fullscreen_ = true;
        RECT r = mi.rcMonitor;
        SetWindowPos(hwnd_, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
    } else {
        // The monitor it was on may be gone.
        const bool lost = !MonitorFromRect(&preFullscreen_, MONITOR_DEFAULTTONULL);
        RECT r = (std::exchange(refit_, false) || lost) && !IsZoomed(hwnd_) ? FitRect(true) : preFullscreen_;
        fullscreen_ = false;
        SetWindowPos(hwnd_, testMode_ ? HWND_TOP : onTop_ ? HWND_TOPMOST : HWND_NOTOPMOST, r.left, r.top, r.right - r.left,
                     r.bottom - r.top, SWP_FRAMECHANGED);
    }
    Layout();
}

// =============================================================== IHost
HWND PreviewHost::ContentWindow() { return content_; }

RECT PreviewHost::ContentRectPx() {
    RECT r{}; GetClientRect(content_, &r);
    return r;
}

void PreviewHost::Invalidate() {
    if (canvas_) InvalidateRect(canvas_, nullptr, FALSE);
}

void PreviewHost::Post(std::function<void()> fn) {
    bool notify;
    {
        std::lock_guard<std::mutex> lk(postMx_);
        posts_.push_back(std::move(fn));
        notify = !postPending_;
        postPending_ = true;
    }
    if (notify) PostMessageW(hwnd_, WM_HOST_RUN, 0, 0);
}

void PreviewHost::DrainPosts() {
    std::deque<std::function<void()>> q;
    {
        std::lock_guard<std::mutex> lk(postMx_);
        q.swap(posts_);
        postPending_ = false;
    }
    for (auto& f : q) {
        try { f(); } catch (...) { Log(L"posted callback threw"); }
    }
}

void PreviewHost::SetContentSize(int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (contentSize_.cx == w && contentSize_.cy == h) return;
    contentSize_ = {w, h};
    if (pendingShow_) { if (!from_.on) ShowNow(); }   // taking over: when it can be drawn
    else if (live_.reloading || textView_.switching) return;      // the same file, saved again: the window stays as it is
    else if (fullscreen_) refit_ = true;   // another file or size: fitted when the window comes back
    else if (visible_ && !userSized_ && !IsZoomed(hwnd_)) {
        if (hold_.on && PictureNext()) { hold_.fit = true; return; }   // window and picture change together
        ReleasePicture();
        RECT r = FitRect();
        SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void PreviewHost::SetStatus(const std::wstring& text) {
    status_ = text;
    InvalidateRect(title_, nullptr, FALSE);
    // SetContentSize owns geometry. Late status and association changes only repaint.
}

float PreviewHost::TitleMinWidthDip() {
    // Mirrors PaintTitle's layout: 14 left pad, name, 12 gap, status, 12, position pill, 12,
    // Open button, 8, three 46-DIP caption buttons, plus a little breathing room.
    auto measure = [&](const std::wstring& s, float size, DWRITE_FONT_WEIGHT wt) -> float {
        if (s.empty()) return 0;
        ComPtr<IDWriteTextFormat> f;
        dw_->CreateTextFormat(theme_.uiFont, nullptr, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
        ComPtr<IDWriteTextLayout> tl;
        if (!f || FAILED(dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), f.Get(), 10000.f, 100.f, &tl))) return 0;
        DWRITE_TEXT_METRICS m{};
        tl->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    };
    using namespace ui::Tok;
    float w = S4 + std::min(320.f, measure(DisplayName(), Body, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 2;
    if (!status_.empty() && CfgBool(L"title_details", true)) {
        w += S3 + measure(status_, Caption, DWRITE_FONT_WEIGHT_NORMAL);
        // Players add " · Paused" later; the window doesn't re-fit after opening, so keep room for it now.
        if (candIdx_ < cands_.size() && cands_[candIdx_]->category && status_.find(L"Paused") == std::wstring::npos &&
            (!wcscmp(cands_[candIdx_]->category, L"Video") || !wcscmp(cands_[candIdx_]->category, L"Audio")))
            w += measure(L" · Paused", Caption, DWRITE_FONT_WEIGHT_NORMAL);
    }
    if (const auto [at, of] = Position(); of > 1) w += S3 + measure(Format(gridMode_ ? L"Grid · %d of %d" : L"%d of %d", at, of), Caption, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 2 * S2 + 2;
    std::wstring openText = openWith_.empty() ? L"Open" : L"Open with " + openWith_;
    if (!readOnlyPreview) w += S3 + std::min(measure(openText, Body, DWRITE_FONT_WEIGHT_NORMAL) + 2 * S3, 280.f) + (HasOpenDropdown() ? kOpenChevronDip : 0.f);
    auto button = [&](const std::wstring& t) { return S2 + measure(t, Body, DWRITE_FONT_WEIGHT_NORMAL) + 2 * S3 + ui::Tok::Icon + S2 + 2; };
    if (editor_) w += button(L"Edit");
    if (seq_) w += button(SequenceLabel()) + S2;
    w += S2 + 4 * 46 + S4;   // more, minimize, full screen, close
    return w;
}

void PreviewHost::Fail(const std::wstring& reason) {
    Log(L"previewer %s failed for %s: %s", curName_.c_str(), file_.path.c_str(), reason.c_str());
    // One that lists this type couldn't show it: the card says so. Guesses at unknown types stay silent.
    if (previewIssue_ == PreviewIssue::None && candIdx_ < cands_.size() && cands_[candIdx_]->exts && !file_.ext.empty() && !file_.isDir &&
        (L" " + std::wstring(cands_[candIdx_]->exts) + L" ").find(L" " + file_.ext + L" ") != std::wstring::npos)
        previewIssue_ = file_.size ? PreviewIssue::NotShown : PreviewIssue::Empty;
    PostMessageW(hwnd_, WM_HOST_FAIL, serial_, 0);
}

void PreviewHost::Fail(const std::wstring& reason, PreviewIssue issue) {
    if (previewIssue_ == PreviewIssue::None || previewIssue_ == PreviewIssue::NotShown) previewIssue_ = issue;
    Fail(reason);
}

void PreviewHost::StartTimer(UINT ms) { SetTimer(hwnd_, TIMER_PREV, std::max<UINT>(ms, 1), nullptr); }
void PreviewHost::StopTimer() { KillTimer(hwnd_, TIMER_PREV); }

bool PreviewHost::HostKey(UINT vk) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    return HandleKey(vk, ctrl, shift, false);
}

void PreviewHost::OnPreviewerReady(Previewer* p) {
    if (!cur_ || p != cur_.get()) return;
    readyMs_ = NowMs() - openT0_;
    Opening(false);
    if (curName_ == L"core.info" || curName_ == L"files.info") {
        // A damaged text file can still be repaired as text.
        const bool text = editor_ && (previewIssue_ == PreviewIssue::NotShown || previewIssue_ == PreviewIssue::Empty) &&
                          (!wcscmp(editor_->name, L"edit.text") || !wcscmp(editor_->name, L"edit.markdown") || !wcscmp(editor_->name, L"edit.csv"));
        if ((previewIssue_ != PreviewIssue::None && !text) || !file_.attrs || OnlineOnly(file_)) editor_ = nullptr;
    } else previewIssue_ = PreviewIssue::None;
    Log(L"ready in %.1f ms (%s)", readyMs_, curName_.c_str());
    KillTimer(hwnd_, TIMER_LOADING);
    KillTimer(hwnd_, TIMER_THUMB);
    phDecided_ = true; phShow_ = false;
    phWic_.Reset(); phBmp_.Reset();
    UpdateContentVisibility();
    RebuildInfo();
    if (hold_.on && !pendingShow_) {
        if (!p->DrawsWithD2D()) ReleasePicture();
        else Post([this, serial = serial_] { if (serial == serial_) ReleasePicture(true); });   // the previewer may still be finishing SetReady
    }
    if (pendingShow_) ShowNow();
    RunPendingAction();   // a quick action waiting for this previewer (Load full scene)
    if (!live_.reloading) {
        const int at = readOnlyPreview ? std::exchange(book.at, -1) : p->Place() >= 0 ? places::Get(file_.path) : -1;
        if (at > 0) { try { p->GoToPlace(at); } catch (...) {} }
    }
    if (textView_.switching) {
        textView_.switching = false;
        if ((textView_.source && curName_ == L"docs.text") ||
            (!textView_.source && (curName_ == L"docs.markdown" || curName_ == L"docs.csv"))) {
            if (!textView_.restore.empty()) p->RestoreView(textView_.restore);
        }
    }
    ReloadDone();
    ui::Announce(hwnd_, status_.empty() ? DisplayName() : DisplayName() + L", " + status_);
    if (onReady) onReady();
    // A repeat waiting for a slow decode can now advance. Let this frame
    // finish first, even if the user has already pressed the arrow again.
    if (repeatSteps_) Post([this, serial = serial_] { if (serial == serial_ && repeatSteps_) FinishRepeat(); });
    ReadAhead();
    // Do not enumerate shell handlers or load all their icons for files
    // skipped during navigation. The dropdown also starts this on demand.
    if (!readOnlyPreview && !selectionPending_ && cur_ && cur_.get() == p) EnumOpenAppsAsync();
}

// =============================================================== overlays
std::shared_ptr<ui::Overlay> PreviewHost::CreateOverlay() {
    auto o = std::make_shared<ui::Overlay>(*this, hwnd_, lightTarget_);
    o->Reposition(ContentScreenRect(), scale_);
    overlays_.push_back(o);
    if (visible_ && !overlayTimer_) { SetTimer(hwnd_, TIMER_OVERLAY, 33, nullptr); overlayTimer_ = true; }
    return o;
}

RECT PreviewHost::ContentScreenRect() const {
    RECT r{};
    GetWindowRect(contentShown_ ? content_ : canvas_, &r);
    return r;
}

void PreviewHost::RepositionOverlays() {
    RECT c = ContentScreenRect();
    for (auto it = overlays_.begin(); it != overlays_.end();) {
        if (auto o = it->lock()) { o->Reposition(c, scale_); ++it; }
        else it = overlays_.erase(it);
    }
}

void PreviewHost::PokeOverlays() {
    for (auto& w : overlays_) if (auto o = w.lock()) o->Poke();
    if (visible_ && !overlayTimer_ && !overlays_.empty()) { SetTimer(hwnd_, TIMER_OVERLAY, 33, nullptr); overlayTimer_ = true; }
}

void PreviewHost::HideOverlays() {
    for (auto& w : overlays_) if (auto o = w.lock()) o->HideNow();
}

void PreviewHost::OverlayTick() {
    // Cursor poll: works over mpv's / preview handlers' child windows too, which don't tell us
    // about mouse movement. Any movement inside the window, title bar included, shows the overlays.
    POINT p;
    GetCursorPos(&p);
    if (p.x != lastCursor_.x || p.y != lastCursor_.y) {
        lastCursor_ = p;
        RECT c; GetWindowRect(hwnd_, &c);
        if (PtInRect(&c, p) && GetForegroundWindow() == hwnd_) {
            for (auto& w : overlays_) if (auto o = w.lock()) o->Poke();
        }
    }
    bool any = false, moving = false;
    for (auto it = overlays_.begin(); it != overlays_.end();) {
        if (auto o = it->lock()) { o->Tick(); any = true; moving |= o->Moving(); ++it; }
        else it = overlays_.erase(it);
    }
    bool titleAnim = false;
    for (auto& a : btnAnim_) titleAnim |= a.Running();
    if (titleAnim) InvalidateRect(title_, nullptr, FALSE);
    bool infoAnim = infoIn_.Running();
    if (infoAnim && info_) InvalidateRect(info_, nullptr, FALSE);
    // Fades and hover animations at the display's rate; the 33 ms timer only polls the pointer for auto-hide.
    if (moving || titleAnim || infoAnim) ui::SetFrameTimer(hwnd_, TIMER_OVERLAY_FRAME);
    else ui::KillFrameTimer(hwnd_, TIMER_OVERLAY_FRAME);
    if (!any && !titleAnim && !infoAnim) { KillTimer(hwnd_, TIMER_OVERLAY); overlayTimer_ = false; }
}

// =============================================================== context menu
void PreviewHost::ShowContextMenu(POINT pt) {
    if (CurrentPath().empty()) return;
    Menu m;
    if (infoOpen_ && infoSel_ >= 0) {
        m.ReserveKey({'C', true});
        m.Add(kHmInfoCopyRow, L"Copy selected Info row", L"Ctrl+C");
    }
    if (fullscreen_) m.ReserveKey({VK_ESCAPE});
    const auto* selection = cur_ && cur_->IsReady() ? cur_->SelectedFilesLabel() : nullptr;
    if (selection && !readOnlyPreview) m.Add(kHmCopy, selection, m.Shortcut(L"copy_file"));
    if (cur_ && cur_->IsReady()) {
        try { cur_->BuildMenu(m); } catch (...) {}
    }
    m.Separator();
    if (editor_) m.Add(kHmEdit, msg::Id::MenuQuickEdit, keys::First(L"quick_edit"));
    if (!file_.isDir && LooksLikeFrame(file_.path))
        m.Add(kHmSequence, msg::Id::MenuSequence, keys::First(L"sequence_play"));
    if (!readOnlyPreview) {
        AddQuickActions(m);   // the Explorer menu's actions for this file (or the whole grid)
        m.Separator();
        // Shortcut hints are the live bindings (Settings > Shortcuts).
        auto& file = m.Sub(gridMode_ ? L"Selected file" : L"File");
        const bool here = !Missing();
        file.Add(kHmOpen, openWith_.empty() ? L"Open" : L"Open with " + openWith_, keys::First(L"open_default"), here);
        file.Add(kHmOpenWith, msg::Id::MenuOpenWith, keys::First(L"open_with"), here);
        file.Add(kHmShowInFolder, msg::Id::MenuShowInFolder, keys::First(L"show_in_folder"), here);
        file.Separator();
        if (!selection) file.Add(kHmCopy, file_.isDir ? msg::Id::MenuCopyFolder : msg::Id::MenuCopyFile, m.Shortcut(L"copy_file"), here);
        file.Add(kHmCopyPath, msg::Id::MenuCopyPath, keys::First(L"copy_path"));
        file.Add(kHmProperties, msg::Id::MenuProperties, keys::First(L"properties"), here);
    }
    if (cur_ && cur_->IsReady()) m.Add(kHmCopyView, msg::Id::MenuCopyView, keys::First(L"copy_view"));
    m.Separator();
    if (IsRectEmpty(&btnRect_[8])) m.Add(kHmMinimize, msg::Id::MenuMinimize);
    m.Add(kHmFullscreen, fullscreen_ ? msg::Id::MenuExitScreen : msg::Id::MenuFullScreen, keys::First(L"fullscreen"));
    m.Add(kHmInfo, msg::Id::MenuInfo, keys::First(L"info.toggle"), true, infoOpen_);
    m.Add(kHmFollowSelection, msg::Id::MenuFollowSelection, m.Shortcut(L"view.follow_selection"),
          true, CfgBool(L"follow_selection", true));
    auto& window = m.Sub(L"Window options");
    window.Add(kHmOnTop, msg::Id::MenuPin, keys::First(L"view.on_top"), true, onTop_);
    window.Add(kHmCenter, msg::Id::MenuCenter, keys::First(L"view.center"), visible_ && !fullscreen_);
    if (!readOnlyPreview)
        window.Add(kHmKeepPosition, L"Remember window position", nullptr, !fullscreen_ && !IsZoomed(hwnd_), RememberPos());
    window.Add(kHmKeepSize, msg::Id::MenuKeepSize, keys::First(L"view.keep_size"), true, keepSize_);
    if (cur_ && cur_->IsReady() && cur_->Place() >= 0) window.Add(kHmPlace, msg::Id::MenuKeepPage, nullptr, true, readOnlyPreview ? book.on : places::On());
    m.Add(kHmClose, msg::Id::MenuClose, m.Shortcut(L"close"));
    UINT id = m.Show(hwnd_, pt);
    if (!id) return;
    if (id < kMenuHostBase) {
        if (cur_) { try { cur_->OnMenu(id); } catch (...) {} }
    } else {
        if (!readOnlyPreview && RunQuickAction(id)) return;
        RunHostMenuCommand(id);
    }
}

void PreviewHost::RunHostMenuCommand(UINT id) {
    std::wstring p = CurrentPath();
    const bool uses = id == kHmOpen || id == kHmOpenWith || id == kHmShowInFolder || id == kHmCopy;
    if ((uses || id == kHmProperties) && Missing()) { SetStatusNote(L"This file is no longer here"); return; }
    if ((uses || id == kHmCopyPath) && !gridMode_ && filedrag::InnerCopy(p) && !(id == kHmCopy && cur_ && cur_->IsReady() && cur_->SelectedFilesLabel())) {
        p = filedrag::KeepCopy(p);
        if (p.empty()) { SetStatusNote(L"Couldn't copy the file out of the archive"); return; }
    }
    switch (id) {
    case kHmMinimize: Minimize(); break;
    case kHmEdit: OpenQuickEdit(); break;
    case kHmSequence: PlaySequence(); break;
    case kHmOpen: Hide(); ShellOpen(p); break;
    case kHmOpenWith: Hide(); ShellOpenWith(p); break;
    case kHmShowInFolder: {
        PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(p.c_str());
        if (pidl) { SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0); ILFree(pidl); }
        break;
    }
    case kHmInfoCopyRow:
        if (infoOpen_ && infoSel_ >= 0) CopyText(InfoRowText(infoSel_, true));
        break;
    case kHmCopy: {
        if (cur_ && cur_->IsReady() && cur_->SelectedFilesLabel()) {
            try { cur_->CopySelectedFiles(); }
            catch (...) { SetStatusNote(L"Couldn't copy the selection"); }
            break;
        }
        SetStatusNote(filedrag::CopyFilePath(hwnd_, p) ? L"File copied" : L"Couldn't copy the file");
        break;
    }
    case kHmCopyPath: CopyText(p, L"Path copied"); break;
    case kHmCopyView: SetStatusNote(CopyViewAsImage() ? L"View copied as an image" : L"Could not copy the view"); break;
    case kHmProperties: SHObjectProperties(hwnd_, SHOP_FILEPATH, p.c_str(), nullptr); break;
    case kHmFullscreen: ToggleFullscreen(); break;
    case kHmOnTop: ToggleOnTop(); break;
    case kHmCenter: CenterNow(); break;
    case kHmKeepPosition:
        if (!readOnlyPreview && !fullscreen_ && !IsZoomed(hwnd_) && WritesSettings()) {
            const bool remember = !RememberPos();
            CfgSet(L"window.pos", remember ? L"remember" : L"center");
            if (remember) SaveSpot(true);
            if (onSettingWritten) onSettingWritten();
            SetStatusNote(remember ? L"Window position remembered" : L"New previews will open centred");
        }
        break;
    case kHmFollowSelection: SetFollowSelection(!CfgBool(L"follow_selection", true)); break;
    case kHmKeepSize: ToggleKeepSize(); break;
    case kHmPlace: {
        const bool on = readOnlyPreview ? (book.on = !book.on) : !places::On();
        if (!readOnlyPreview) places::Turn(on);
        SetStatusNote(on ? L"Books open at the page you left" : L"Remembered pages deleted");
        break;
    }
    case kHmInfo: ToggleInfo(); break;
    case kHmClose: Hide(); break;
    }
}

void PreviewHost::UpdateContentVisibility() {
    bool wantContent = cur_ && cur_->IsReady() && !cur_->DrawsWithD2D();
    if (wantContent != contentShown_) {
        contentShown_ = wantContent;
        if (wantContent) {
            ShowWindow(content_, SW_SHOWNA);
            ShowWindow(canvas_, SW_HIDE);
        } else {
            ShowWindow(content_, SW_HIDE);
            ShowWindow(canvas_, SW_SHOWNA);
        }
    }
    Invalidate();
}

// =============================================================== layout
void PreviewHost::Layout() {
    RECT rc; GetClientRect(hwnd_, &rc);
    int W = rc.right, H = rc.bottom;
    bool zoomed = IsZoomed(hwnd_) != FALSE;
    int title = int(kTitleDip * scale_ + .5f);   // full screen too: its buttons stay within reach
    int inset = (fullscreen_ || zoomed) ? 0 : int(kInsetDip * scale_ + .5f);
    HDWP dwp = BeginDeferWindowPos(4);
    dwp = DeferWindowPos(dwp, title_, nullptr, 0, 0, W, title, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // Info panel on the right: the content area shrinks while it is open.
    int panel = infoOpen_ ? std::min(int(InfoWidthDip() * scale_ + .5f), std::max(0, W - inset - int(200 * scale_))) : 0;
    RECT c{inset, title, W - inset - panel, H - inset};
    if (info_)
        dwp = DeferWindowPos(dwp, info_, nullptr, c.right, title, panel, std::max(0, H - title - inset),
                             SWP_NOZORDER | SWP_NOACTIVATE | (panel > 0 ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    dwp = DeferWindowPos(dwp, canvas_, nullptr, c.left, c.top, c.right - c.left, c.bottom - c.top, SWP_NOZORDER | SWP_NOACTIVATE);
    dwp = DeferWindowPos(dwp, content_, nullptr, c.left, c.top, c.right - c.left, c.bottom - c.top, SWP_NOZORDER | SWP_NOACTIVATE);
    EndDeferWindowPos(dwp);
    ApplyTitleGlass();   // the band follows the title bar (full screen, DPI)
    // EndDeferWindowPos normally delivered WM_SIZE to each child already.
    // Keep the fallback for unchanged windows and failed resizes, but avoid
    // asking Direct2D to discard an existing, correctly sized surface.
    auto fit = [](D2DSurface& surface, int width, int height) {
        if (!surface.rt) return;
        const auto want = D2D1::SizeU(std::max(1, width), std::max(1, height));
        const auto have = surface.rt->GetPixelSize();
        if (have.width != want.width || have.height != want.height) surface.rt->Resize(want);
    };
    fit(infoSurf_, panel, H - title - inset);
    fit(titleSurf_, W, title);
    fit(canvasSurf_, c.right - c.left, c.bottom - c.top);
    if (cur_) {
        RECT cr{0, 0, c.right - c.left, c.bottom - c.top};
        try { cur_->OnResize(cr); } catch (...) {}
    }
    RepositionOverlays();
    InvalidateRect(title_, nullptr, FALSE);
    InvalidateRect(canvas_, nullptr, FALSE);
}

// =============================================================== keys
// Host actions in keymap.h, checked in this order on every key-down.
static const wchar_t* const kHostActions[] = {
    L"close", L"back", L"open_default", L"open_with", L"quick_edit", L"copy_path", L"show_in_folder",
    L"properties", L"menu", L"settings", L"next", L"prev", L"sequence_play", L"fullscreen", L"view.on_top", L"info.toggle",
    L"view.grid", L"view.center", L"quick.search", L"fun.confetti", L"view.focus_controls", L"copy_view",
    L"view.keep_size", L"view.follow_selection",
};

bool PreviewHost::HandleKey(UINT vk, bool ctrl, bool shift, bool repeat) {
    keys::Combo k = keys::Pressed(vk, ctrl, shift);
    // Esc always leaves full screen first, whatever "close" is bound to.
    if (vk == VK_ESCAPE && fullscreen_ && !ctrl && !shift && !k.alt) { ToggleFullscreen(); return true; }
    if (gridMode_ && !k.alt && GridKey(vk, ctrl, shift)) return true;   // arrows / Enter move and open in the grid
    // A previewer action that shadows a general key (Space = play / pause in videos and music) gets the key first:
    // return false so it reaches the previewer's OnKey. A held key never toggles again (the Space that opened us).
    if (!gridMode_ && candIdx_ < cands_.size() && cands_[candIdx_]->category) {
        std::wstring cat = cands_[candIdx_]->category;
        for (auto& a : keys::Actions()) {
            if (!a.shadows) continue;
            bool mine = cat == a.area || (!wcscmp(a.area, L"Video & audio") && (cat == L"Video" || cat == L"Audio"));
            if (mine && keys::Is(a.id, k)) return repeat || !cur_ || !cur_->IsReady() ? true : false;
        }
    }
    for (const wchar_t* id : kHostActions) {
        if (!keys::Is(id, k)) continue;
        // Only navigation auto-repeats; a held Space (the key that opened us) must not close again.
        bool nav = !wcscmp(id, L"next") || !wcscmp(id, L"prev");
        if (repeat && !nav) return true;
        if (nav) repeatKey_ = (readOnlyPreview || repeat) ? vk : 0;
        if (RunAction(id, repeat)) return true;
    }
    if (ctrl && !shift && !k.alt && vk == 'W') { Hide(); return true; }   // Ctrl+W: fixed alias for close
    return false;
}

bool PreviewHost::HandleFallbackKey(UINT vk, bool ctrl, bool shift) {
    keys::Combo k = keys::Pressed(vk, ctrl, shift);
    if (keys::Is(L"copy_file", k)) return RunAction(L"copy_file", false);
    return false;
}

bool PreviewHost::RunAction(const wchar_t* id, bool repeat) {
    std::wstring a = id ? id : L"";
    if (a == L"close") { Hide(); return true; }
    if (a == L"back") {
        if (PopSub()) return true;
        if (!gridMode_ && !grid_.empty()) { EnterGrid(index_); return true; }   // single view opened from the grid
        return false;
    }
    if (readOnlyPreview && onIntent && curName_ == L"files.program" && (a == L"open_default" || a == L"open_with" || a == L"show_in_folder")) {
        onIntent(a == L"open_default" ? Intent::Open : a == L"open_with" ? Intent::OpenWith : Intent::Reveal);
        return true;
    }
    if (readOnlyPreview && (a == L"quick.search" || a == L"copy_path" || a == L"copy_file" ||
        a == L"open_default" || a == L"open_with" || a == L"open_with_list" ||
        a == L"show_in_folder" || a == L"properties")) {
        SetStatusNote(L"Use File Explorer for this action");
        return true;
    }
    if (a == L"quick.search") return SearchQuickActions();
    if (a == L"view.focus_controls") {
        // The title buttons, the buttons in the content, each floating bar, the info panel, then the content again.
        EnsureTitleControls();
        const HWND now = GetFocus();
        std::vector<std::shared_ptr<ui::Overlay>> bars;
        for (const auto& item : overlays_) if (auto o = item.lock()) bars.push_back(std::move(o));
        const int info = 3 + (int)bars.size();
        int area = IsChild(title_, now) ? 1 : IsChild(canvas_, now) ? 2 : now == info_ ? info : 0;
        for (size_t i = 0; i < bars.size(); ++i) if (IsChild(bars[i]->Hwnd(), now)) area = 3 + int(i);
        const bool back = GetKeyState(VK_SHIFT) < 0;
        const int areas = info + 1;
        for (int step = 1; step < areas; ++step) {
            const int to = (area + (back ? areas - step : step)) % areas;
            if (to == 0) break;
            if (to == 1) {
                for (int button : {1, 5, 4}) {
                    if (titleControls_[button] && IsWindowVisible(titleControls_[button])) {
                        SetFocus(titleControls_[button]);
                        return true;
                    }
                }
            } else if (to == 2) {
                HWND first = GetNextDlgTabItem(canvas_, nullptr, FALSE);
                if (first && IsChild(canvas_, first) && IsWindowVisible(first) && IsWindowEnabled(first)) { SetFocus(first); return true; }
            } else if (to == info) {
                if (infoOpen_ && IsWindowVisible(info_)) { SetFocus(info_); return true; }
            } else if (bars[to - 3]->FocusControls()) return true;
        }
        SetFocus(hwnd_);
        return true;
    }
    if (a == L"view.grid") {
        if (gridMode_) { OpenFromGrid(gridSel_); return true; }
        if (!grid_.empty()) { EnterGrid(index_); return true; }
        if (items_.size() >= 2 && subStack_.empty()) {   // one file shown: a grid of the whole navigation list
            std::vector<std::wstring> items = items_;
            ShowGrid(items, index_, explorer_);
            return true;
        }
        return false;
    }
    if (a == L"next") { Navigate(+1, repeat); return true; }
    if (a == L"prev") { Navigate(-1, repeat); return true; }
    if (a == L"doc.switch_view" && cur_ && CanSwitchTextView()) {
        textView_.path = file_.path;
        textView_.source = curName_ != L"docs.text";
        textView_.switching = true;
        textView_.restore = std::move(textView_.other);
        textView_.other = cur_->SaveView();
        OpenCurrent();
        return true;
    }
    if (a == L"reload") { OpenCurrent(); return true; }
    if (a == L"reload_live") { Reload(); return true; }   // the file on disk is another one now; the view stays where it is
    if (a == L"fullscreen") { ToggleFullscreen(); return true; }
    if (a == L"quick_edit") return OpenQuickEdit();
    if (a == L"sequence_play") return PlaySequence();
    if (a == L"settings") { if (!onSettings) return false; onSettings(); return true; }
    if (a == L"view.on_top") { ToggleOnTop(); return true; }
    if (a == L"view.center") { CenterNow(); return true; }
    if (a == L"view.follow_selection") { RunHostMenuCommand(kHmFollowSelection); return true; }
    if (a == L"view.keep_size") { ToggleKeepSize(); return true; }
    if (a == L"fun.confetti") { setup::ConfettiShow(hwnd_, true); return true; }   // ui/ui_confetti.cpp
    if (a == L"info.toggle" || a == L"info.advanced") { ToggleInfo(); return true; }
    if (CurrentPath().empty()) return false;
    if (a == L"open_with_list") { ShowOpenWithFlyout(); return true; }   // the Open button's dropdown (tests, keyboard)
    if (a == L"open_default") { RunHostMenuCommand(kHmOpen); return true; }
    if (a == L"open_with") { RunHostMenuCommand(kHmOpenWith); return true; }
    if (a == L"show_in_folder") { RunHostMenuCommand(kHmShowInFolder); return true; }
    if (a == L"copy_file") { RunHostMenuCommand(kHmCopy); return true; }
    if (a == L"copy_path") { RunHostMenuCommand(kHmCopyPath); return true; }
    if (a == L"copy_view") { if (!cur_ || !cur_->IsReady()) return false; RunHostMenuCommand(kHmCopyView); return true; }
    if (a == L"properties") { RunHostMenuCommand(kHmProperties); return true; }
    if (a == L"menu") {
        // Keyboard menu: at the cursor if it's over the window, else near the top-left of the content.
        POINT pt; GetCursorPos(&pt);
        RECT wr; GetWindowRect(hwnd_, &wr);
        if (!PtInRect(&wr, pt)) {
            RECT c = ContentScreenRect();
            pt = {c.left + int(24 * scale_), c.top + int(24 * scale_)};
        }
        ShowContextMenu(pt);
        return true;
    }
    return false;
}

void PreviewHost::SetStatusNote(const std::wstring& note) {
    note_ = note;
    if (scriptOut) scriptOut(L"note: " + note);
    ui::Announce(hwnd_, note);
    SetTimer(hwnd_, TIMER_NOTE, 2000, nullptr);
    InvalidateRect(title_, nullptr, FALSE);
}

void PreviewHost::FileSaved(const std::wstring& path) {
    if (IsVisible() && _wcsicmp(path.c_str(), CurrentPath().c_str()) == 0) OpenCurrent();
}

bool PreviewHost::StartEditorProcess(const std::wstring& path) {
    if (path.empty() || path.find(L'"') != std::wstring::npos) return false;
    wchar_t exe[32768]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, _countof(exe));
    if (!n || n >= _countof(exe)) return false;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --edit \"" + path + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);   // we are in front: let the editor take the focus
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

// The copy of a file from inside an archive doesn't last, so what changes it asks for a place first.
bool PreviewHost::SaveInnerCopy(std::wstring& path) {
    std::wstring target;
    wchar_t test[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"PLUTO_TEST_SAVE_COPY", test, MAX_PATH)) target = test;
    else {
        ComPtr<IFileSaveDialog> fd;
        ComPtr<IShellItem> item;
        PWSTR picked = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
        fd->SetTitle(L"Save a copy to work on");
        fd->SetFileName(file_.name.c_str());
        if (!file_.ext.empty()) {
            const std::wstring spec = L"*." + file_.ext, name = file_.ext + L" file";
            COMDLG_FILTERSPEC type{name.c_str(), spec.c_str()};
            fd->SetFileTypes(1, &type);
            fd->SetDefaultExtension(file_.ext.c_str());
        }
        if (FAILED(fd->Show(hwnd_)) || FAILED(fd->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &picked))) return false;
        target = picked;
        CoTaskMemFree(picked);
    }
    if (!CopyFileW(path.c_str(), target.c_str(), FALSE)) {
        Log(L"copy from an archive: %lu for %s", GetLastError(), target.c_str());
        SetStatusNote(L"Couldn't save the copy there");
        return false;
    }
    path = target;
    return true;
}

bool PreviewHost::OpenQuickEdit() {
    if (!editor_ || file_.path.empty()) return false;
    if (readOnlyPreview) {
        if (onIntent) onIntent(Intent::Edit);
        return true;
    }
    const EditorDesc* ed = editor_;
    EditorContext ctx;
    ctx.path = file_.path;
    ctx.owner = nullptr;
    ctx.onSaved = [this](const std::wstring& saved) {
        // If the preview is showing the edited file again, reload it.
        if (IsVisible() && _wcsicmp(saved.c_str(), CurrentPath().c_str()) == 0) OpenCurrent();
    };
    if (scriptOut) scriptOut(std::wstring(L"quick edit: ") + ed->name);
    if (testMode_ && !_wgetenv(L"PLUTO_TEST_OPEN_EDITOR") && !_wgetenv(L"PLUTO_TEST_SAVE_COPY")) return true;   // tests: report only
    if (filedrag::InnerCopy(ctx.path)) {
        if (!SaveInnerCopy(ctx.path)) return true;
        if (scriptOut) scriptOut(L"quick edit: copy " + ctx.path);
        if (testMode_ && !_wgetenv(L"PLUTO_TEST_OPEN_EDITOR")) return true;
    }
    // Hand the focus to the editor, not back to Explorer.
    handingOff_ = true;
    Hide();
    handingOff_ = false;
    if (!testMode_ && CfgBool(L"edit.separate_process", true)) {
        // Its own process: everything the editor loads (decoders, mpv, GPU heaps) is returned to Windows when it
        // closes, and the resident Pluto stays small. Saves come back as kCopySaved (main.cpp -> FileSaved).
        if (StartEditorProcess(ctx.path)) return true;
        Log(L"quick edit: couldn't start the editor process (%lu), opening it here", GetLastError());
    }
    bool ok = false;
    try { ok = ed->open(ctx); } catch (...) { ok = false; }
    if (!ok) Log(L"quick edit: %s could not open %s", ed->name, ctx.path.c_str());
    return true;
}

// =============================================================== N6: Open split button
PreviewHost::OpenAppList::~OpenAppList() {
    for (auto& a : apps) if (a.icon) DestroyIcon(a.icon);
}

TaskQueue& PreviewHost::AssocQueue() {
    if (!assoc_.Started()) assoc_.Start(1, true, L"pluto-assoc", THREAD_PRIORITY_BELOW_NORMAL);
    return assoc_;
}

bool PreviewHost::HasOpenDropdown() const {
    if (file_.isDir || file_.ext.empty() || file_.path.empty()) return false;
    return !ExtIn(file_.ext, {L"exe", L"lnk", L"bat", L"cmd", L"com", L"scr", L"msi", L"url", L"gseq"});
}

void PreviewHost::ResetOpenApps() {
    ++assocEpoch_;
    openApps_.clear();
    openAppsPending_.clear();
    if (assoc_.Started()) assoc_.Push([] { g_staHandlers.clear(); g_appNames.clear(); });
}

void PreviewHost::EnumOpenAppsAsync() {
    if (!HasOpenDropdown()) return;
    std::wstring ext = file_.ext;
    if (!assocNotify_ && !testMode_) {
        SHChangeNotifyEntry entry{nullptr, TRUE};
        assocNotify_ = SHChangeNotifyRegister(hwnd_, SHCNRF_ShellLevel, SHCNE_ASSOCCHANGED, WM_HOST_ASSOC, 1, &entry);
    }
    const auto now = GetTickCount64();
    if (auto it = openApps_.find(ext); it != openApps_.end()) {
        if (now - it->second->loaded < 300000) { it->second->used = now; return; }
        openApps_.erase(it);
    }
    if (openAppsPending_.count(ext) || openAppsPending_.size() >= 6) return;
    openAppsPending_.insert(ext);
    int iconPx = int(16 * scale_ + .5f);
    AssocQueue().Push([this, ext, iconPx, epoch = assocEpoch_] {
        double t0 = NowMs();
        auto list = std::make_shared<OpenAppList>();
        auto& handlers = g_staHandlers[ext];
        handlers.clear();
        std::wstring dotted = L"." + ext;
        wchar_t defExe[MAX_PATH * 2] = {}, defName[256] = {};
        DWORD n = _countof(defExe);
        if (FAILED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_EXECUTABLE, dotted.c_str(), nullptr, defExe, &n))) defExe[0] = 0;
        n = _countof(defName);
        if (FAILED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYAPPNAME, dotted.c_str(), nullptr, defName, &n))) defName[0] = 0;
        std::set<std::wstring> seen;
        // Recommended apps first (what Explorer's "Open with" shows on top), then everything else registered.
        for (ASSOC_FILTER filter : {ASSOC_FILTER_RECOMMENDED, ASSOC_FILTER_NONE}) {
            ComPtr<IEnumAssocHandlers> en;
            if (FAILED(SHAssocEnumHandlers(dotted.c_str(), filter, &en)) || !en) continue;
            for (;;) {
                if ((int)list->apps.size() >= kOpenAppsMax) break;
                ComPtr<IAssocHandler> h;
                ULONG got = 0;
                if (en->Next(1, &h, &got) != S_OK || !got || !h) break;
                LPWSTR name = nullptr, ui = nullptr;
                h->GetName(&name);
                h->GetUIName(&ui);
                OpenApp a;
                a.id = name ? name : L"";
                a.name = ui && *ui ? ui : a.id;
                CoTaskMemFree(name);
                CoTaskMemFree(ui);
                if (a.id.empty() || !seen.insert(ToLower(a.id)).second) continue;
                a.recommended = filter == ASSOC_FILTER_RECOMMENDED || h->IsRecommended() == S_OK;
                a.icon = IconForHandler(h.Get(), iconPx);
                list->apps.push_back(a);
                handlers.push_back(h);
            }
        }
        // The default app goes first and says so.
        for (size_t i = 0; i < list->apps.size(); ++i) {
            auto& a = list->apps[i];
            if ((defExe[0] && _wcsicmp(a.id.c_str(), defExe) == 0) || (defName[0] && a.name == defName)) {
                a.isDefault = a.recommended = true;
                std::rotate(list->apps.begin(), list->apps.begin() + i, list->apps.begin() + i + 1);
                std::rotate(handlers.begin(), handlers.begin() + i, handlers.begin() + i + 1);
                break;
            }
        }
        // recommended ones stay before the others after the move
        std::vector<size_t> order(list->apps.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_partition(order.begin(), order.end(), [&](size_t i) { return list->apps[i].recommended; });
        std::vector<OpenApp> apps2;
        std::vector<ComPtr<IAssocHandler>> h2;
        for (size_t i : order) { apps2.push_back(list->apps[i]); h2.push_back(handlers[i]); }
        list->apps = std::move(apps2);
        handlers = std::move(h2);
        Log(L"open with .%s: %zu apps in %.1f ms", ext.c_str(), list->apps.size(), NowMs() - t0);
        Post([this, ext, list, epoch] {
            if (epoch != assocEpoch_) return;
            openAppsPending_.erase(ext);
            if (openApps_.size() >= 12) {
                auto oldest = std::min_element(openApps_.begin(), openApps_.end(),
                    [](const auto& a, const auto& b) { return a.second->used < b.second->used; });
                AssocQueue().Push([key = oldest->first] { g_staHandlers.erase(key); });
                openApps_.erase(oldest);
            }
            list->loaded = list->used = GetTickCount64();
            openApps_[ext] = list;
            if (file_.ext == ext && !list->apps.empty() && list->apps.front().isDefault && openWith_.empty()) {
                openWith_ = list->apps.front().name;
                InvalidateRect(title_, nullptr, FALSE);
            }
        });
    });
}

void PreviewHost::ShowOpenWithFlyout() {
    if (!HasOpenDropdown()) { RunHostMenuCommand(kHmOpenWith); return; }
    constexpr int kChoose = 1000;
    std::vector<ui::FlyoutItem> items;
    std::wstring ext = file_.ext, path = file_.path;
    EnumOpenAppsAsync();
    auto it = openApps_.find(ext);
    if (it != openApps_.end()) {
        bool others = false;
        for (size_t i = 0; i < it->second->apps.size(); ++i) {
            const OpenApp& a = it->second->apps[i];
            if (!a.recommended && !others) {
                others = true;
                if (i > 0) { ui::FlyoutItem sep; sep.separator = true; items.push_back(sep); }
                ui::FlyoutItem hd; hd.header = true; hd.text = L"Other apps"; items.push_back(hd);
            }
            ui::FlyoutItem fi;
            fi.id = int(i) + 1;
            fi.text = a.name;
            fi.hicon = a.icon;
            if (a.isDefault) fi.hint = L"default";
            items.push_back(fi);
        }
    } else {
        ui::FlyoutItem wait;
        wait.text = L"Looking for apps…";
        wait.enabled = false;
        items.push_back(wait);
        EnumOpenAppsAsync();
    }
    ui::FlyoutItem sep; sep.separator = true; items.push_back(sep);
    ui::FlyoutItem choose; choose.id = kChoose; choose.text = L"Choose another app…"; choose.icon = ui::Icon::Open;
    items.push_back(choose);
    RECT a = btnRect_[1];
    if (btnRect_[7].right > btnRect_[7].left) a.right = btnRect_[7].right;
    MapWindowPoints(title_, nullptr, reinterpret_cast<POINT*>(&a), 2);
    if (scriptOut) {
        std::wstring list;
        for (auto& i : items) if (!i.separator) list += (list.empty() ? L"" : L"|") + i.text + (i.hint.empty() ? L"" : L" (" + i.hint + L")");
        scriptOut(L"open with list: [" + list + L"]");
    }
    // Keep the icons alive, but never dispatch an index into a replacement list.
    auto shown = it != openApps_.end() ? it->second : nullptr;
    ui::Flyout::Show(*this, hwnd_, a, std::move(items), [this, ext, path, shown](int id) {
        if (path != file_.path) return;
        if (id == kChoose) {
            Hide();
            ShellOpenWith(path);
            return;
        }
        auto current = openApps_.find(ext);
        if (id >= 1 && current != openApps_.end() && shown == current->second) InvokeOpenApp(ext, id - 1, path);
    });
}

void PreviewHost::InvokeOpenApp(const std::wstring& ext, int index, const std::wstring& path) {
    if (scriptOut) {
        auto it = openApps_.find(ext);
        std::wstring name = it != openApps_.end() && index < (int)it->second->apps.size() ? it->second->apps[index].name : L"?";
        scriptOut(L"open with: " + name);
        if (testMode_) return;   // tests: report only, never launch apps
    }
    // We are the foreground process: let whatever the handler starts take the focus, and don't hand it to Explorer.
    AllowSetForegroundWindow(ASFW_ANY);
    handingOff_ = true;
    Hide();
    handingOff_ = false;
    AssocQueue().Push([ext, index, path] {
        auto it = g_staHandlers.find(ext);
        if (it == g_staHandlers.end() || index < 0 || index >= (int)it->second.size()) { ShellOpen(path); return; }
        ComPtr<IShellItem> item;
        ComPtr<IDataObject> data;
        HRESULT hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (SUCCEEDED(hr)) hr = item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data));
        if (SUCCEEDED(hr)) hr = it->second[index]->Invoke(data.Get());
        if (FAILED(hr)) Log(L"open with: Invoke failed 0x%08X for %s", unsigned(hr), path.c_str());
    });
}

bool PreviewHost::PlaySequence() {
    if (file_.isDir || !IsSequenceExt(file_.ext)) return false;
    if (!LooksLikeFrame(file_.path)) {
        SetStatusNote(L"Choose a numbered frame, such as shot_0001.png");
        return true;
    }
    if (readOnlyPreview) {
        if (onIntent) onIntent(Intent::Sequence);
        return true;
    }
    // An explicit play is also a retry. Frames may have arrived since the
    // automatic scan, even on a volume with coarse directory timestamps.
    const UINT gen = ++seqGen_;
    auto layer = cur_ ? cur_->SequenceLayer() : std::wstring{};
    workers_.Push([this, gen, path = file_.path, layer = std::move(layer)] {
        if (gen != seqGen_) return;
        auto frames = DetectSequence(path, true);
        if (gen != seqGen_) return;
        // An unmarked first frame can still have marked neighbours. Never
        // let an unmarked generated manifest choose a less restricted path.
        if (frames && needsIsolation && onIsolate) {
            for (const auto& frame : *frames->files) {
                if (gen != seqGen_) return;
                if (!needsIsolation(frame)) continue;
                Post([this, path, gen] {
                    if (gen == seqGen_) onIsolate(path, false, true);
                });
                return;
            }
        }
        std::wstring list;
        if (frames) {
            SequenceInfo selected = *frames;
            selected.layer = layer;
            list = WriteSequenceList(selected);
        }
        Post([this, gen, frames, list] {
            if (gen != seqGen_) return;
            seq_ = frames;
            InvalidateRect(title_, nullptr, FALSE);
            if (!frames) { SetStatusNote(L"No sequence found. Use at least three matching numbered frames."); return; }
            if (list.empty()) { SetStatusNote(L"Couldn't create the sequence list"); return; }
            if (scriptOut) scriptOut(L"play sequence: " + list);
            PreviewPath(list);
        });
    }, true);
    return true;
}

// =============================================================== surfaces & painting
// Create a device on its own multithreaded factory. Don't touch the live
// surfaces from this thread or replace them underneath an active preview.
void PreviewHost::PrepareNextDevice(bool standby) {
    if (warming_ || warmed_ || OnConstrainedPower() || !MemoryNow().roomy) return;
    warming_ = true;
    workers_.Push([this, standby, epoch = trimEpoch_.load(), cycle = deviceCycle_] {
        if (standby && epoch != trimEpoch_) {
            Post([this, cycle] { if (cycle == deviceCycle_) warming_ = false; });
            return;
        }
        ComPtr<ID2D1Factory1> fresh;
        D2D1_FACTORY_OPTIONS fo{};
        if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &fo,
                                        reinterpret_cast<void**>(fresh.GetAddressOf())))) {
            HWND scratch = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (scratch) {
                ComPtr<ID2D1HwndRenderTarget> target;
                auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_HARDWARE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (FAILED(fresh->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(scratch, D2D1::SizeU(1, 1)), &target)))
                    fresh.Reset();
                target.Reset();
                DestroyWindow(scratch);
            } else fresh.Reset();
        }
        Post([this, cycle, epoch, standby, fresh] {
            if (cycle != deviceCycle_) return;
            warming_ = false;
            if (!fresh || softwareRender_ || ReadyMode() != Ready::Auto ||
                !MemoryNow().roomy || OnConstrainedPower()) return;
            if (standby) {
                if (epoch != trimEpoch_ || IsVisible() || IsIconic(hwnd_) || selectionPending_ || cur_ || gridMode_ ||
                    (selectionInUse && selectionInUse())) return;
                lastStandby_ = GetTickCount64();
                titleSurf_ = {}; canvasSurf_ = {}; infoSurf_ = {}; phBmp_.Reset();
                live_.old.Reset();
                auto retired = std::move(d2d_);
                d2d_ = fresh;
                workers_.Push([device = std::move(retired)]() mutable {
                    device.Reset();
                    LogDebug(L"idle: retired graphics pool, private %.1f MiB", PrivateMemoryMB());
                });
            } else if (lightTarget_) warmed_ = fresh;
        });
    });
}

bool PreviewHost::EnsureSurface(HWND w, D2DSurface& s) {
    if (s.rt) return true;
    const bool measuring = bench && drawnMs_ < 0;
    const double start = measuring ? NowMs() : 0;
    RECT rc; GetClientRect(w, &rc);
    auto props = D2D1::RenderTargetProperties(
        softwareRender_ || lightTarget_ ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    auto hp = D2D1::HwndRenderTargetProperties(w, D2D1::SizeU(std::max<LONG>(rc.right, 1), std::max<LONG>(rc.bottom, 1)),
                                               w == title_ ? D2D1_PRESENT_OPTIONS_IMMEDIATELY : D2D1_PRESENT_OPTIONS_NONE);
    if (FAILED(d2d_->CreateHwndRenderTarget(props, hp, &s.rt))) {
        // GPU unavailable/busy-reset: fall back to the CPU.
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        if (FAILED(d2d_->CreateHwndRenderTarget(props, hp, &s.rt))) return false;
    }
    s.rt->SetDpi(96.f * scale_, 96.f * scale_);
    // ClearType needs an opaque background: grey-scale text on the see-through title bar.
    if (w == title_ && titleTheme_.backdrop) s.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    s.rt.As(&s.dc);
    if (measuring) {
        if (w == title_) bench->titleSetup += NowMs() - start;
        if (w == canvas_) bench->canvasSetup += NowMs() - start;
    }
    // A new canvas device: grid thumbnails made on the old one are useless (they are asked for again).
    if (w == canvas_) for (auto& c : grid_) if (c.bmp) { c.bmp.Reset(); if (!c.wic) c.state = 0; }
    return s.dc != nullptr;
}

D2D1_POINT_2F PreviewHost::ToDip(LPARAM lp) const {
    return D2D1::Point2F(GET_X_LPARAM(lp) / scale_, GET_Y_LPARAM(lp) / scale_);
}

int PreviewHost::TitleButtonAt(POINT p) {
    for (int i = 1; i < kTitleButtons; ++i)
        if (PtInRect(&btnRect_[i], p)) return i;
    return 0;
}

void PreviewHost::PaintTitle() {
    if (!EnsureSurface(title_, titleSurf_)) return;
    auto* dc = titleSurf_.dc.Get();
    RECT rc; GetClientRect(title_, &rc);
    float W = rc.right / scale_, H = rc.bottom / scale_;
    dc->BeginDraw();
    // The backdrop (Mica) or the page colour; Windows' accent while active with "accent on title bars" (UpdateTitleAccent).
    const Theme& tt = barAccent_ ? barTheme_ : theme_;
    dc->Clear(barAccent_ ? barColor_ : (readOnlyPreview || solidCaption_) ? theme_.bg : titleTheme_.page);
    ui::Painter p(dc, tt, dw_.Get());

    auto toPx = [&](const D2D1_RECT_F& r) {
        return RECT{LONG(r.left * scale_), LONG(r.top * scale_), LONG(r.right * scale_), LONG(r.bottom * scale_)};
    };
    for (int i = 1; i < kTitleButtons; ++i) btnAnim_[i].Set(hoverBtn_ == i ? 1.f : 0.f, 120.f);
    btnRect_[5] = btnRect_[6] = RECT{};
    nameRect_ = RECT{};
    fileHandleRect_ = RECT{};

    // Caption buttons (Windows 11 metrics): close 46 wide with red hover, then full screen, then "more".
    float x = W;
    D2D1_RECT_F rClose{x - 46, 0, x, H}; x -= 46;
    const bool compact = W < 480.f && !fullscreen_;   // full screen: the way back is always there
    D2D1_RECT_F rFull{}, rMin{};
    if (!compact) {
        rFull = {x - 46, 0, x, H}; x -= 46;
        rMin = {x - 46, 0, x, H}; x -= 46;
    }
    D2D1_RECT_F rMore{x - 46, 0, x, H}; x -= 46;
    btnRect_[3] = toPx(rClose); btnRect_[2] = toPx(rFull); btnRect_[4] = toPx(rMore); btnRect_[8] = toPx(rMin);
    float hc = btnAnim_[3].Value();
    if (hc > 0.01f) dc->FillRectangle(rClose, p.Brush(D2D1::ColorF(0xC42B1C, hc)));   // the OS close-button red, not a theme role
    for (int id : {2, 4, 8}) {
        float h = btnAnim_[id].Value();
        if (h > 0.01f) dc->FillRectangle(id == 2 ? rFull : id == 8 ? rMin : rMore,
                                         p.Brush(ui::WithAlpha(tt.subtleHover, tt.subtleHover.a * h)));
    }
    if (!compact) p.Glyph(0xE921, rMin, 10.f, tt.text);   // Segoe Fluent "ChromeMinimize"
    p.Glyph(ui::Icon::Close, rClose, 10.f, ui::Mix(tt.text, D2D1::ColorF(1, 1, 1), hc));
    if (!compact) p.Glyph(fullscreen_ ? ui::Icon::BackToWindow : ui::Icon::FullScreen, rFull, 10.f, tt.text);
    p.Glyph(ui::Icon::More, rMore, 12.f, tt.text);

    // "Open with <App>" split button: the main part opens in the default app, the chevron lists every app.
    const float bt = (H - ui::Tok::Ctl) / 2, bb = bt + ui::Tok::Ctl, mid = H / 2;
    constexpr float reserveName = 132.f;
    const float editWidth = readOnlyPreview ? kIsolatedEditWidth : editor_ ? p.TextButtonWidth(L"Edit", ui::Icon::Edit) : 0.f;
    // Keep the isolated Edit rectangle identical to the broker's hit test.
    // Normal windows can move Open into More before sacrificing Edit.
    const float beforeOpen = reserveName + (editor_ ? editWidth + ui::Tok::S2 : 0.f);
    const float shortOpen = p.MeasureText(L"Open", ui::Tok::Body) + 2 * ui::Tok::S3 +
                            (HasOpenDropdown() ? kOpenChevronDip : 0.f);
    if (!readOnlyPreview && x - ui::Tok::S2 - shortOpen >= beforeOpen) {
        x -= ui::Tok::S2;
        std::wstring openText = openWith_.empty() ? L"Open" : L"Open with " + openWith_;
        // Leave room for a readable filename before allocating space to optional controls.
        if (x - p.MeasureText(openText, ui::Tok::Body) - 2 * ui::Tok::S3 - kOpenChevronDip < beforeOpen)
            openText = L"Open";
        float openW = std::min(p.MeasureText(openText, ui::Tok::Body) + 2 * ui::Tok::S3, 280.f);
        float chevW = HasOpenDropdown() ? kOpenChevronDip : 0.f;
        D2D1_RECT_F rAll{x - openW - chevW, bt, x, bb};
        D2D1_RECT_F rOpen{rAll.left, rAll.top, rAll.left + openW, rAll.bottom};
        D2D1_RECT_F rChev{rOpen.right, rAll.top, rAll.right, rAll.bottom};
        btnRect_[1] = toPx(rOpen);
        btnRect_[7] = chevW > 0 ? toPx(rChev) : RECT{};
        p.FillRound(rAll, ui::Tok::RadiusSm, tt.control);
        for (int id : {1, 7}) {
            float hv = btnAnim_[id].Value();
            if (hv < 0.01f || (id == 7 && chevW <= 0)) continue;
            D2D1_RECT_F hr = id == 1 ? rOpen : rChev;
            dc->PushAxisAlignedClip(hr, D2D1_ANTIALIAS_MODE_ALIASED);   // square inner edge, round outer corners
            p.FillRound(rAll, ui::Tok::RadiusSm, ui::WithAlpha(tt.controlHover, tt.controlHover.a * hv));
            dc->PopAxisAlignedClip();
        }
        p.StrokeRound(rAll, ui::Tok::RadiusSm, tt.controlStroke);
        p.Text(openText, rOpen, ui::Tok::Body, Missing() ? tt.textDisabled : tt.text, 1);
        if (chevW > 0) {
            dc->DrawLine(D2D1::Point2F(rChev.left, rChev.top), D2D1::Point2F(rChev.left, rChev.bottom), p.Brush(tt.controlStroke), 1.f / scale_);
            p.Glyph(ui::Icon::ChevronDown, rChev, 10.f, tt.textDim);
        }
        x = rAll.left;
    } else btnRect_[1] = btnRect_[7] = RECT{};

    // Quick Edit button (pencil + "Edit") when an editor exists for this file type.
    if (editor_ && x - ui::Tok::S2 - editWidth >= reserveName) {
        ui::Button eb;
        eb.rect = D2D1::RectF(x - ui::Tok::S2 - editWidth, bt, x - ui::Tok::S2, bb);
        eb.hoverAnim = btnAnim_[5];
        btnRect_[5] = toPx(eb.rect);
        p.TextButton(eb, L"Edit", ui::BtnKind::Secondary, ui::Icon::Edit);
        x = eb.rect.left;
    }

    // Position badge "3 of 27".
    float left = ui::Tok::S4, right = x - ui::Tok::S3;
    if (!gridMode_ && !CurrentPath().empty() && right - left >= 68.f) {
        D2D1_RECT_F handle{left, 0, left + 24.f, H};
        fileHandleRect_ = readOnlyPreview ? RECT{} : toPx(handle);
        p.Glyph(TitleIcon(file_), handle, 14.f, tt.textDim);
        left = handle.right + ui::Tok::S1;
    }
    if (const auto [at, of] = Position(); of > 1) {
        std::wstring pos = Format(gridMode_ ? L"Grid · %d of %d" : L"%d of %d", at, of);
        if (right - p.BadgeWidth(pos) - ui::Tok::S3 >= reserveName) {
            right -= p.BadgeWidth(pos);
            p.Badge(D2D1::Point2F(right, mid), pos);
            right -= ui::Tok::S3;
        }
    }
    // Image sequence button: "240 frames" + Play - opens the sequence player.
    if (seq_) {
        ui::Button sb;
        std::wstring label = SequenceLabel();
        float sw = p.TextButtonWidth(label, ui::Icon::Play);
        if (right - sw < reserveName && seq_->missing > 0) {
            label = Format(L"Play · %d missing", seq_->missing);
            sw = p.TextButtonWidth(label, ui::Icon::Play);
        }
        if (right - sw >= reserveName) {
            sb.rect = D2D1::RectF(right - sw, bt, right, bb);
            sb.hoverAnim = btnAnim_[6];
            btnRect_[6] = toPx(sb.rect);
            p.TextButton(sb, label, ui::BtnKind::Secondary, ui::Icon::Play);
            right = sb.rect.left - ui::Tok::S3;
        }
    }
    // File name (semibold) then details (dimmed).
    if (right > left) {
        const bool details = !status_.empty() && CfgBool(L"title_details", true);
        float avail = right - left;
        float nameW = std::min(p.MeasureText(DisplayName(), ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 2, (!details && note_.empty()) || avail < 200.f ? avail : std::min(avail, std::max(120.f, avail * 0.62f)));
        p.Text(DisplayName(), D2D1::RectF(left, 0, left + nameW, H), ui::Tok::Body, tt.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        nameRect_ = toPx(D2D1::RectF(left, 0, left + nameW, H));
        float sx = left + nameW + ui::Tok::S3;
        if (!note_.empty() && sx < right) p.Text(note_, D2D1::RectF(sx, 0, right, H), ui::Tok::Caption, barAccent_ ? tt.text : tt.accent, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        else if (details && sx < right) p.Text(status_, D2D1::RectF(sx, 0, right, H), ui::Tok::Caption, tt.textDim);
    }
    if (titleControls_[1]) {
        SyncTitleControls();
        HWND focused = GetFocus();
        for (int i = 1; i < kTitleButtons; ++i) if (titleControls_[i] && titleControls_[i] == focused) {
            const RECT& r = btnRect_[i];
            p.FocusRing(D2D1::RectF(r.left / scale_ + ui::Tok::Focus, r.top / scale_ + ui::Tok::Focus, r.right / scale_ - ui::Tok::Focus, r.bottom / scale_ - ui::Tok::Focus),
                        ui::Tok::RadiusSm - ui::Tok::Focus);
        }
    }
    dc->DrawLine(D2D1::Point2F(0, H - 0.5f), D2D1::Point2F(W, H - 0.5f), p.Brush(tt.border), 1.f / scale_);
    KeepShot(titleSurf_);
    HRESULT hr = dc->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { titleSurf_ = {}; InvalidateRect(title_, nullptr, FALSE); }
    bool anim = false;
    for (auto& a : btnAnim_) anim |= a.Running();
    if (anim) ui::SetFrameTimer(hwnd_, TIMER_OVERLAY_FRAME);
}

void PreviewHost::DrawPlaceholder(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    if (live_.reloading && live_.old) {   // what was there before the file changed, until the new content can be drawn
        const D2D1_SIZE_U px = live_.old->GetPixelSize();
        dc->DrawBitmap(live_.old.Get(), D2D1::RectF(0, 0, px.width / scale_, px.height / scale_), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        return;
    }
    if (phShow_ && phWic_ && !phBmp_) dc->CreateBitmapFromWicBitmap(phWic_.Get(), nullptr, &phBmp_);
    float cx = (rc.left + rc.right) / 2, cy = (rc.top + rc.bottom) / 2;
    if (phShow_ && phBmp_) {
        D2D1_SIZE_F s = phBmp_->GetSize();   // DIPs at 96 dpi of the bitmap = pixels
        float bw = s.width, bh = s.height;
        float maxW = (rc.right - rc.left) * 0.9f, maxH = (rc.bottom - rc.top) * 0.9f;
        // Thumbnails may be upscaled (up to 2x); tiny ones stay crisp at their size.
        float k = std::min({maxW / bw, maxH / bh, 2.0f});
        if (bw <= 64) k = std::min(k, 1.0f);
        float w = bw * k, h = bh * k;
        dc->DrawBitmap(phBmp_.Get(), D2D1::RectF(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2), 0.9f,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    if (NowMs() - openT0_ >= kLoadingTextMs - 10 && (!cur_ || !cur_->IsReady())) {
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(theme_.textDim, &br);
        D2D1_RECT_F t{rc.left, rc.bottom - 44, rc.right, rc.bottom - 14};
        dc->DrawText(L"Loading…", 8, fmtLoading_.Get(), t, br.Get());
    }
}

void PreviewHost::PaintCanvas() {
    const bool measuring = bench && drawnMs_ < 0;
    const double paintStart = measuring ? NowMs() : 0;
    if (!EnsureSurface(canvas_, canvasSurf_)) return;
    auto* dc = canvasSurf_.dc.Get();
    RECT rc; GetClientRect(canvas_, &rc);
    D2D1_RECT_F r{0, 0, rc.right / scale_, rc.bottom / scale_};
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(theme_.bg);
    bool rendered = false;
    if (gridMode_) {
        RenderGrid(dc, r);
    } else if (cur_ && cur_->IsReady() && cur_->DrawsWithD2D()) {
        dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
        try { cur_->Render(dc, r); rendered = true; } catch (...) { Log(L"Render threw"); }
        dc->PopAxisAlignedClip();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
    } else {
        DrawPlaceholder(dc, r);
    }
    KeepShot(canvasSurf_);
    if (live_.keep && rendered) {
        dc->Flush();
        const D2D1_SIZE_U sz = dc->GetPixelSize();
        live_.old.Reset();
        if (FAILED(dc->CreateBitmap(sz, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, dc->GetPixelFormat()), &live_.old)) ||
            FAILED(live_.old->CopyFromRenderTarget(nullptr, dc, nullptr))) live_.old.Reset();
    }
    const double submitting = measuring ? NowMs() : 0;
    HRESULT hr = dc->EndDraw();
    if (rendered && SUCCEEDED(hr) && drawnMs_ < 0) {
        const double submitted = NowMs();
        drawnMs_ = submitted - openT0_;
        if (measuring) {
            bench->paintAt = paintStart - openT0_;
            bench->endDraw = submitted - submitting;
            bench->submittedAt = drawnMs_;
        }
        if (onFirstDraw) onFirstDraw();
        if (lightTarget_ && (trial_ == GraphicsTrial::Warm || trial_ == GraphicsTrial::Staged))
            PrepareNextDevice();
    }
    if (hr == D2DERR_RECREATE_TARGET) {
        Log(L"render target lost; recreating");
        canvasSurf_ = {};
        phBmp_.Reset();
        live_.old.Reset();
        if (cur_) { try { cur_->OnDeviceLost(); } catch (...) {} }
        InvalidateRect(canvas_, nullptr, FALSE);
    }
}

// =============================================================== capture (--snap)
void PreviewHost::KeepShot(D2DSurface& s) {
    if (!s.dc || (!shotOnce_ && (!testMode_ || bench))) return;
    s.dc->Flush();
    D2D1_SIZE_U sz = s.dc->GetPixelSize();
    if (s.shot && (s.shot->GetPixelSize().width != sz.width || s.shot->GetPixelSize().height != sz.height)) s.shot.Reset();
    if (!s.shot) {
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, s.dc->GetPixelFormat());
        if (FAILED(s.dc->CreateBitmap(sz, nullptr, 0, bp, &s.shot))) return;
    }
    if (FAILED(s.shot->CopyFromRenderTarget(nullptr, s.dc.Get(), nullptr))) s.shot.Reset();
}

namespace {
// Top-down BGRA (alpha ignored) -> CF_DIB (24-bit, what every app pastes) + "PNG" (lossless, for apps that prefer it).
bool PutImageOnClipboard(HWND owner, IWICImagingFactory* wic, const uint8_t* bgra, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    const DWORD stride = DWORD((w * 3 + 3) & ~3);
    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + size_t(stride) * h);
    if (!dib) return false;
    auto* bh = (BITMAPINFOHEADER*)GlobalLock(dib);
    *bh = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), w, h, 1, 24, BI_RGB};
    auto* out = (uint8_t*)(bh + 1);
    for (int y = 0; y < h; ++y) {                       // bottom-up rows
        const uint8_t* s = bgra + size_t(h - 1 - y) * w * 4;
        uint8_t* d = out + size_t(y) * stride;
        for (int x = 0; x < w; ++x) { d[x * 3] = s[x * 4]; d[x * 3 + 1] = s[x * 4 + 1]; d[x * 3 + 2] = s[x * 4 + 2]; }
    }
    GlobalUnlock(dib);
    HGLOBAL png = nullptr;
    {
        ComPtr<IStream> st; ComPtr<IWICBitmapEncoder> enc; ComPtr<IWICBitmapFrameEncode> fr; ComPtr<IWICBitmap> bmp;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, FALSE, &st)) &&
            SUCCEEDED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, UINT(size_t(w) * h * 4), (BYTE*)bgra, &bmp)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h))) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
            if (SUCCEEDED(fr->SetPixelFormat(&pf)) && SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fr->Commit()) &&
                SUCCEEDED(enc->Commit()))
                GetHGlobalFromStream(st.Get(), &png);
            if (!png) { HGLOBAL g = nullptr; if (SUCCEEDED(GetHGlobalFromStream(st.Get(), &g)) && g) GlobalFree(g); }
        } else if (st) { HGLOBAL g = nullptr; if (SUCCEEDED(GetHGlobalFromStream(st.Get(), &g)) && g) GlobalFree(g); }
    }
    bool ok = false;
    for (int tries = 0; tries < 5 && !ok; ++tries) {   // another app may hold the clipboard for a moment
        if (OpenClipboard(owner)) { ok = true; break; }
        Sleep(20);
    }
    if (!ok) { GlobalFree(dib); if (png) GlobalFree(png); return false; }
    EmptyClipboard();
    ok = SetClipboardData(CF_DIB, dib) != nullptr;
    if (!ok) GlobalFree(dib);
    if (png && !SetClipboardData(RegisterClipboardFormatW(L"PNG"), png)) GlobalFree(png);
    CloseClipboard();
    return ok;
}
} // namespace

bool PreviewHost::CopyViewAsImage() {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    bool d2d = false;
    try { d2d = cur_ && cur_->DrawsWithD2D(); } catch (...) {}
    if (contentShown_ || !d2d) {
        // A previewer with its own window (video through mpv, Office / shell preview handlers): let DWM compose the
        // whole preview window (PW_RENDERFULLCONTENT includes DirectX content) and keep the content area. The player
        // bar and other overlays are windows of their own and stay out.
        RECT wr, cr = ContentScreenRect();
        GetWindowRect(hwnd_, &wr);
        int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
        IntersectRect(&cr, &cr, &wr);
        w = cr.right - cr.left; h = cr.bottom - cr.top;
        if (ww <= 0 || wh <= 0 || w <= 0 || h <= 0) return false;
        BITMAPINFO bi{};
        bi.bmiHeader = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), ww, -wh, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = dib ? SelectObject(mem, dib) : nullptr;
        bool ok = dib && PrintWindow(hwnd_, mem, 2 /*PW_RENDERFULLCONTENT*/);
        GdiFlush();
        if (ok) {
            px.resize(size_t(w) * h * 4);
            int dx = cr.left - wr.left, dy = cr.top - wr.top;
            for (int y = 0; y < h; ++y)
                memcpy(px.data() + size_t(y) * w * 4, (uint8_t*)bits + (size_t(dy + y) * ww + dx) * 4, size_t(w) * 4);
        }
        if (dib) { SelectObject(mem, old); DeleteObject(dib); }
        DeleteDC(mem); ReleaseDC(nullptr, screen);
        if (!ok) return false;
    } else {
        // The D2D canvas: draw one frame now and keep a CPU copy of it.
        shotOnce_ = true;
        RedrawWindow(canvas_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        shotOnce_ = false;
        if (!canvasSurf_.shot) return false;
        D2D1_MAPPED_RECT m{};
        if (FAILED(canvasSurf_.shot->Map(D2D1_MAP_OPTIONS_READ, &m))) return false;
        D2D1_SIZE_U sz = canvasSurf_.shot->GetPixelSize();
        w = int(sz.width); h = int(sz.height);
        px.resize(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y) memcpy(px.data() + size_t(y) * w * 4, m.bits + size_t(y) * m.pitch, size_t(w) * 4);
        canvasSurf_.shot->Unmap();
        if (!testMode_) canvasSurf_.shot.Reset();   // no resident copy outside tests
    }
    bool ok = PutImageOnClipboard(hwnd_, wic_.Get(), px.data(), w, h);
    Log(L"copy view as image: %dx%d %s", w, h, ok ? L"copied" : L"FAILED");
    return ok;
}

bool PreviewHost::CaptureToPng(const std::wstring& file) {
    RECT r; GetWindowRect(hwnd_, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, dib);
    BOOL ok = PrintWindow(hwnd_, mem, 2 /*PW_RENDERFULLCONTENT*/);
    auto put = [&](HWND child, D2DSurface& s) {
        if (!child || !IsWindowVisible(child) || !s.shot) return;
        D2D1_MAPPED_RECT m{};
        if (FAILED(s.shot->Map(D2D1_MAP_OPTIONS_READ, &m))) return;
        RECT cr;
        GetWindowRect(child, &cr);
        D2D1_SIZE_U sz = s.shot->GetPixelSize();
        // A see-through title bar has no backdrop in a capture: lay it over the page colour (what DWM shows when inactive).
        bool blend = child == title_ && titleTheme_.backdrop;
        const D2D1_COLOR_F& under = theme_.bg;
        for (UINT y = 0; y < sz.height; ++y) {
            int dy = cr.top - r.top + int(y), dx = cr.left - r.left;
            if (dy < 0 || dy >= h || dx < 0) continue;
            UINT n = std::min<UINT>(sz.width, UINT(std::max(0, w - dx)));
            uint8_t* dst = static_cast<uint8_t*>(bits) + (size_t(dy) * w + dx) * 4;
            const uint8_t* src = m.bits + size_t(y) * m.pitch;
            if (!blend) { memcpy(dst, src, size_t(n) * 4); continue; }
            for (UINT x = 0; x < n; ++x) {   // premultiplied BGRA over an opaque colour
                float ia = 1.f - src[x * 4 + 3] / 255.f;
                dst[x * 4 + 0] = uint8_t(std::min(255.f, src[x * 4 + 0] + under.b * 255.f * ia + .5f));
                dst[x * 4 + 1] = uint8_t(std::min(255.f, src[x * 4 + 1] + under.g * 255.f * ia + .5f));
                dst[x * 4 + 2] = uint8_t(std::min(255.f, src[x * 4 + 2] + under.r * 255.f * ia + .5f));
                dst[x * 4 + 3] = 255;
            }
        }
        s.shot->Unmap();
    };
    GdiFlush();
    put(title_, titleSurf_);
    if (!content_ || !IsWindowVisible(content_)) put(canvas_, canvasSurf_);   // otherwise the previewer's own window is in front
    put(info_, infoSurf_);
    // Overlays are separate layered windows: blend them in where they sit on screen.
    for (auto& wo : overlays_)
        if (auto o = wo.lock()) o->Composite(mem, POINT{r.left, r.top});
    ui::Flyout::Composite(mem, POINT{r.left, r.top});
    // PrintWindow leaves the alpha channel undefined; the PNG is written as 24-bit BGR anyway.
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!ok) { DeleteObject(dib); return false; }

    ComPtr<IWICBitmap> bmp;
    HRESULT hr = wic_->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, w * h * 4, (BYTE*)bits, &bmp);
    DeleteObject(dib);
    if (FAILED(hr)) return false;
    ComPtr<IWICStream> st; ComPtr<IWICBitmapEncoder> enc; ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(wic_->CreateStream(&st)) || FAILED(st->InitializeFromFilename(file.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(wic_->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    fr->SetPixelFormat(&pf);
    ComPtr<IWICFormatConverter> conv;
    wic_->CreateFormatConverter(&conv);
    conv->Initialize(bmp.Get(), pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
    hr = fr->WriteSource(conv.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    return SUCCEEDED(hr);
}

// =============================================================== window procs
template <class T> static T* SelfFrom(HWND h, UINT msg, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return static_cast<T*>(cs->lpCreateParams);
    }
    return reinterpret_cast<T*>(GetWindowLongPtrW(h, GWLP_USERDATA));
}

LRESULT CALLBACK PreviewHost::MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* self = SelfFrom<PreviewHost>(h, m, l);
    if (!self || !self->hwnd_) {
        if (self && m == WM_NCCREATE) self->hwnd_ = h;
        if (!self) return DefWindowProcW(h, m, w, l);
    }
    return self->OnMain(m, w, l);
}
LRESULT CALLBACK PreviewHost::TitleProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* self = SelfFrom<PreviewHost>(h, m, l);
    if (!self) return DefWindowProcW(h, m, w, l);
    if (!self->title_) self->title_ = h;
    return self->OnTitle(m, w, l);
}
LRESULT CALLBACK PreviewHost::CanvasProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* self = SelfFrom<PreviewHost>(h, m, l);
    if (!self) return DefWindowProcW(h, m, w, l);
    if (!self->canvas_) self->canvas_ = h;
    return self->OnCanvas(m, w, l);
}
LRESULT CALLBACK PreviewHost::ContentProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* self = SelfFrom<PreviewHost>(h, m, l);
    if (self && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP)) return SendMessageW(self->hwnd_, m, w, l);
    if (m == WM_ERASEBKGND && self) {
        RECT rc; GetClientRect(h, &rc);
        FillRect((HDC)w, &rc, self->bgBrush_);
        return 1;
    }
    return DefWindowProcW(h, m, w, l);
}

LRESULT PreviewHost::OnMain(UINT m, WPARAM w, LPARAM l) {
    if (m && m == ConfigSavedMessage()) {
        if (!l && w != GetCurrentProcessId()) ConfigReloadThen(hwnd_,0);
        return 0;
    }
    HWND h = hwnd_;
    switch (m) {
    case WM_NCCALCSIZE:
        if (w) {
            if (IsZoomed(h) && !fullscreen_) {
                auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(l);
                UINT dpi = GetDpiForWindow(h);
                int f = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                InflateRect(&p->rgrc[0], -f, -f);
            }
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        RECT r; GetWindowRect(h, &r);
        if (fullscreen_) return HTCLIENT;   // nothing to drag or resize; the title bar's own clicks are below
        if (!IsZoomed(h)) {
            int b = int(6 * scale_);
            bool L = p.x < r.left + b, R = p.x >= r.right - b, T = p.y < r.top + b, B = p.y >= r.bottom - b;
            if (T && L) return HTTOPLEFT;
            if (T && R) return HTTOPRIGHT;
            if (B && L) return HTBOTTOMLEFT;
            if (B && R) return HTBOTTOMRIGHT;
            if (L) return HTLEFT;
            if (R) return HTRIGHT;
            if (T) return HTTOP;
            if (B) return HTBOTTOM;
        }
        if (p.y < r.top + int(kTitleDip * scale_)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCRBUTTONUP:
        // Right-click on the title bar (caption area): our menu instead of the system menu.
        if (w == HTCAPTION) { ShowContextMenu(POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)}); return 0; }
        break;
    case WM_LBUTTONDBLCLK:   // the empty part of the title bar in full screen (in a window it is the caption)
        if (fullscreen_) { ToggleFullscreen(); return 0; }
        break;
    case WM_RBUTTONUP:
        if (fullscreen_) { POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)}; ClientToScreen(h, &p); ShowContextMenu(p); return 0; }
        break;
    case WM_NCACTIVATE:
        active_ = w != FALSE;
        UpdateTitleAccent();
        return DefWindowProcW(h, m, w, -1);   // don't let DefWindowProc paint a frame
    case WM_ERASEBKGND: {
        RECT rc; GetClientRect(h, &rc);
        FillRect((HDC)w, &rc, bgBrush_);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps);
        return 0;
    }
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) { ReleasePreviewCapture(h); return 0; }
        if (minimized_) {   // restored from the taskbar (or by Space in Explorer): back to the normal on-top look
            minimized_ = false;
            ApplyOnTop();
            if (visible_ && onVisibility) onVisibility(true);
        }
        ReleasePicture();
        Layout();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(l);
        mm->ptMinTrackSize = {LONG(360 * scale_), LONG(240 * scale_)};
        return 0;
    }
    case WM_ENTERSIZEMOVE:
        sizing_ = false;
        wasUserSized_ = userSized_;
        GetWindowRect(h, &sizeStart_);
        return 0;
    case WM_EXITSIZEMOVE:
        if (std::exchange(sizing_, false)) {
            RECT r; GetWindowRect(h, &r);
            static const auto arranged = (BOOL(WINAPI*)(HWND))GetProcAddress(GetModuleHandleW(L"user32.dll"), "IsWindowArranged");
            if (r.right - r.left == sizeStart_.right - sizeStart_.left && r.bottom - r.top == sizeStart_.bottom - sizeStart_.top) userSized_ = wasUserSized_;   // Esc
            else if (keepSize_ && !(arranged && arranged(h))) SaveSize();   // not a size Windows snapped it to
        }
        SaveSpot();   // the user moved (or sized) the window: that's "where I left it"
        return 0;
    case WM_SIZING:
        userSized_ = sizing_ = true;
        break;
    case WM_HOST_ASSOC:
        ResetOpenApps();
        if (IsVisible() && HasOpenDropdown()) {
            openWith_.clear();
            InvalidateRect(title_, nullptr, FALSE);
            EnumOpenAppsAsync();
        }
        return 0;
    case WM_DPICHANGED: {
        ResetOpenApps();
        scale_ = TestScale() > 0 ? TestScale() : HIWORD(w) / 96.f;
        auto* r = reinterpret_cast<RECT*>(l);
        RECT before{}, after{};
        GetClientRect(h, &before);
        titleSurf_ = {}; canvasSurf_ = {}; infoSurf_ = {}; phBmp_.Reset();
        live_.old.Reset();
        if (cur_) { try { cur_->OnDeviceLost(); } catch (...) {} }
        CreateTextFormats();
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        // SetWindowPos sends WM_SIZE for changed dimensions. A snapped or
        // maximized preview can keep the same pixels at a different scale.
        GetClientRect(h, &after);
        if (EqualRect(&before, &after) && !IsIconic(h)) {
            ReleasePicture();
            Layout();
        }
        if (infoOpen_ && info_) InvalidateRect(info_, nullptr, FALSE);
        return 0;
    }
    case WM_SETTINGCHANGE: case WM_DWMCOLORIZATIONCOLORCHANGED: case WM_SYSCOLORCHANGE: case WM_POWERBROADCAST:
        // Dark mode, accent colour, transparency effects, high contrast, energy saver.
        if (ui::IsLookChange(m, w, l)) ReloadSettings();   // window frame, menus and overlays too
        break;
    case WM_KEYUP: case WM_SYSKEYUP:
        if (repeatKey_ == w) {
            repeatKey_ = 0;
            // Fold taps already queued for this viewer into one signed
            // movement. The short step timer remains the fallback under load.
            if (readOnlyPreview && repeatSteps_)
                Post([this, serial = serial_] { if (serial == serial_ && repeatSteps_) FinishRepeat(); });
            else FinishRepeat();
        }
        break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // A test desktop inherits modifier state at launch but never receives
        // the matching physical key-up. Posted navigation uses bare keys.
        // SetKeyboardState only affects this input queue, never the user.
        if (testMode_ || readOnlyPreview) {
            static const bool posted = _wgetenv(L"PLUTO_TEST_POSTED_KEYS") != nullptr;
            if (posted) {
                BYTE keys[256]{};
                SetKeyboardState(keys);
            }
        }
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        bool repeat = (l & (1 << 30)) != 0;
        keys::g_repeat = repeat;
        if (m == WM_SYSKEYDOWN && w == VK_F4) { Hide(); return 0; }
        if (ui::Flyout::RouteKey((UINT)w)) return 0;   // an open flyout owns the keyboard
        // A row picked in the info panel: Ctrl+C copies that row (instead of the file / the previewer's copy).
        if (infoOpen_ && infoSel_ >= 0 && ctrl && !shift && w == 'C') {
            CopyText(InfoRowText(infoSel_, true));
            SetStatusNote(L"Copied");
            return 0;
        }
        // A previewer with a focused text field (find box, font sample) gets first pick.
        if (cur_ && cur_->IsReady()) {
            try { if (cur_->WantsKey((UINT)w) && cur_->OnKey((UINT)w, ctrl, shift)) return 0; } catch (...) {}
        }
        if (HandleKey((UINT)w, ctrl, shift, repeat)) return 0;
        if (cur_) { try { if (cur_->OnKey((UINT)w, ctrl, shift)) return 0; } catch (...) {} }
        if (!repeat && HandleFallbackKey((UINT)w, ctrl, shift)) return 0;
        break;
    }
    case WM_CHAR:
        if (cur_ && cur_->IsReady()) { try { if (cur_->OnChar((wchar_t)w)) return 0; } catch (...) {} }
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        // Wheel arrives at the focused top-level; route it to the canvas if the cursor is there.
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        HWND under = WindowFromPoint(p);
        if (under == info_ && info_) { SendMessageW(info_, m, w, l); return 0; }
        for (auto& wo : overlays_)
            if (auto o = wo.lock(); o && o->Hwnd() == under) { SendMessageW(under, m, w, l); return 0; }
        // Over the content child (mpv's input window, a preview handler): hand it the wheel, so it works
        // even with Windows' "scroll inactive windows" off. Guarded: DefWindowProc bubbles an unhandled
        // wheel back up to us.
        static bool forwarding = false;
        if (!forwarding && under && under != content_ && IsChild(content_, under)) {
            forwarding = true;
            SendMessageW(under, m, w, l);
            forwarding = false;
            return 0;
        }
        if (under == canvas_ && gridMode_) {
            ScreenToClient(canvas_, &p);
            GridMouse(m, D2D1::Point2F(p.x / scale_, p.y / scale_), w);
            return 0;
        }
        if (under == canvas_ && cur_ && cur_->IsReady() && cur_->DrawsWithD2D()) {
            ScreenToClient(canvas_, &p);
            try { cur_->OnMouse(m, D2D1::Point2F(p.x / scale_, p.y / scale_), w); } catch (...) {}
            return 0;
        }
        break;
    }
    case WM_TIMER:
        if (w == TIMER_STEP) { FinishRepeat(); return 0; }
        if (w == TIMER_SHOW) { ShowNow(); return 0; }
        if (w == kTimerLive) { LiveTick(); return 0; }
        if (w == TIMER_PREV) { if (cur_) { try { cur_->OnTimer(); } catch (...) {} } return 0; }
        if (w == TIMER_LOADING) { KillTimer(h, TIMER_LOADING); ReleasePicture(); Invalidate(); return 0; }
        if (w == kTimerHold) { KillTimer(h, kTimerHold); InvalidateRect(title_, nullptr, FALSE); return 0; }
        if (w == TIMER_INFO) { KillTimer(h, TIMER_INFO); RebuildInfo(); return 0; }
        if (w == TIMER_THUMB) {
            KillTimer(h, TIMER_THUMB);
            phDecided_ = true;
            if (phWic_ && !(cur_ && cur_->IsReady())) { phShow_ = true; ReleasePicture(); Invalidate(); }
            else phWic_.Reset();
            return 0;
        }
        if (w == TIMER_OVERLAY || w == TIMER_OVERLAY_FRAME) { OverlayTick(); return 0; }
        if (w == TIMER_NOTE) { KillTimer(h, TIMER_NOTE); note_.clear(); InvalidateRect(title_, nullptr, FALSE); return 0; }
        if (w == TIMER_GPU_DROP) {
            if (!IsVisible() && KeepReady()) return 0;   // the device stays (Settings > Performance); looked at again in two minutes
            KillTimer(h, TIMER_GPU_DROP);
            if (!IsVisible()) IdleTrim(true);
            return 0;
        }
        if (w == TIMER_IDLE_TRIM) { KillTimer(h, TIMER_IDLE_TRIM); if (!IsVisible()) IdleTrim(); return 0; }
        break;
    case WM_HOST_RUN:
        DrainPosts();
        return 0;
    case WM_HOST_INFO:
        if (infoOpen_) SetTimer(h, TIMER_INFO, kInfoDebounceMs, nullptr);
        return 0;
    case WM_HOST_FAIL:
        if ((UINT)w == serial_ && cur_) {
            const bool again = live_.reloading && curName_ == live_.viewer && RetryReload();   // half written: the old picture stays
            live_.mine = live_.reloading;
            CloseCurrent();
            live_.mine = false;
            if (again) return 0;
            ++candIdx_;
            StartCandidate();
        }
        return 0;
    case WM_CLOSE:
        Hide();
        return 0;
    case WM_CONTEXTMENU: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (l == -1) {   // keyboard (Shift+F10 / menu key): centre of the content
            RECT c = ContentScreenRect();
            p = {(c.left + c.right) / 2, (c.top + c.bottom) / 2};
        }
        ShowContextMenu(p);
        return 0;
    }
    case WM_MOVE:
    case WM_WINDOWPOSCHANGED:
        RepositionOverlays();
        break;
    case WM_ACTIVATEAPP:
        if (!w) ReleasePreviewCapture(h);
        break;
    case WM_CANCELMODE:
        ReleasePreviewCapture(h);
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE) SetFocus(h);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void PreviewHost::EnsureTitleControls() {
    if (titleControls_[1]) return;
    static const wchar_t* const labels[kTitleButtons] = {
        L"", L"Open", L"Toggle full screen", L"Close preview", L"More options",
        L"Quick Edit", L"Play sequence", L"Choose an application", L"Minimize"
    };
    for (int id = 1; id < kTitleButtons; ++id) titleControls_[id] = ui::CreateAccessibleButton(title_, labels[id], id);
    SyncTitleControls();
}

void PreviewHost::SyncTitleControls() {
    for (int id = 1; id < kTitleButtons; ++id) {
        HWND control = titleControls_[id];
        const auto& r = btnRect_[id];
        if (!control || EqualRect(&r, &accessibleBounds_[id])) continue;
        accessibleBounds_[id] = r;
        if (IsRectEmpty(&r)) {
            if (GetFocus() == control) SetFocus(hwnd_);
            ShowWindow(control, SW_HIDE);
        } else SetWindowPos(control, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                            SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
}

void PreviewHost::InvokeTitleButton(int b) {
    if (b == 1) { std::wstring p = CurrentPath(); Hide(); if (!p.empty()) ShellOpen(p); }
    else if (b == 2) ToggleFullscreen();
    else if (b == 8) Minimize();
    else if (b == 3) Hide();
    else if (b == 5) OpenQuickEdit();
    else if (b == 6) PlaySequence();
    else if (b == 7) ShowOpenWithFlyout();
    else if (b == 4) {
        POINT p{btnRect_[4].left, btnRect_[4].bottom};
        ClientToScreen(title_, &p);
        ShowContextMenu(p);
    }
}

LRESULT PreviewHost::OnTitle(UINT m, WPARAM w, LPARAM l) {
    HWND h = title_;
    switch (m) {
    case WM_GETOBJECT:
        if (static_cast<LONG>(l) < 0) EnsureTitleControls();
        break;
    case WM_COMMAND: {
        int id = LOWORD(w);
        if (id > 0 && id < kTitleButtons && HIWORD(w) == BN_CLICKED && l &&
            titleControls_[id] == reinterpret_cast<HWND>(l) && !IsRectEmpty(&btnRect_[id])) {
            InvokeTitleButton(id);
            return 0;
        }
        break;
    }
    case WM_KEYDOWN: {
        if (w == VK_ESCAPE) { SetFocus(hwnd_); InvalidateRect(title_, nullptr, FALSE); return 0; }
        if ((w == VK_LEFT || w == VK_RIGHT || w == VK_TAB) && GetKeyState(VK_CONTROL) >= 0) {
            const bool on = w == VK_RIGHT || (w == VK_TAB && GetKeyState(VK_SHIFT) >= 0);
            static constexpr int order[] = {6, 5, 1, 7, 4, 8, 2, 3};
            for (int i = 0; i < 8; ++i) if (titleControls_[order[i]] == GetFocus()) {
                for (int n = 1; n < 8; ++n) {
                    int id = order[(i + (on ? n : 8 - n)) % 8];
                    if (!IsRectEmpty(&btnRect_[id]) && titleControls_[id]) { SetFocus(titleControls_[id]); break; }
                }
                break;
            }
            return 0;
        }
        return SendMessageW(hwnd_, m, w, l);
    }
    case WM_NCHITTEST: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &p);
        if (TitleButtonAt(p) || PtInRect(&fileHandleRect_, p)) return HTCLIENT;
        return HTTRANSPARENT;   // parent turns it into caption / resize edge
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; BeginPaint(h, &ps);
        if (!hold_.on || NowMs() - hold_.since > 70) PaintTitle();
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: {
        POINT p;
        GetCursorPos(&p); ScreenToClient(h, &p);
        if (PtInRect(&fileHandleRect_, p)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
        break;
    }
    case WM_MOUSEMOVE: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        int b = TitleButtonAt(p);
        if (b != hoverBtn_) { hoverBtn_ = b; InvalidateRect(h, nullptr, FALSE); }
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (hoverBtn_) { hoverBtn_ = 0; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        pressBtn_ = TitleButtonAt(p);
        if (PtInRect(&fileHandleRect_, p)) {
            SetCapture(h);
            filedrag::Arm(h, p, [this, path = CurrentPath()](filedrag::Ticket t) { filedrag::Files(t, {path}, false, this); });
        } else if (pressBtn_) SetCapture(h);
        return 0;
    }
    case WM_CANCELMODE:
        if (GetCapture() == h) ReleaseCapture();
        [[fallthrough]];
    case WM_CAPTURECHANGED:
        pressBtn_ = 0;
        return 0;
    case WM_LBUTTONUP: {
        int pressed = pressBtn_;
        pressBtn_ = 0;
        if (GetCapture() != h) return 0;
        ReleaseCapture();
        int b = TitleButtonAt(POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)});
        if (b && b == pressed) InvokeTitleButton(b);
        return 0;
    }
    case WM_RBUTTONUP: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (TitleButtonAt(p) == 1) { std::wstring path = CurrentPath(); Hide(); if (!path.empty()) ShellOpenWith(path); }
        return 0;
    }
    case WM_SIZE:
        if (titleSurf_.rt) titleSurf_.rt->Resize(D2D1::SizeU(std::max(1, (int)LOWORD(l)), std::max(1, (int)HIWORD(l))));
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

LRESULT PreviewHost::OnCanvas(UINT m, WPARAM w, LPARAM l) {
    HWND h = canvas_;
    switch (m) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
        return SendMessageW(hwnd_, m, w, l);
    case WM_PAINT: {
        PAINTSTRUCT ps; BeginPaint(h, &ps);
        if (!hold_.on) PaintCanvas();   // else: the picture on screen stays
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (canvasSurf_.rt) canvasSurf_.rt->Resize(D2D1::SizeU(std::max(1, (int)LOWORD(l)), std::max(1, (int)HIWORD(l))));
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && cur_ && cur_->IsReady()) {
            POINT p; GetCursorPos(&p); ScreenToClient(h, &p);
            HCURSOR c = nullptr;
            try { c = cur_->CursorAt(D2D1::Point2F(p.x / scale_, p.y / scale_)); } catch (...) {}
            if (c) { SetCursor(c); return TRUE; }
        }
        break;
    case WM_MOUSEMOVE:
        if (!canvasTracking_) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            canvasTracking_ = true;
        }
        [[fallthrough]];
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_MOUSELEAVE: {
        if (m == WM_MOUSELEAVE) canvasTracking_ = false;
        if (m == WM_LBUTTONDOWN && infoSel_ >= 0) { infoSel_ = -1; InvalidateRect(info_, nullptr, FALSE); }
        if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN) {
            if (GetActiveWindow() == hwnd_) SetFocus(hwnd_);
            SetCapture(h);
        }
        if ((m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP) && GetCapture() == h &&
            !(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) ReleaseCapture();
        if (gridMode_ && GridMouse(m, ToDip(l), w)) return 0;
        if (cur_ && cur_->IsReady() && cur_->DrawsWithD2D()) {
            try { if (cur_->OnMouse(m, ToDip(l), w)) return 0; } catch (...) {}
        }
        if (m == WM_LBUTTONDBLCLK) { ToggleFullscreen(); return 0; }
        if (m == WM_RBUTTONUP) {
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ClientToScreen(h, &p);
            ShowContextMenu(p);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &p);
        if (gridMode_) { GridMouse(m, D2D1::Point2F(p.x / scale_, p.y / scale_), w); return 0; }
        if (cur_ && cur_->IsReady() && cur_->DrawsWithD2D()) {
            try { cur_->OnMouse(m, D2D1::Point2F(p.x / scale_, p.y / scale_), w); } catch (...) {}
        }
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace glimpse
