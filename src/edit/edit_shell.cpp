// Pluto - Quick Edit editor shell. See edit_shell.h for the API and the test driver.
#include "ui/strings.h"
#include "edit/edit_shell.h"
#include "core/file_drag.h"
#include "edit/edit_doc.h"
#include "edit/edit_copy_review.h"
#include "edit/edit_quick.h"
#include "edit/edit_save.h"
#include "core/config.h"
#include "core/menu.h"
#include "ui/dialog.h"
#include <commctrl.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <algorithm>
#include <utility>
#include <cmath>
#include <deque>
#include <map>
#include <set>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dcomp.lib")

namespace glimpse::edit {

// ================================================================================ small helpers
D2D1_COLOR_F Rgb(uint32_t rgb, float a) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
uint32_t ToRgb(const D2D1_COLOR_F& c) {
    auto b = [](float v) { return (uint32_t)std::clamp(int(v * 255.f + 0.5f), 0, 255); };
    return (b(c.r) << 16) | (b(c.g) << 8) | b(c.b);
}
std::wstring ExtOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/"), d = p.find_last_of(L'.');
    if (d == std::wstring::npos || (s != std::wstring::npos && d < s)) return L"";
    return ToLower(p.substr(d + 1));
}
std::wstring NameOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
std::wstring DirOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}
double PrivateMB() {
    PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    return pm.PrivateUsage / (1024.0 * 1024.0);
}

namespace {

constexpr UINT WM_APP_RUN = WM_APP + 40;       // lParam = std::function<void()>*
constexpr UINT WM_APP_JOBDONE = WM_APP + 41;
constexpr UINT WM_APP_DESTROY = WM_APP + 42;
constexpr UINT_PTR kTimerAnim = 1, kTimerShow = 2, kTimerNote = 3, kTimerJob = 4, kTimerDrain = 5, kTimerRecovery = 6, kTimerInspector = 7;
constexpr float kCmdH = 48.f, kToolW = 52.f, kPanelW = 296.f, kStatusH = 30.f, kPanelPad = 16.f;

bool g_testMode = false;
std::wstring g_themeOverride;                  // test driver: "dark" / "light"
std::deque<std::wstring> g_answers;            // test driver: answers for the next dialogs
std::wstring g_pendingSaveAs;                  // test driver: next Save as destination
int g_pendingOption = -1;
bool g_testNoConfirm = false;                  // test driver: "Don't ask again" (never written to the ini)
std::function<void(const std::wstring&)> g_testLog;
std::vector<EditorWindow*> g_windows;

void TLog(const std::wstring& s) {
    Log(L"edit: %s", s.c_str());
    if (g_testLog) g_testLog(s);
}

D2D1_RECT_F Inset(D2D1_RECT_F r, float dx, float dy) { return {r.left + dx, r.top + dy, r.right - dx, r.bottom - dy}; }
std::wstring Simplify(const std::wstring& s) {   // "Don't save" -> "dontsave" (test answers / labels)
    std::wstring o;
    for (wchar_t c : s) if (iswalnum(c)) o += (wchar_t)towlower(c);
    return o;
}
std::wstring SysError(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
                   (LPWSTR)&buf, 0, nullptr);
    std::wstring s = buf ? buf : Format(L"error %lu", e);
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L'.')) s.pop_back();
    return s;
}

// HSV <-> RGB for the colour picker (h 0..360, s/v 0..1).
D2D1_COLOR_F HsvToRgb(float h, float s, float v) {
    h = std::fmod(std::max(0.f, h), 360.f) / 60.f;
    int i = int(h);
    float f = h - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i) {
    case 0: return D2D1::ColorF(v, t, p);
    case 1: return D2D1::ColorF(q, v, p);
    case 2: return D2D1::ColorF(p, v, t);
    case 3: return D2D1::ColorF(p, q, v);
    case 4: return D2D1::ColorF(t, p, v);
    default: return D2D1::ColorF(v, p, q);
    }
}
void RgbToHsv(const D2D1_COLOR_F& c, float& h, float& s, float& v) {
    float mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b}), d = mx - mn;
    v = mx;
    s = mx > 0 ? d / mx : 0;
    if (d <= 1e-6f) { h = 0; return; }
    if (mx == c.r) h = 60.f * std::fmod((c.g - c.b) / d, 6.f);
    else if (mx == c.g) h = 60.f * ((c.b - c.r) / d + 2.f);
    else h = 60.f * ((c.r - c.g) / d + 4.f);
    if (h < 0) h += 360.f;
}

// ---- one D3D11 / D2D device shared by all editor windows, released with the last one.
struct SharedDevice {
    ComPtr<ID2D1Factory1> factory;
    ComPtr<IDWriteFactory> dw;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1Device> d2d;
    ComPtr<IDXGIFactory2> dxgi;
    int refs = 0;
    int generation = 1;
} g_dev;

bool CreateD3D(bool warp, ComPtr<ID3D11Device>& out) {
    static const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                           D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fl,
                                   _countof(fl), D3D11_SDK_VERSION, &out, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                           fl + 1, _countof(fl) - 1, D3D11_SDK_VERSION, &out, nullptr, nullptr);
    return SUCCEEDED(hr);
}

bool EnsureFactories() {
    if (!g_dev.factory) {
        D2D1_FACTORY_OPTIONS o{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &o,
                                     reinterpret_cast<void**>(g_dev.factory.GetAddressOf())))) return false;
    }
    if (!g_dev.dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                reinterpret_cast<IUnknown**>(g_dev.dw.GetAddressOf())))) return false;
    return true;
}

bool EnsureSharedDevice() {
    if (g_dev.d2d) return true;
    if (!EnsureFactories()) return false;
    bool warp = CfgBool(L"software_render", false);
    if (!CreateD3D(warp, g_dev.d3d) && (warp || !CreateD3D(true, g_dev.d3d))) return false;
    ComPtr<IDXGIDevice1> xd;
    if (FAILED(g_dev.d3d.As(&xd))) return false;
    xd->SetMaximumFrameLatency(1);   // low input latency while dragging
    if (FAILED(g_dev.factory->CreateDevice(xd.Get(), &g_dev.d2d))) return false;
    ComPtr<IDXGIAdapter> ad;
    xd->GetAdapter(&ad);
    if (!ad || FAILED(ad->GetParent(IID_PPV_ARGS(&g_dev.dxgi)))) return false;
    return true;
}

void DropSharedDevice() {
    // D3D11 destroys resources lazily: flush so the memory really goes away with the device.
    if (g_dev.d3d) {
        ComPtr<ID3D11DeviceContext> ic;
        g_dev.d3d->GetImmediateContext(&ic);
        if (ic) { ic->ClearState(); ic->Flush(); }
    }
    g_dev.d2d.Reset();
    g_dev.dxgi.Reset();
    g_dev.d3d.Reset();
    ++g_dev.generation;
}

// ---- IFileDialog events: show only the option combo of the selected file type.
class DialogEvents final : public IFileDialogEvents, public IFileDialogControlEvents {
public:
    DialogEvents(std::vector<int> groupOfType) : groups_(std::move(groupOfType)) {}
    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == __uuidof(IFileDialogEvents)) { *ppv = static_cast<IFileDialogEvents*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IFileDialogControlEvents)) { *ppv = static_cast<IFileDialogControlEvents*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --refs_; if (!r) delete this; return r; }
    // IFileDialogEvents
    HRESULT STDMETHODCALLTYPE OnFileOk(IFileDialog*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFolderChanging(IFileDialog*, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFolderChange(IFileDialog*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSelectionChange(IFileDialog*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnShareViolation(IFileDialog*, IShellItem*, FDE_SHAREVIOLATION_RESPONSE*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnTypeChange(IFileDialog* fd) override { Sync(fd); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnOverwrite(IFileDialog*, IShellItem*, FDE_OVERWRITE_RESPONSE*) override { return S_OK; }
    // IFileDialogControlEvents
    HRESULT STDMETHODCALLTYPE OnItemSelected(IFileDialogCustomize*, DWORD, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnButtonClicked(IFileDialogCustomize*, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnCheckButtonToggled(IFileDialogCustomize*, DWORD, BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnControlActivating(IFileDialogCustomize*, DWORD) override { return S_OK; }

    void Sync(IFileDialog* fd) {
        UINT t = 1;
        fd->GetFileTypeIndex(&t);
        ComPtr<IFileDialogCustomize> c;
        if (FAILED(fd->QueryInterface(IID_PPV_ARGS(&c)))) return;
        for (size_t i = 0; i < groups_.size(); ++i)
            if (groups_[i] >= 0) c->SetControlState(groups_[i], (i + 1 == t) ? CDCS_ENABLEDVISIBLE : CDCS_INACTIVE);
    }
private:
    std::atomic<ULONG> refs_{1};
    std::vector<int> groups_;   // per file type: visual group id or -1
};

} // namespace

std::wstring SysErrorText(DWORD e) { return SysError(e); }

bool TestMode() { return g_testMode; }

// ================================================================================ Job / Undo
void Job::Progress(float f, const std::wstring& text) {
    progress_ = std::clamp(f, 0.f, 1.f);
    if (!text.empty()) { std::lock_guard<std::mutex> l(mx_); text_ = text; }
}

void UndoStack::Push(Entry e) {
    e.at = NowMs();
    if (!e.mergeKey.empty() && pos_ > 0 && pos_ == list_.size() && list_[pos_ - 1].mergeKey == e.mergeKey &&
        e.at - list_[pos_ - 1].at < 1500 && savedPos_ != pos_) {
        list_[pos_ - 1].redo = std::move(e.redo);   // keep the oldest undo, newest redo
        list_[pos_ - 1].at = e.at;
        return;
    }
    list_.resize(pos_);                             // drop the redo branch
    if (savedPos_ > pos_) savedValid_ = false;      // the saved state is no longer reachable
    list_.push_back(std::move(e));
    pos_ = list_.size();
    constexpr size_t kMax = 200;
    constexpr size_t kPayloadLimit = 32u << 20;
    size_t payload = 0;
    if (list_.back().retainedBytes)
        for (const auto& item : list_) payload += item.retainedBytes;
    while (list_.size() > kMax || (payload > kPayloadLimit && list_.size() > 1)) {
        if (payload) payload -= list_.front().retainedBytes;
        list_.erase(list_.begin());
        --pos_;
        if (savedPos_ == 0) savedValid_ = false; else --savedPos_;
    }
}
bool UndoStack::Undo() {
    if (!CanUndo()) return false;
    --pos_;
    if (list_[pos_].undo) list_[pos_].undo();
    list_[pos_].mergeKey.clear();   // never merge into an entry that was undone
    return true;
}
bool UndoStack::Redo() {
    if (!CanRedo()) return false;
    if (list_[pos_].redo) list_[pos_].redo();
    ++pos_;
    return true;
}

// ================================================================================ Panel
struct PanelItem {
    enum Kind { Section, Label, Slider, Toggle, Dropdown, Segmented, Swatches, Numbers, Buttons, Gap, Histogram, Readouts } kind = Label;
    std::vector<unsigned> bins;
    std::vector<std::pair<std::wstring, std::wstring>> values;
    std::wstring label;
    bool dim = true;
    // slider
    float vmin = 0, vmax = 1, value = 0, step = 0, def = NAN;
    std::function<std::wstring(float)> fmt;
    std::function<void(float, bool)> onSlide;
    ui::Slider slider;
    // toggle
    ui::Toggle toggle;
    std::function<void(bool)> onToggle;
    // dropdown / segmented
    std::vector<std::wstring> options;
    std::vector<Panel::Seg> segs;
    int sel = 0;
    std::function<void(int)> onSelect;
    std::vector<ui::Button> btns;
    // swatches
    std::vector<D2D1_COLOR_F> colors;
    D2D1_COLOR_F color{};
    std::function<void(D2D1_COLOR_F, bool)> onColor;
    bool pickerOpen = false;
    float hh = 0, ss = 1, vv = 1;
    int pickDrag = 0;   // 1 = SV square, 2 = hue bar
    // numbers / buttons
    std::vector<Panel::Num> nums;
    std::vector<Panel::Btn> buttons;
    float gap = 8;
    // layout (panel content coordinates, DIPs)
    float y = 0, h = 0, contentY = 0;
    D2D1_RECT_F ctl{};                    // main control rect
    std::vector<D2D1_RECT_F> sub;         // segments / swatches / number boxes / buttons
    D2D1_RECT_F sv{}, hue{}, hex{};
};

void Panel::Readouts(std::vector<std::pair<std::wstring, std::wstring>> values) {
    if (values.empty()) return;
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Readouts;
    it->values = std::move(values);
    items.push_back(std::move(it));
}
void Panel::Section(const std::wstring& t) {
    auto it = std::make_unique<PanelItem>(); it->kind = PanelItem::Section; it->label = t; items.push_back(std::move(it));
}
void Panel::Label(const std::wstring& t, bool dim) {
    auto it = std::make_unique<PanelItem>(); it->kind = PanelItem::Label; it->label = t; it->dim = dim; items.push_back(std::move(it));
}
void Panel::Slider(const std::wstring& label, float vmin, float vmax, float value, std::function<std::wstring(float)> fmt,
                   std::function<void(float, bool)> f, float step, float def) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Slider; it->label = label; it->vmin = vmin; it->vmax = vmax > vmin ? vmax : vmin + 1;
    it->value = std::clamp(value, it->vmin, it->vmax); it->fmt = std::move(fmt); it->onSlide = std::move(f);
    it->step = step; it->def = def;
    it->slider.value = (it->value - it->vmin) / (it->vmax - it->vmin);
    items.push_back(std::move(it));
}
void Panel::Toggle(const std::wstring& label, bool on, std::function<void(bool)> f) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Toggle; it->label = label; it->toggle.on = on; it->toggle.knob.Jump(on ? 1.f : 0.f);
    it->onToggle = std::move(f);
    items.push_back(std::move(it));
}
void Panel::Dropdown(const std::wstring& label, std::vector<std::wstring> options, int sel, std::function<void(int)> f) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Dropdown; it->label = label; it->options = std::move(options);
    it->sel = std::clamp(sel, 0, std::max(0, (int)it->options.size() - 1)); it->onSelect = std::move(f);
    it->btns.resize(1);
    items.push_back(std::move(it));
}
void Panel::Segmented(const std::wstring& label, std::vector<Seg> segs, int sel, std::function<void(int)> f) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Segmented; it->label = label; it->segs = std::move(segs); it->sel = sel; it->onSelect = std::move(f);
    it->btns.resize(it->segs.size());
    items.push_back(std::move(it));
}
void Panel::Swatches(const std::wstring& label, std::vector<D2D1_COLOR_F> colors, D2D1_COLOR_F current,
                     std::function<void(D2D1_COLOR_F, bool)> f) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Swatches; it->label = label; it->colors = std::move(colors); it->color = current;
    it->onColor = std::move(f);
    RgbToHsv(current, it->hh, it->ss, it->vv);
    items.push_back(std::move(it));
}
void Panel::Numbers(std::vector<Num> fields) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Numbers; it->nums = std::move(fields);
    for (auto& n : it->nums) it->label += (it->label.empty() ? L"" : L"|") + n.label;
    items.push_back(std::move(it));
}
void Panel::TextBox(const std::wstring& label, const std::wstring& text, std::function<void(const std::wstring&)> onCommit,
                    const std::wstring& placeholder) {
    Num n;
    n.label = label;
    n.isText = true;
    n.text = text;
    n.placeholder = placeholder;
    n.onText = std::move(onCommit);
    Numbers({std::move(n)});
}
void Panel::Buttons(std::vector<Btn> buttons) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Buttons; it->buttons = std::move(buttons); it->btns.resize(it->buttons.size());
    for (auto& b : it->buttons) it->label += (it->label.empty() ? L"" : L"|") + b.text;
    for (size_t i = 0; i < it->buttons.size(); ++i) it->btns[i].enabled = it->buttons[i].Enabled();
    items.push_back(std::move(it));
}
void Panel::Histogram(const std::vector<unsigned>& bins) {
    auto it = std::make_unique<PanelItem>();
    it->kind = PanelItem::Histogram;
    it->bins = bins;
    items.push_back(std::move(it));
}
void Panel::Gap(float h) {
    auto it = std::make_unique<PanelItem>(); it->kind = PanelItem::Gap; it->gap = h; items.push_back(std::move(it));
}

// ================================================================================ EditorWindow::Impl
struct EditorWindow::Impl {
    // device
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID2D1Bitmap1> backBuffer;
    // Subtle / Glass: a composition swap chain with alpha on a DirectComposition visual, so DWM's backdrop shows where the
    // chrome is see-through (an HWND flip-model swap chain is always opaque). Solid: the HWND swap chain as before.
    ComPtr<IDCompositionDevice> comp;
    ComPtr<IDCompositionTarget> compTarget;
    ComPtr<IDCompositionVisual> compVisual;
    bool composed = false;
    void DropSwap() { backBuffer.Reset(); swap.Reset(); compVisual.Reset(); compTarget.Reset(); comp.Reset(); composed = false; }
    int devGen = 0;
    bool holdsDevice = false;
    // layout (window DIPs)
    D2D1_RECT_F cmd{}, tools{}, canvas{}, panel{}, status{};
    bool hasPanel = false, canvasOnly = false;
    // chrome widgets
    bool videoWorkspace = false;
    ui::Button undoB, redoB, saveAsB, saveB, commandsB;
    std::wstring saveText, copyText;       // what the two save buttons say
    int inspectorKey = 0;
    bool composing = false;
    int keyAt = 0;                         // the control that has the keyboard (edit_shell_keys.h), 0 = the content
    bool fromKeys = false;                 // Mouse() was called for a key
    float rnOffset = 0;
    std::vector<Tool> toolList;
    std::vector<ui::Button> toolB;
    ui::Button moreTools;
    std::vector<StatusButton> statusList;
    std::vector<ui::Button> statusB;
    bool inspectorHidden = false;
    std::function<void(bool)> heldStatus;
    void ReleaseStatus() {
        auto held = std::exchange(heldStatus, {});
        if (held) held(false);
    }
    // panel
    Panel pdata;
    std::wstring panelTitle;
    float panelScroll = 0, panelContentH = 0;
    bool panelDirty = true, rebuildPending = false;
    PanelItem* panelCapture = nullptr;     // item that got the button-down
    // rename (name used by the next Save; "" = none) and its inline field
    std::wstring renameTo;
    bool renaming = false;
    std::wstring rnText;
    int rnCaret = 0, rnAnchor = 0;
    ui::Button renameB;
    D2D1_RECT_F nameRect{}, rnRect{};
    // number field focus
    std::wstring focusLabel;               // "Width" (Num label) - survives rebuilds
    doc::TextField field;                  // what is typed there
    bool fieldDrag = false;                // the mouse is selecting in it
    static std::wstring FieldText(const Panel::Num& f) { return f.isText ? f.text : Format(L"%.*f", f.decimals, f.value); }
    void FocusField(const Panel::Num& f) {
        focusLabel = f.label;
        const std::wstring now = FieldText(f);
        field.number = !f.isText;
        field.maxLen = std::max<size_t>(f.isText ? 1000 : 32, now.size());   // looking at a long value must not shorten it
        field.Set(now);   // all selected
        field.focused = true;
        field.cut = fieldDrag = false;
    }
    // input
    enum class Region { None, Cmd, Tools, Canvas, Panel, Status, Overlay } capture = Region::None;
    D2D1_POINT_2F mouse{-1e6f, -1e6f};
    bool tracking = false, canvasHover = false;
    // tooltip
    std::wstring tip, tipShown;
    D2D1_RECT_F tipRect{};
    int tipSide = 0;                       // 0 below, 1 right, 2 above
    double tipSince = 0;
    // status
    std::wstring note, hint;
    bool noteError = false, noteInfo = false;
    // job
    std::wstring jobTitle;
    JobFlags jobFlags = JobFlags::Overlay;
    double jobStart = 0;
    std::thread jobThread;
    bool jobOk = false;
    std::wstring jobErr;
    JobDone jobDone;
    ui::Button cancelB;
    struct Queued { std::wstring title; JobWork work; JobDone done; JobFlags flags; };
    std::deque<Queued> jobQueue;
    bool canReplaceSource = false;
    std::wstring openFailed;              // the reason, for the window that can't show its file
    std::function<void()> afterJobs;       // Save / Save as asked for while a quiet background job ran
    // state
    bool shown = false, contentReady = false, closing = false, closeAfterSave = false, closeAfterJob = false;
    EditFileRevision openedRevision;
    bool animFrame = false, timerOn = false;
    double openedAt = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    // text formats for wrapped labels
    ComPtr<IDWriteTextFormat> wrapFmt, noteFmt;
};

EditorWindow::EditorWindow() : m_(std::make_unique<Impl>()) {}

EditorWindow::~EditorWindow() {
    g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), this), g_windows.end());
    if (g_windows.empty()) NotifyLastEditorClosed();   // --edit process: quit
    if (m_->jobThread.joinable()) { if (job_) job_->Cancel(); m_->jobThread.join(); }
    *m_->alive = false;
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        DestroyWindow(h);
    }
    ReleaseDevice();
}

ID2D1Factory1* EditorWindow::D2D() const { return g_dev.factory.Get(); }
IDWriteFactory* EditorWindow::DWrite() const { return g_dev.dw.Get(); }
const EditFileRevision& EditorWindow::OpenedRevision() const { return m_->openedRevision; }
std::wstring EditorWindow::FileName() const { return NameOf(path_); }
std::wstring EditorWindow::Ext() const { return ExtOf(path_); }
D2D1_POINT_2F EditorWindow::CanvasPoint(D2D1_POINT_2F pt) const {
    return {(pt.x - m_->canvas.left) * ControlScale(), (pt.y - m_->canvas.top) * ControlScale()};
}
D2D1_SIZE_F EditorWindow::CanvasSize() const {
    return {std::max(1.f, (m_->canvas.right - m_->canvas.left) * ControlScale()), std::max(1.f, (m_->canvas.bottom - m_->canvas.top) * ControlScale())};
}
D2D1_COLOR_F EditorWindow::CanvasBackground() const { return theme_.canvas; }

// ================================================================================ creation
bool Launch(std::unique_ptr<EditorWindow> ed, const EditorContext& ctx) {
    if (!ed) return false;
    double t0 = NowMs();
    EditorWindow* w = ed.release();
    w->m_->openedAt = t0;
    if (!w->Create(ctx)) { delete w; return false; }
    return true;   // the window owns itself from here (deleted in WM_NCDESTROY)
}

void EditorWindow::LoadTheme() {
    const bool dark = g_themeOverride.empty() ? AppUsesDark() : g_themeOverride != L"light";
    Theme th = ui::MakeTheme(dark, g_dev.dw.Get(), true);   // chrome theme: may show the backdrop; the canvas stays opaque
    bool changed = th.dark != theme_.dark || th.backdrop != theme_.backdrop || !theme_.uiFont;
    theme_ = th;
    m_->wrapFmt.Reset(); m_->noteFmt.Reset();
    m_->panelDirty = true;
    if (changed && hwnd_) { ApplyCaption(); SetMenuDarkMode(theme_.dark, hwnd_); OnThemeChanged(); }
}

void EditorWindow::ApplyCaption() {
    if (!hwnd_) return;
    // Solid: caption = command bar colour. Subtle / Glass: caption and chrome on the DWM backdrop.
    if (!ui::ApplyWindowLook(hwnd_, theme_) && theme_.backdrop) {   // DWM said no: solid
        theme_ = ui::MakeTheme(theme_.dark, g_dev.dw.Get(), false);
        ui::ApplyWindowLook(hwnd_, theme_);
    }
}

void EditorWindow::UpdateTitle() {
    if (!hwnd_) return;
    std::wstring t = (undo_.Dirty() ? L"● " : L"") + DisplayName() + L" – Pluto Quick Edit";
    SetWindowTextW(hwnd_, t.c_str());
}

bool EditorWindow::Create(const EditorContext& ctx) {
    ctx_ = ctx;
    path_ = ctx.path;
    if (!EnsureFactories()) return false;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_)))) return false;
    LoadTheme();
    HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* cls = L"PlutoQuickEdit";
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(inst, cls, &wc)) {
        wc = WNDCLASSEXW{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = WndProcStatic;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        wc.lpszClassName = cls;
        if (!RegisterClassExW(&wc)) return false;
    }
    // Centre on the monitor under the cursor, remembered size (DIPs) at that monitor's DPI.
    POINT cur{}; GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    if (ctx.owner && IsWindow(ctx.owner) && IsWindowVisible(ctx.owner)) mon = MonitorFromWindow(ctx.owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(mon, &mi);
    UINT mdx = 96, mdy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto f = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor")) f(mon, 0, &mdx, &mdy);
    if (TestScale() > 0) mdx = UINT(TestScale() * 96);
    float s = mdx / 96.f;
    RECT wa = mi.rcWork;
    int waW = wa.right - wa.left, waH = wa.bottom - wa.top;
    int dw = int(waW / s * 0.78f), dh = int(waH / s * 0.84f);
    dw = std::clamp(dw, 900, 1600); dh = std::clamp(dh, 620, 1060);
    bool maximized = false;
    {   // edit.window=x,y,w,h[,max] - we only reuse w/h (DIPs) + max; the position always follows the cursor.
        std::wstring v = CfgStr(L"edit.window", L"");
        int x = 0, y = 0, w = 0, h = 0, mx = 0;
        if (swscanf_s(v.c_str(), L"%d,%d,%d,%d,%d", &x, &y, &w, &h, &mx) >= 4 && w >= 600 && h >= 400) { dw = w; dh = h; maximized = mx != 0; }
    }
    int w = std::min(int(dw * s), waW), h = std::min(int(dh * s), waH);
    int x = wa.left + (waW - w) / 2, y = wa.top + (waH - h) / 2;
    // No redirection bitmap: everything is presented by the swap chain (HWND or, with a backdrop, DirectComposition).
    hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, cls, L"Pluto Quick Edit", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    requestedText_ = ui::TextScale();
    dpi_ = TestScale() > 0 ? UINT(TestScale() * 96) : GetDpiForWindow(hwnd_);
    scale_ = dpi_ / 96.f;
    BOOL cloak = TRUE;   // no white flash: stay cloaked until the first frame is presented
    DwmSetWindowAttribute(hwnd_, 13 /*DWMWA_CLOAK*/, &cloak, sizeof cloak);
    ApplyCaption();
    SetMenuDarkMode(theme_.dark, hwnd_);
    UpdateTitle();
    g_windows.push_back(this);
    ui::DescribeWindow(hwnd_, {L"Pluto editor", ui::TreeKind::Window, [this](std::vector<ui::Node>& out) { Describe(out); },
                               [this](int id, ui::NodeAct act, double number, const std::wstring& text) { ActOn(id, act, number, text); }});
    m_->toolList = Tools();
    m_->toolB.assign(m_->toolList.size(), ui::Button{});
    if (maximized) ShowWindow(hwnd_, SW_MAXIMIZE), ShowWindow(hwnd_, SW_HIDE);
    Layout();
    if (SaveInPlace()) {
        OpenContent();
    } else {
        // Capture the revision before any loader reads the file. Metadata can be slow on a share.
        auto revision = std::make_shared<EditFileRevision>();
        RunJob(L"Checking the original", [path = path_, revision](Job&, std::wstring&) {
            *revision = ReadEditFileRevision(path);
            return true;
        }, [this, revision](bool, bool cancelled, const std::wstring&) {
            if (cancelled) return;
            m_->openedRevision = *revision;
            OpenContent();
        }, JobFlags::Quiet);
    }
    return true;
}

void EditorWindow::OpenContent() {
    std::wstring err;
    bool ok = false;
    try { ok = OnOpen(err); } catch (...) { ok = false; err = L"unexpected error"; }
    if (!ok) {
        Log(L"edit: can't open %s: %s", path_.c_str(), err.c_str());
        TLog(L"open failed: " + err);
        DoClose();
        return;
    }
    if (m_->toolList.size() && tool_ < 0) SetTool(m_->toolList.front().id);
    RebuildPanel();
    SetTimer(hwnd_, kTimerShow, 150, nullptr);   // show even if the content is still loading
    if (m_->contentReady) ShowNow();
}

void EditorWindow::OpenFailed(const std::wstring& why) {
    std::wstring s = why.empty() ? L"It may be damaged or of a kind that Pluto can't edit" : why;
    s[0] = wchar_t(towupper(s[0]));
    if (s.back() != L'.') s += L'.';
    m_->openFailed = s;
    m_->toolList.clear();
    m_->toolB.clear();
    Log(L"edit: couldn't open %s: %s", path_.c_str(), why.c_str());
    TLog(L"error: Couldn't open " + FileName() + L": " + why);
    ui::Announce(hwnd_, FileName() + L" can't be opened. " + s);
    RebuildPanel();
    Layout();
    Invalidate();
}
const wchar_t* EditorWindow::Blocked() const { return m_->openFailed.empty() ? SaveBlockedReason() : L"This file can't be opened."; }

void EditorWindow::ContentReady() {
    bool first = !m_->contentReady;
    m_->contentReady = true;
    m_->canReplaceSource = !NewCopyOnly() && FormatForExt(Ext()) >= 0;
    if (first && m_->shown) TLog(Format(L"content ready %.1f ms after open", NowMs() - m_->openedAt));
    if (!hwnd_ || m_->shown) { Invalidate(); return; }
    ShowNow();
}

void EditorWindow::ShowNow() {
    if (!hwnd_ || m_->shown || m_->closing) return;
    m_->shown = true;
    KillTimer(hwnd_, kTimerShow);
    EnsureDevice();
    Layout();
    Draw(nullptr, true);
    bool maxed = IsZoomed(hwnd_) != FALSE;
    if (g_testMode) ShowWindow(hwnd_, maxed ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE);
    else {
        ShowWindow(hwnd_, maxed ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
        SetForegroundWindow(hwnd_);
    }
    Draw(nullptr, true);
    BOOL cloak = FALSE;
    DwmSetWindowAttribute(hwnd_, 13 /*DWMWA_CLOAK*/, &cloak, sizeof cloak);
    double ms = NowMs() - m_->openedAt;
    Log(L"edit: %s shown in %.1f ms (content %s)", FileName().c_str(), ms, m_->contentReady ? L"ready" : L"loading");
    TLog(Format(L"window shown %.1f ms after open", ms));
}

// ================================================================================ device
bool EditorWindow::EnsureDevice() {
    if (dc_ && m_->devGen == g_dev.generation && g_dev.d2d) return EnsureSwapChain();
    if (dc_) {   // device was lost (or replaced) since we drew
        dc_.Reset(); m_->DropSwap();
        OnDeviceLost();
    }
    if (!EnsureSharedDevice()) return false;
    if (!m_->holdsDevice) { m_->holdsDevice = true; ++g_dev.refs; }
    m_->devGen = g_dev.generation;
    if (FAILED(g_dev.d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc_))) return false;
    dc_->SetDpi((float)dpi_, (float)dpi_);
    dc_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return EnsureSwapChain();
}

bool EditorWindow::EnsureSwapChain() {
    if (!hwnd_ || !dc_) return false;
    RECT rc; GetClientRect(hwnd_, &rc);
    UINT w = std::max<LONG>(1, rc.right), h = std::max<LONG>(1, rc.bottom);
    bool want = theme_.backdrop != 0;
    if (m_->swap && m_->composed != want) { dc_->SetTarget(nullptr); m_->DropSwap(); }   // style changed while open
    if (!m_->swap) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = w; d.Height = h;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (want) {
            d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            d.Scaling = DXGI_SCALING_STRETCH;
            ComPtr<IDXGIDevice> xd;
            bool ok = SUCCEEDED(g_dev.d3d.As(&xd)) &&
                      SUCCEEDED(g_dev.dxgi->CreateSwapChainForComposition(g_dev.d3d.Get(), &d, nullptr, &m_->swap)) &&
                      SUCCEEDED(DCompositionCreateDevice(xd.Get(), IID_PPV_ARGS(&m_->comp))) &&
                      SUCCEEDED(m_->comp->CreateTargetForHwnd(hwnd_, TRUE, &m_->compTarget)) &&
                      SUCCEEDED(m_->comp->CreateVisual(&m_->compVisual)) && SUCCEEDED(m_->compVisual->SetContent(m_->swap.Get())) &&
                      SUCCEEDED(m_->compTarget->SetRoot(m_->compVisual.Get())) && SUCCEEDED(m_->comp->Commit());
            if (ok) m_->composed = true;
            else {   // no composition: solid look on the HWND swap chain
                Log(L"edit: composition swap chain failed, solid window");
                m_->DropSwap();
                theme_ = ui::MakeTheme(theme_.dark, g_dev.dw.Get(), false);
                ui::ApplyWindowLook(hwnd_, theme_);
                want = false;
            }
        }
        if (!want) {
            d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            d.Scaling = DXGI_SCALING_NONE;
            if (FAILED(g_dev.dxgi->CreateSwapChainForHwnd(g_dev.d3d.Get(), hwnd_, &d, nullptr, nullptr, &m_->swap))) {
                d.Scaling = DXGI_SCALING_STRETCH;
                if (FAILED(g_dev.dxgi->CreateSwapChainForHwnd(g_dev.d3d.Get(), hwnd_, &d, nullptr, nullptr, &m_->swap))) return false;
            }
            g_dev.dxgi->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
        }
    } else {
        DXGI_SWAP_CHAIN_DESC1 d{};
        m_->swap->GetDesc1(&d);
        if (d.Width != w || d.Height != h) {
            dc_->SetTarget(nullptr);
            m_->backBuffer.Reset();
            if (FAILED(m_->swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) { m_->swap.Reset(); return EnsureSwapChain(); }
        }
    }
    if (!m_->backBuffer) {
        ComPtr<IDXGISurface> surf;
        if (FAILED(m_->swap->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;
        auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                             D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, m_->composed ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
                                             (float)dpi_, (float)dpi_);
        if (FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_->backBuffer))) return false;
    }
    return true;
}

void EditorWindow::ReleaseDevice() {
    if (dc_) dc_->SetTarget(nullptr);
    m_->DropSwap();
    dc_.Reset();
    if (m_->holdsDevice) {
        m_->holdsDevice = false;
        if (--g_dev.refs <= 0) {
            // Last editor closed: let everything go (the resident process returns to its idle footprint).
            g_dev.refs = 0;
            DropSharedDevice();
            if (g_windows.size() <= 1) g_dev.factory.Reset();
        }
    }
}

EditorWindow::OffscreenDevice::~OffscreenDevice() {
    if (dc) dc->SetTarget(nullptr);
    dc.Reset();
    device.Reset();
    if (d3d) {
        ComPtr<ID3D11DeviceContext> ic;
        d3d->GetImmediateContext(&ic);
        if (ic) { ic->ClearState(); ic->Flush(); }
    }
    d3d.Reset();
    factory.Reset();
}

bool EditorWindow::OffscreenDevice::Create(bool forceWarp) {
    D2D1_FACTORY_OPTIONS o{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &o,
                                 reinterpret_cast<void**>(factory.GetAddressOf())))) return false;
    bool warp = forceWarp || CfgBool(L"software_render", false);
    if (!CreateD3D(warp, d3d) && (warp || !CreateD3D(true, d3d))) return false;
    ComPtr<IDXGIDevice> xd;
    if (FAILED(d3d.As(&xd)) || FAILED(factory->CreateDevice(xd.Get(), &device))) return false;
    if (FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return false;
    maxBitmap = dc->GetMaximumBitmapSize();
    return true;
}

// ================================================================================ layout
void EditorWindow::SetCanvasOnly(bool on) {
    m_->canvasOnly = on;
    Layout();
    Invalidate();
}

void EditorWindow::Layout() {
    if (!hwnd_) return;
    RECT rc; GetClientRect(hwnd_, &rc);
    const float previous = scale_;
    // Preserve space for the compact command bar and a usable document at minimum size.
    const float room = std::min(rc.right / 416.f, rc.bottom / 268.f);
    scale_ = std::max(Scale(), std::min(Scale() * requestedText_, room));
    float W = rc.right / scale_, H = rc.bottom / scale_;
    bool tools = !m_->toolList.empty();
    m_->hasPanel = !m_->inspectorHidden && !m_->pdata.items.empty();
    m_->cmd = {0, 0, W, kCmdH};
    m_->status = {0, H - kStatusH, W, H};
    const bool labels = tools && m_->toolList.front().railLabel && W >= 810 && H >= 540;
    m_->tools = {0, kCmdH, tools ? (labels ? 92.f : kToolW) : 0.f, H - kStatusH};
    float pw = m_->hasPanel ? std::min(kPanelW, std::max(200.f, W * 0.34f)) : 0.f;
    m_->panel = {W - pw, kCmdH, W, H - kStatusH};
    D2D1_RECT_F old = m_->canvas;
    m_->canvas = {m_->videoWorkspace ? 0.f : m_->tools.right, kCmdH,
                  m_->videoWorkspace ? W : m_->panel.left, H - kStatusH};
    if (m_->canvasOnly) {
        m_->canvas = {0, 0, W, H};
        m_->hasPanel = false;
    }
    if (m_->canvas.right < m_->canvas.left) m_->canvas.right = m_->canvas.left;
    if (m_->canvas.bottom < m_->canvas.top) m_->canvas.bottom = m_->canvas.top;
    // DrawChrome measures command labels after loading, when the editor knows
    // whether this file can be replaced. The same rectangles drive hit tests.
    LayoutTools();
    // status buttons (right aligned)
    ui::Painter mp(nullptr, theme_, DWrite());
    float sx = W - ui::Tok::S2;
    m_->statusB.resize(m_->statusList.size());
    for (size_t i = m_->statusList.size(); i-- > 0;) {
        auto& sb = m_->statusList[i];
        float bw = sb.text.empty() ? 28.f : std::ceil(mp.MeasureText(sb.text, ui::Tok::Caption)) + ui::Tok::S4;
        m_->statusB[i].rect = {sx - bw, H - kStatusH + 3, sx, H - 3};
        sx -= bw + 2;
    }
    m_->panelDirty = true;
    if (m_->videoWorkspace || previous != scale_ || old.right - old.left != m_->canvas.right - m_->canvas.left || old.bottom - old.top != m_->canvas.bottom - m_->canvas.top)
        OnCanvasResize(CanvasSize());
}

void EditorWindow::UseVideoWorkspace() {
    m_->videoWorkspace = true;
    Layout();
}
D2D1_RECT_F EditorWindow::DockAboveTimeline(float divider) {
    const float s = ControlScale();
    if (m_->canvasOnly || !m_->videoWorkspace) return {0, 0, CanvasSize().width, divider};
    const float bottom = m_->canvas.top + divider / s;
    if (m_->panel.bottom != bottom || m_->tools.bottom != bottom) {
        m_->panel.bottom = m_->tools.bottom = bottom;
        LayoutTools();
        m_->panelDirty = true;
    }
    return {m_->tools.right * s, 0, m_->panel.left * s, divider};
}
void EditorWindow::ShowPanelStart() {
    m_->panelScroll = 0;
    m_->panelDirty = true;
    Invalidate();
}

void EditorWindow::LayoutTools() {
    const auto& tools = m_->toolList;
    float y = kCmdH + 8, bottom = m_->tools.bottom - 4;
    if (!tools.empty() && tools.front().railLabel) {
        // Each group occupies one slot. The active child takes its parent's
        // rectangle, so the menu, the visual selection and hit testing agree.
        std::vector<size_t> slots;
        size_t active = 0;
        for (size_t i = 0; i < tools.size(); ++i) {
            if (!tools[i].group) slots.push_back(i);
            if (tools[i].id == tool_) active = i;
        }
        if (tools[active].group)
            for (auto& i : slots) if (tools[i].id == tools[active].group) i = active;
        const float step = m_->tools.right > kToolW ? 54.f : 42.f;
        const size_t n = std::min(slots.size(), size_t(std::max(1, int((bottom - y) / step) - 1)));
        if (std::find(slots.begin(), slots.begin() + n, active) == slots.begin() + n) slots[n - 1] = active;
        for (auto& b : m_->toolB) b.rect = {};
        auto next = [&] {
            float top = y; y += step;
            return D2D1_RECT_F{4, top, m_->tools.right - 4, y - 3};
        };
        for (size_t i = 0; i < n; ++i) m_->toolB[slots[i]].rect = next();
        m_->moreTools.rect = next();
        return;
    }
    size_t visible = 0;
    for (size_t i = 0; i < tools.size(); ++i) {
        const float top = y + (i && tools[i].separatorBefore ? 9.f : 0.f);
        // If more tools follow, leave room for either the next button or More.
        if (top + 40 + (i + 1 < tools.size() ? 44 : 0) > bottom) break;
        m_->toolB[i].rect = {6, top, kToolW - 6, top + 40};
        ++visible;
        y = top + 44;
    }
    if (visible == tools.size()) { m_->moreTools = {}; return; }
    for (size_t i = visible; i < tools.size(); ++i) {
        m_->toolB[i] = {};
        if (visible && tools[i].id == tool_) {
            m_->toolB[i].rect = m_->toolB[visible - 1].rect;
            m_->toolB[visible - 1] = {};
        }
    }
    m_->moreTools.rect = {6, y, kToolW - 6, y + 40};
}

void EditorWindow::ShowTools() {
    if (m_->toolList.empty() || m_->canvasOnly) return;
    Menu menu;
    for (size_t i = 0; i < m_->toolList.size(); ++i) {
        const auto& t = m_->toolList[i];
        if (t.separatorBefore && i) menu.Separator();
        menu.Add(UINT(i + 1), MenuLiteral(t.label), t.action ? keys::First(t.action) : std::wstring{}, true, t.id == tool_);
    }
    auto r = m_->moreTools.rect;
    if (r.bottom <= r.top) r = m_->toolB.front().rect;
    POINT pt{LONG(r.right * scale_), LONG(r.top * scale_)};
    ClientToScreen(hwnd_, &pt);
    UINT id = menu.Show(hwnd_, pt);
    if (id && id <= m_->toolList.size()) SetTool(m_->toolList[id - 1].id);
}

// ================================================================================ painting
void EditorWindow::Invalidate() {
    if (!hwnd_) return;
    if (GetCurrentThreadId() == GetWindowThreadProcessId(hwnd_, nullptr)) InvalidateRect(hwnd_, nullptr, FALSE);
    else PostMessageW(hwnd_, WM_APP_RUN, 0, 0);   // lParam 0 = just repaint
}
void EditorWindow::RequestAnimationFrame() { m_->animFrame = true; }

void EditorWindow::Kick() {
    if (hwnd_ && !m_->timerOn) { m_->timerOn = true; ui::SetFrameTimer(hwnd_, kTimerAnim); }   // one tick at the next frame
}

void EditorWindow::Paint() {
    if (!m_->shown) return;
    Draw(nullptr, true);
    ui::DescriptionChanged(hwnd_);
}

bool EditorWindow::Draw(ID2D1Image* target, bool present) {
    if (!EnsureDevice()) return false;
    ID2D1DeviceContext* dc = dc_.Get();
    dc->SetTarget(target ? target : m_->backBuffer.Get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(target ? theme_.bg : theme_.page);   // offscreen captures: the page colour stands in for the backdrop
    m_->animFrame = false;
    // canvas
    D2D1_RECT_F cv = m_->canvas;
    const float text = ControlScale();
    cv = {cv.left * text, cv.top * text, cv.right * text, cv.bottom * text};
    if (cv.right > cv.left && cv.bottom > cv.top) {
        dc->PushAxisAlignedClip(cv, D2D1_ANTIALIAS_MODE_ALIASED);
        {
            ComPtr<ID2D1SolidColorBrush> b;
            dc->CreateSolidColorBrush(CanvasBackground(), &b);
            dc->FillRectangle(cv, b.Get());
        }
        dc->SetTransform(D2D1::Matrix3x2F::Translation(cv.left, cv.top));
        const D2D1_SIZE_F area{cv.right - cv.left, cv.bottom - cv.top};
        if (!m_->openFailed.empty()) {
            ui::Painter p(dc, theme_, g_dev.dw.Get());
            const float mid = area.height / 2, side = ui::Tok::S4, w = area.width - side;
            p.Glyph(0xE783 /*Error*/, {side, mid - 76, w, mid - 36}, 32.f, theme_.textDim);
            p.Text(L"This file can't be opened", {side, mid - 32, w, mid - 4}, ui::Tok::Subtitle, theme_.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            p.Text(m_->openFailed, {side, mid, w, mid + 24}, ui::Tok::Body, theme_.textDim, 1);
        } else try { RenderCanvas(dc, {0, 0, area.width, area.height}); } catch (...) {}
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PopAxisAlignedClip();
    }
    // DirectWrite, wrapping, pointer input and UI Automation share the same chrome grid.
    if (text != 1) dc->SetDpi(96 * scale_, 96 * scale_);
    {
        ui::Painter p(dc, theme_, g_dev.dw.Get());
        if (!m_->canvasOnly) DrawChrome(p);
        if (m_->hasPanel) DrawPanel(p);
        DrawKeyboardFocus(p);
        DrawOverlay(p);
    }
    if (text != 1) dc->SetDpi(float(dpi_), float(dpi_));
    HRESULT hr = dc->EndDraw();
    dc->SetTarget(nullptr);
    if (hr == D2DERR_RECREATE_TARGET) { DropSharedDevice(); Invalidate(); return false; }
    if (present && m_->swap) {
        hr = m_->swap->Present(1, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) { DropSharedDevice(); Invalidate(); return false; }
    }
    // Keep animating while something moves.
    bool anim = m_->animFrame || (job_ && m_->jobFlags != JobFlags::Quiet) || (!m_->tip.empty() && m_->tipShown.empty());
    auto running = [](ui::Button& b) { return b.hoverAnim.Running(); };
    if (!anim) anim = running(m_->undoB) || running(m_->redoB) || running(m_->saveB) || running(m_->saveAsB) || running(m_->cancelB);
    for (auto& b : m_->toolB) anim = anim || running(b);
    anim = anim || running(m_->moreTools) || running(m_->commandsB) || running(m_->renameB);
    for (auto& b : m_->statusB) anim = anim || running(b);
    for (auto& it : m_->pdata.items) {
        anim = anim || it->slider.hoverAnim.Running() || it->toggle.knob.Running();
        for (auto& b : it->btns) anim = anim || running(b);
    }
    if (anim) Kick();
    return true;
}

namespace {
void Tip(ui::Painter& p, ID2D1DeviceContext* dc, const std::wstring& s, const D2D1_RECT_F& anchor, int side) {
    float w = p.MeasureText(s, ui::Tok::Caption) + 2 * ui::Tok::S3, h = 28;
    D2D1_SIZE_F sz = dc->GetSize();
    D2D1_RECT_F r;
    if (side == 1) {
        float cy = (anchor.top + anchor.bottom) / 2;
        r = {anchor.right + 6, cy - h / 2, anchor.right + 6 + w, cy + h / 2};
    } else if (side == 2) {
        float cx = (anchor.left + anchor.right) / 2;
        r = {cx - w / 2, anchor.top - 6 - h, cx + w / 2, anchor.top - 6};
    } else {
        float cx = (anchor.left + anchor.right) / 2;
        r = {cx - w / 2, anchor.bottom + 6, cx + w / 2, anchor.bottom + 6 + h};
    }
    if (r.right > sz.width - 4) { r.left -= r.right - (sz.width - 4); r.right = sz.width - 4; }
    if (r.left < 4) { r.right += 4 - r.left; r.left = 4; }
    p.FillRound(r, ui::Tok::RadiusSm, p.theme.flyout);
    p.StrokeRound(r, ui::Tok::RadiusSm, p.theme.flyoutStroke);
    p.Text(s, r, ui::Tok::Caption, p.theme.text, 1);
}
} // namespace

namespace {
struct OptParts { wchar_t icon = 0; std::wstring name, hint; };
OptParts SplitOption(const std::wstring& s) {
    OptParts o;
    size_t a = 0;
    if (s.size() >= 2 && s[0] == L'\x01') { o.icon = s[1]; a = 2; }
    size_t tab = s.find(L'\t', a);
    o.name = s.substr(a, tab == std::wstring::npos ? std::wstring::npos : tab - a);
    if (tab != std::wstring::npos) o.hint = s.substr(tab + 1);
    return o;
}
} // namespace

void EditorWindow::DrawChrome(ui::Painter& p) {
    const Theme& th = theme_;
    ID2D1DeviceContext* dc = dc_.Get();
    D2D1_COLOR_F line = th.border;
    // ---- command bar
    using namespace ui::Tok;
    const bool copies = HasPendingName() || !m_->canReplaceSource;
    // One button when both would save a copy.
    const bool separate = !SaveInPlace() && (m_->videoWorkspace || (!NewCopyOnly() && (!copies || HasDrafts() || ExportTool() >= 0)) || EditsInProject());
    const wchar_t* copy = ExportTool() >= 0 ? msg::Get(msg::Id::EditExportCopy) : msg::Get(msg::Id::EditSaveCopy);
    const wchar_t* save = m_->videoWorkspace ? L"Project" : EditsInProject() ? msg::Get(msg::Id::EditSaveProject) : NewCopyOnly() ? msg::Get(msg::Id::EditSaveCopy) :
        HasDrafts() ? L"Save" : CopyCommand() ? CopyCommand() : SaveInPlace() ? L"Apply changes" :
        copies ? msg::Get(msg::Id::EditSaveCopy) : msg::Get(msg::Id::EditReplace);
    m_->saveText = save;
    m_->copyText = copy;
    wchar_t glyph = EditsInProject() ? ui::Icon::Save : separate && HasDrafts() ? ui::Icon::ChevronDown : 0;
    float right = m_->cmd.right - S4;
    float sw = p.TextButtonWidth(save, glyph), cw = separate ? p.TextButtonWidth(copy) : 0;
    // Keep the save-a-copy action and filename. On narrow windows the secondary
    // command and history share a menu. Clear hidden buttons, including capture state.
    float space = right - 48 - sw - (separate ? cw + S2 : 0) - 2 * Ctl - S1 - 2 * S3;
    bool compact = space < (m_->videoWorkspace ? 92 : 320);
    auto place = [&](ui::Button& b, float w, float gap = S2) {
        b.rect = {right - w, (kCmdH - Ctl) / 2, right, (kCmdH + Ctl) / 2};
        right -= w + gap;
    };
    if (!compact || !separate) place(m_->saveB, sw);
    else m_->saveB = {};
    if (separate) place(m_->saveAsB, cw);
    else m_->saveAsB = {};
    if (compact) {
        m_->undoB = {}; m_->redoB = {};
        place(m_->commandsB, p.TextButtonWidth(L"More", ui::Icon::ChevronDown));
    } else {
        m_->commandsB = {};
        right -= S1;
        dc->FillRectangle({right, S3, right + 1, kCmdH - S3}, p.Brush(line));
        right -= S3;
        place(m_->redoB, Ctl, S1);
        place(m_->undoB, Ctl);
    }
    float x = 48;
    p.Glyph(Icon(), {S4, 0, S4 + Ctl - S3, kCmdH}, ui::Tok::Icon, th.textDim);
    float maxName = std::max(S4, right - x - S2 - (undo_.Dirty() ? p.BadgeWidth(L"Edited") + S2 : 0));
    bool canRen = CanRename() && m_->contentReady && !job_ && m_->openFailed.empty();
    std::wstring shown = DisplayName();
    if (m_->renaming) {
        // Inline field: the whole name, stem selected first (see BeginRename).
        float fw = std::min(maxName, std::max(180.f, p.MeasureText(m_->rnText, 14.f) + 24));
        D2D1_RECT_F fr{x - 8, kCmdH / 2 - ui::Tok::Ctl / 2, x - 8 + fw, kCmdH / 2 + ui::Tok::Ctl / 2};
        m_->rnRect = fr;
        p.TextField(fr, false, true);
        float caret = p.MeasureText(m_->rnText.substr(0, m_->rnCaret), Body);
        m_->rnOffset = std::max(0.f, caret + 2 * S2 - fw);
        float tx = fr.left + S2 - m_->rnOffset;
        dc->PushAxisAlignedClip({fr.left + 2, fr.top, fr.right - 2, fr.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);
        int a = std::min(m_->rnAnchor, m_->rnCaret), b = std::max(m_->rnAnchor, m_->rnCaret);
        if (a != b) {
            float x0 = tx + p.MeasureText(m_->rnText.substr(0, a), 14.f), x1 = tx + p.MeasureText(m_->rnText.substr(0, b), 14.f);
            p.FillRound({x0, fr.top + 5, x1, fr.bottom - 5}, 0.f, th.selection);
        }
        p.Text(m_->rnText, {tx, fr.top, tx + 12000, fr.bottom}, Body, th.text);
        float cx = tx + caret;
        dc->FillRectangle({cx, fr.top + 6, cx + 1, fr.bottom - 6}, p.Brush(th.text));
        dc->PopAxisAlignedClip();
        m_->nameRect = fr;
        x = fr.right + 10;
        m_->renameB = {};
    } else {
        float nw = std::min(maxName, std::ceil(p.MeasureText(shown, Body, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 2);
        m_->nameRect = {x - S2, S2, x + nw + S2, kCmdH - S2};
        m_->renameB.enabled = canRen;
        m_->renameB.rect = m_->nameRect;
        if (canRen && m_->renameB.hover) {
            p.FillRound(m_->nameRect, RadiusSm, m_->renameB.pressed ? th.subtlePressed : th.subtleHover);
            dc->FillRectangle({x, kCmdH - S3, x + nw, kCmdH - S3 + 1}, p.Brush(th.accent));
        }
        p.Text(shown, {x, 0, x + nw, kCmdH}, Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        x += nw + S4;
    }
    if (undo_.Dirty()) {
        p.Badge({x, kCmdH / 2}, L"Edited", ui::BadgeKind::Accent);
    }
    // Quiet previews should not swallow clicks on history buttons.
    const bool allowHistory = !job_ || m_->jobFlags == JobFlags::Quiet;
    m_->undoB.enabled = undo_.CanUndo() && allowHistory;
    m_->redoB.enabled = undo_.CanRedo() && allowHistory;
    if (!compact) {
        p.IconButton(m_->undoB, ui::Icon::Undo, ui::Tok::Icon);
        p.IconButton(m_->redoB, ui::Icon::Redo, ui::Tok::Icon);
    } else p.TextButton(m_->commandsB, L"More", ui::BtnKind::Subtle, ui::Icon::ChevronDown);
    m_->saveB.enabled = m_->contentReady && !job_ && !Blocked();
    m_->saveAsB.enabled = m_->saveB.enabled && separate;
    if (separate) p.TextButton(m_->saveAsB, copy, ui::BtnKind::Primary);
    if (!compact || !separate) p.TextButton(m_->saveB, save, separate ? ui::BtnKind::Secondary : ui::BtnKind::Primary, glyph);
    dc->FillRectangle({0, kCmdH - 1, m_->cmd.right, kCmdH}, p.Brush(line));

    // ---- tool strip
    if (!m_->toolList.empty()) {
        dc->FillRectangle({m_->tools.right - 1, m_->tools.top, m_->tools.right, m_->tools.bottom}, p.Brush(line));
        auto railButton = [&](ui::Button& b, wchar_t icon, const wchar_t* name, D2D1_COLOR_F tint) {
            if (!name || m_->tools.right <= kToolW) { p.IconButton(b, icon, ui::Tok::Icon, &tint); return; }
            auto r = b.rect;
            if (b.hover) p.FillRound(r, ui::Tok::RadiusSm, b.pressed ? th.subtlePressed : th.subtleHover);
            p.Glyph(icon, {r.left, r.top + 3, r.right, r.top + 29}, ui::Tok::Icon, tint);
            p.Text(name, {r.left, r.top + 27, r.right, r.bottom - 2}, ui::Tok::Caption, tint, 1);
        };
        for (size_t i = 0; i < m_->toolList.size(); ++i) {
            auto& t = m_->toolList[i];
            auto& b = m_->toolB[i];
            if (b.rect.bottom <= b.rect.top) continue;
            if (t.separatorBefore && i && !t.railLabel)
                dc->FillRectangle({14, b.rect.top - 5.5f, kToolW - 14, b.rect.top - 4.5f}, p.Brush(line));
            b.toggled = false;
            bool sel = t.id == tool_;
            if (sel) {
                p.FillRound(b.rect, ui::Tok::RadiusSm, th.subtleHover);
                float cy = (b.rect.top + b.rect.bottom) / 2;
                p.FillRound({b.rect.left, cy - 8, b.rect.left + 3, cy + 8}, 1.5f, th.accent);
            }
            D2D1_COLOR_F tint = sel ? th.accent : th.text;
            railButton(b, t.icon, t.railLabel, tint);
        }
        if (m_->moreTools.rect.bottom > 0) railButton(m_->moreTools, ui::Icon::More, L"More", th.text);
    }

    // ---- status bar
    dc->FillRectangle({0, m_->status.top, m_->status.right, m_->status.top + 1}, p.Brush(line));
    right = m_->statusB.empty() ? m_->status.right - 14 : m_->statusB.front().rect.left - 8;
    std::wstring st = m_->openFailed.empty() ? StatusText() : std::wstring();
    // Keep one useful message when enlarged controls leave room for just a
    // few characters. Notes take precedence, then the file status and hint.
    const float preferred = st.empty() ? 0.f : p.MeasureText(st, ui::Tok::Caption) + 4;
    float stw = std::min(preferred, std::max(0.f, right - 14));
    if ((stw < preferred && stw < 64) || (!m_->note.empty() && right - stw < 256)) stw = 0;
    if (stw > 0) p.Text(st, {right - stw, m_->status.top, right, m_->status.bottom}, ui::Tok::Caption, th.textDim, 2);
    for (size_t i = 0; i < m_->statusList.size(); ++i) {
        auto& sb = m_->statusList[i];
        if (sb.text.empty()) p.IconButton(m_->statusB[i], sb.icon, ui::Tok::Icon);
        else {
            auto& b = m_->statusB[i];
            float h = b.hoverAnim.Value();
            if (h > 0.01f) p.FillRound(b.rect, ui::Tok::RadiusSm, ui::WithAlpha(th.subtleHover, th.subtleHover.a * h));
            p.Text(sb.text, b.rect, ui::Tok::Caption, th.text, 1);
        }
    }
    float lx = 14, lr = right - stw - (stw ? 16 : 0);
    if (!m_->note.empty()) {
        if (m_->noteError) {
            D2D1_COLOR_F red = th.critical;
            p.Glyph(0xE783 /*Error*/, {lx, m_->status.top, lx + 16, m_->status.bottom}, 12.f, red);
            p.Text(m_->note, {lx + 22, m_->status.top, lr, m_->status.bottom}, ui::Tok::Caption, red);
        } else {
            p.Glyph(m_->noteInfo ? ui::Icon::Info : ui::Icon::Check, {lx, m_->status.top, lx + 16, m_->status.bottom}, 12.f, m_->noteInfo ? th.textDim : th.accent);
            p.Text(m_->note, {lx + 22, m_->status.top, lr, m_->status.bottom}, ui::Tok::Caption, th.text);
        }
    } else if (!m_->hint.empty() && lr - lx >= 48) {
        p.Text(m_->hint, {lx, m_->status.top, lr, m_->status.bottom}, ui::Tok::Caption, th.textDim);
    }

    // ---- tooltip (after a short hover delay)
    if (!m_->tip.empty() && !job_) {
        if (NowMs() - m_->tipSince > 450) {
            m_->tipShown = m_->tip;
            Tip(p, dc, m_->tip, m_->tipRect, m_->tipSide);
        } else m_->tipShown.clear();
    }
}

// ---- panel layout + painting -------------------------------------------------------------------
namespace {
float WrappedHeight(IDWriteFactory* dw, IDWriteTextFormat* f, const std::wstring& s, float w) {
    ComPtr<IDWriteTextLayout> tl;
    if (!f || FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, w, 10000, &tl))) return 18;
    DWRITE_TEXT_METRICS m{};
    tl->GetMetrics(&m);
    return m.height;
}
} // namespace

// Field callbacks may replace every item between button-down and hit
// testing. Measure on demand so the same click can reach the new control
// without forcing a synchronous paint or waiting for WM_PAINT.
void EditorWindow::EnsurePanelLayout() {
    if (!m_->panelDirty || !m_->hasPanel) return;
    const Theme& th = theme_;
    D2D1_RECT_F pr = m_->panel;
    if (!m_->wrapFmt) {
        g_dev.dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                   ui::Tok::Body, L"", &m_->wrapFmt);
        g_dev.dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                   ui::Tok::Caption, L"", &m_->noteFmt);
    }
    float L = pr.left + kPanelPad, R = pr.right - kPanelPad, W = R - L;
    // ---- layout (content coordinates: y relative to the panel top, before scrolling)
    ui::Painter measure(nullptr, th, DWrite());
    // Anchor a scrolled panel to its first visible row as wrapping changes.
    PanelItem* anchor = nullptr;
    float offset = 0;
    if (m_->panelScroll > 0) for (auto& row : m_->pdata.items) {
        if (row->contentY <= m_->panelScroll && row->contentY + row->h > m_->panelScroll) {
            anchor = row.get();
            offset = m_->panelScroll - row->contentY;
            break;
        }
    }
    float y = ui::Tok::S4;
    if (!m_->panelTitle.empty()) y += 36;
    for (size_t i = 0; i < m_->pdata.items.size(); ++i) {
        PanelItem& it = *m_->pdata.items[i];
        it.sub.clear();
        float top = y;
        switch (it.kind) {
        case PanelItem::Readouts: {
            ui::Painter mp(nullptr, th, DWrite());
            float cell = W / it.values.size();
            bool stack = false;
            for (const auto& [label, value] : it.values)
                if (std::max(mp.MeasureText(value, ui::Tok::Body), mp.MeasureText(label, ui::Tok::Caption)) + ui::Tok::S2 > cell) stack = true;
            for (size_t j = 0; j < it.values.size(); ++j) {
                if (stack) it.sub.push_back({L, y + 24 * j, R, y + 24 * (j + 1)});
                else it.sub.push_back({L + cell * j, y, L + cell * (j + 1), y + 40});
            }
            y = it.sub.back().bottom + ui::Tok::S2;
            break;
        }
        case PanelItem::Section:
            if (i) y += ui::Tok::S4;
            it.ctl = {L, y, R, y + 20};
            y += 20 + ui::Tok::S2;
            break;
        case PanelItem::Label: { float h = WrappedHeight(g_dev.dw.Get(), it.dim ? m_->noteFmt.Get() : m_->wrapFmt.Get(), it.label, W); it.ctl = {L, y, R, y + h}; y += h + 8; break; }
        case PanelItem::Slider: {
            // Reserve the widest end value so a change of units never moves the thumb.
            float value = 0;
            for (float v : {it.vmin, it.vmax, it.value})
                value = std::max(value, measure.MeasureText(it.fmt ? it.fmt(v) : Format(L"%.0f", v), ui::Tok::Body));
            float h = measure.MeasureText(it.label, ui::Tok::Body) + value + ui::Tok::S2 > W ? 40.f : 20.f;
            it.ctl = {L, y, R, y + h};
            it.slider.rect = {L - 6, y + h, R + 6, y + h + 28};
            y += h + 28 + ui::Tok::S2;
            break;
        }
        case PanelItem::Toggle: {
            float h = std::max(ui::Tok::Ctl, std::ceil(WrappedHeight(g_dev.dw.Get(), m_->wrapFmt.Get(), it.label,
                W - ui::Tok::ToggleW - ui::Tok::S3)) + ui::Tok::S2);
            it.ctl = {L, y, R, y + h};
            it.toggle.rect = {R - ui::Tok::ToggleW, y + h / 2 - 10, R, y + h / 2 + 10};
            y += h + ui::Tok::S2;
            break;
        }
        case PanelItem::Dropdown:
            if (!it.label.empty()) y += 22;
            it.ctl = {L, y, R, y + 32}; it.btns[0].rect = it.ctl; y += 40; break;
        case PanelItem::Segmented: {
            if (!it.label.empty()) y += 22;
            // Preserve label and icon together. Split a tight group into balanced rows.
            size_t n = std::max<size_t>(1, it.segs.size());
            float widest = 32;
            for (auto& seg : it.segs)
                widest = std::max(widest, std::ceil(measure.MeasureText(seg.text, ui::Tok::Text,
                    DWRITE_FONT_WEIGHT_SEMI_BOLD)) + (seg.icon ? 24.f : 0.f) + ui::Tok::S2);
            size_t per = std::clamp(size_t(std::max(1.f, (W - 4) / widest)), size_t(1), n);
            size_t rows = (n + per - 1) / per;
            per = (n + rows - 1) / rows;
            it.ctl = {L, y, R, y + rows * ui::Tok::Ctl};
            for (size_t k = 0; k < it.segs.size(); ++k) {
                size_t row = k / per, col = k % per;
                float sw = (W - 4) / std::min(per, n - row * per);
                float sy = y + row * ui::Tok::Ctl;
                it.sub.push_back({L + 2 + sw * col, sy + 2, L + 2 + sw * (col + 1), sy + ui::Tok::Ctl - 2});
                it.btns[k].rect = it.sub.back();
            }
            y = it.ctl.bottom + ui::Tok::S2;
            break;
        }
        case PanelItem::Swatches: {
            if (!it.label.empty()) y += 22;
            float d = 24, gapS = 6;
            int per = std::max(1, int((W + gapS) / (d + gapS)));
            size_t n = it.colors.size() + 1;   // + custom
            for (size_t k = 0; k < n; ++k) {
                int row = int(k) / per, col = int(k) % per;
                float sx = L + col * (d + gapS), sy = y + row * (d + gapS);
                it.sub.push_back({sx, sy, sx + d, sy + d});
            }
            int rows = int((n + per - 1) / per);
            it.ctl = {L, y, R, y + rows * (d + gapS)};
            y += rows * (d + gapS);
            if (it.pickerOpen) {
                y += 2;
                it.sv = {L, y, R, y + 132}; y += 140;
                it.hue = {L, y, R, y + 14}; y += 24;
                it.hex = {L, y, R, y + 20}; y += 26;
            }
            y += 4;
            break;
        }
        case PanelItem::Numbers: {
            constexpr float gap = ui::Tok::S2;
            size_t n = std::max<size_t>(1, it.nums.size());
            float cell = 64;
            for (auto& num : it.nums) {
                float need = measure.MeasureText(num.label, ui::Tok::Caption) + 4;
                if (!num.isText) need = std::max(need,
                    measure.MeasureText(Format(L"%.*f", num.decimals, num.value), ui::Tok::Body)
                    + measure.MeasureText(num.unit, ui::Tok::Text) + 28);
                cell = std::max(cell, need);
            }
            size_t per = (W + gap) / n >= cell + gap ? n : 1;
            float fw = (W - gap * (per - 1)) / per;
            for (size_t k = 0; k < it.nums.size(); ++k) {
                float x = L + (fw + gap) * (k % per);
                float sy = y + (k / per) * 60 + 20;
                it.sub.push_back({x, sy, x + fw, sy + ui::Tok::Ctl});
            }
            y += ((n + per - 1) / per) * 60;
            it.ctl = {L, top, R, y - gap};
            break;
        }
        case PanelItem::Buttons: {
            // Keep equal widths where possible. If only one label is long, borrow
            // space from its neighbours before resorting to another row.
            constexpr float g = ui::Tok::S2;
            ui::Painter mp(nullptr, theme_, DWrite());
            std::vector<float> need(it.buttons.size());
            for (size_t k = 0; k < it.buttons.size(); ++k) {
                auto& bd = it.buttons[k];
                need[k] = bd.text.empty() ? 36 : mp.TextButtonWidth(bd.text, bd.icon);
            }
            float rowTop = y;
            for (size_t k = 0; k < it.buttons.size();) {
                size_t e = k;
                float used = need[k];
                while (e + 1 < it.buttons.size() && used + g + need[e + 1] <= W) used += g + need[++e];
                size_t cnt = e - k + 1;
                float bw = (W - g * (cnt - 1)) / cnt;
                bool equal = *std::max_element(need.begin() + k, need.begin() + e + 1) <= bw;
                float x = L, height = ui::Tok::Ctl;
                if (cnt == 1 && used > W) {
                    float textW = W - 2 * ui::Tok::S3 - (it.buttons[k].icon ? 24.f : 0);
                    height = std::max(height, std::ceil(WrappedHeight(g_dev.dw.Get(), m_->wrapFmt.Get(),
                        it.buttons[k].text, textW)) + ui::Tok::S3);
                }
                for (size_t j = k; j <= e; ++j) {
                    float w = equal ? bw : need[j] + (W - used) / cnt;
                    it.sub.push_back({x, y, j == e ? R : x + w, y + height});
                    it.btns[j].rect = it.sub.back();
                    x += w + g;
                }
                k = e + 1;
                y += height + g;
            }
            it.ctl = {L, rowTop, R, y - g};
            break;
        }
        case PanelItem::Histogram: it.ctl = {L, y, R, y + 54}; y += 62; break;
        case PanelItem::Gap: y += it.gap; break;
        }
        it.contentY = it.y = top; it.h = y - top;
    }
    if (anchor) m_->panelScroll = anchor->y + std::min(offset, anchor->h);
    m_->panelContentH = y + 12;
    float viewH = pr.bottom - pr.top;
    m_->panelScroll = std::clamp(m_->panelScroll, 0.f, std::max(0.f, m_->panelContentH - viewH));
    // Translate layout into window coordinates (scrolled) once, so hit tests use the same rects.
    float oy = pr.top - m_->panelScroll;
    auto off = [oy](D2D1_RECT_F& r) { r.top += oy; r.bottom += oy; };
    for (auto& up : m_->pdata.items) {
        PanelItem& it = *up;
        off(it.ctl); off(it.slider.rect); off(it.toggle.rect); off(it.sv); off(it.hue); off(it.hex);
        for (auto& r : it.sub) off(r);
        for (auto& b : it.btns) off(b.rect);
        if (it.kind == PanelItem::Dropdown) it.btns[0].rect = it.ctl;
        it.y += oy;
    }
    m_->panelDirty = false;
}

void EditorWindow::DrawPanel(ui::Painter& p) {
    EnsurePanelLayout();
    const Theme& th = theme_;
    ID2D1DeviceContext* dc = dc_.Get();
    D2D1_RECT_F pr = m_->panel;
    dc->FillRectangle({pr.left, pr.top, pr.left + 1, pr.bottom}, p.Brush(th.border));
    float L = pr.left + kPanelPad, R = pr.right - kPanelPad;
    float viewH = pr.bottom - pr.top;
    dc->PushAxisAlignedClip({pr.left + 1, pr.top, pr.right, pr.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);
    if (!m_->panelTitle.empty())
        p.Text(m_->panelTitle, {L, pr.top + 12 - m_->panelScroll, R, pr.top + 42 - m_->panelScroll}, ui::Tok::Subtitle, th.text, 0,
               DWRITE_FONT_WEIGHT_SEMI_BOLD);
    D2D1_COLOR_F fieldLine = th.controlStroke;
    for (auto& up : m_->pdata.items) {
        PanelItem& it = *up;
        if (it.y > pr.bottom || it.y + it.h < pr.top) continue;
        switch (it.kind) {
        case PanelItem::Readouts:
            for (size_t j = 0; j < it.values.size(); ++j) {
                const auto& [label, value] = it.values[j];
                auto r = it.sub[j];
                bool stack = r.bottom - r.top < ui::Tok::Ctl;
                p.Text(label, {r.left, r.top, r.right, stack ? r.bottom : r.top + 18}, ui::Tok::Caption, th.textDim);
                p.Text(value, {r.left, stack ? r.top : r.top + 18, r.right, r.bottom}, ui::Tok::Body, th.text, stack ? 2 : 0);
            }
            break;
        case PanelItem::Section:
            if (it.y + ui::Tok::S4 <= it.ctl.top) p.Divider(L, R, it.ctl.top - ui::Tok::S3);
            p.Text(it.label, it.ctl, ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            break;
        case PanelItem::Label: {
            ComPtr<IDWriteTextLayout> tl;
            g_dev.dw->CreateTextLayout(it.label.c_str(), (UINT32)it.label.size(), it.dim ? m_->noteFmt.Get() : m_->wrapFmt.Get(), it.ctl.right - it.ctl.left, 10000, &tl);
            if (tl) dc->DrawTextLayout({it.ctl.left, it.ctl.top}, tl.Get(), p.Brush(it.dim ? th.textDim : th.text));
            break;
        }
        case PanelItem::Slider: {
            bool stack = it.ctl.bottom - it.ctl.top > 24;
            p.Text(it.label, {L, it.ctl.top, R, it.ctl.top + 20}, ui::Tok::Body, th.text);
            std::wstring v = it.fmt ? it.fmt(it.value) : Format(L"%.0f", it.value);
            p.Text(v, {L, it.ctl.bottom - 20, R, it.ctl.bottom}, ui::Tok::Body, th.textDim, stack ? 0 : 2);
            p.Slider(it.slider);
            break;
        }
        case PanelItem::Toggle:
            if (it.ctl.bottom - it.ctl.top > ui::Tok::Ctl)
                dc->DrawText(it.label.c_str(), UINT32(it.label.size()), m_->wrapFmt.Get(),
                             {L, it.ctl.top + ui::Tok::S1, it.toggle.rect.left - ui::Tok::S3, it.ctl.bottom}, p.Brush(th.text));
            else p.Text(it.label, {L, it.ctl.top, it.toggle.rect.left - ui::Tok::S3, it.ctl.bottom}, ui::Tok::Body, th.text);
            p.Toggle(it.toggle);
            break;
        case PanelItem::Dropdown: {
            if (!it.label.empty()) p.Text(it.label, {it.ctl.left, it.ctl.top - 22, it.ctl.right, it.ctl.top - 2}, ui::Tok::Caption, th.textDim);
            auto& b = it.btns[0];
            std::wstring t = it.sel >= 0 && it.sel < (int)it.options.size() ? it.options[it.sel] : L"";
            ui::Button cb = b;
            cb.rect = it.ctl;
            OptParts op = SplitOption(t);
            if (!op.icon && op.hint.empty()) { p.ComboBox(cb, op.name); break; }
            p.ComboBox(cb, L"");   // frame + chevron; the two columns are ours
            float x = it.ctl.left + ui::Tok::S3, rx = it.ctl.right - 32;
            if (op.icon) { p.Glyph(op.icon, {x, it.ctl.top, x + 16, it.ctl.bottom}, ui::Tok::Icon, th.text); x += 24; }
            float hw = op.hint.empty() ? 0.f : std::ceil(p.MeasureText(op.hint, ui::Tok::TextSm)) + 2;
            p.Text(op.name, {x, it.ctl.top, rx - (hw > 0 ? hw + 8 : 0), it.ctl.bottom}, ui::Tok::Body, th.text);
            if (hw > 0) p.Text(op.hint, {rx - hw, it.ctl.top, rx, it.ctl.bottom}, ui::Tok::TextSm, th.textDim, 2);
            break;
        }
        case PanelItem::Segmented: {
            if (!it.label.empty()) p.Text(it.label, {it.ctl.left, it.ctl.top - 22, it.ctl.right, it.ctl.top - 2}, ui::Tok::Caption, th.textDim);
            p.FillRound(it.ctl, ui::Tok::RadiusSm, th.subtleHover);
            p.StrokeRound(it.ctl, ui::Tok::RadiusSm, fieldLine);
            for (size_t k = 0; k < it.segs.size(); ++k) {
                auto& s = it.segs[k];
                auto& b = it.btns[k];
                bool sel = (int)k == it.sel;
                float h = b.hoverAnim.Value();
                if (sel) {
                    p.FillRound(b.rect, ui::Tok::RadiusSm, ui::Mix(th.flyout, th.text, th.dark ? 0.08f : 0.f));
                    p.StrokeRound(b.rect, ui::Tok::RadiusSm, th.controlStroke);
                } else if (h > 0.01f) p.FillRound(b.rect, ui::Tok::RadiusSm, ui::WithAlpha(th.subtleHover, th.subtleHover.a * h));
                D2D1_COLOR_F c = sel ? th.text : th.textDim;
                if (s.icon && !s.text.empty()) {
                    float tw = p.MeasureText(s.text, ui::Tok::Text);
                    float total = 16 + 6 + tw, cx = (b.rect.left + b.rect.right) / 2 - total / 2;
                    p.Glyph(s.icon, {cx, b.rect.top, cx + 16, b.rect.bottom}, ui::Tok::Icon, sel ? th.accent : c);
                    p.Text(s.text, {cx + 22, b.rect.top, b.rect.right, b.rect.bottom}, ui::Tok::Text, c);
                } else if (s.icon) p.Glyph(s.icon, b.rect, ui::Tok::Icon, sel ? th.accent : c);
                else p.Text(s.text, b.rect, ui::Tok::Text, c, 1, sel ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
            }
            break;
        }
        case PanelItem::Swatches: {
            if (!it.label.empty()) p.Text(it.label, {it.ctl.left, it.ctl.top - 22, it.ctl.right, it.ctl.top - 2}, ui::Tok::Caption, th.textDim);
            bool matched = false;
            for (size_t k = 0; k < it.sub.size(); ++k) {
                D2D1_RECT_F r = it.sub[k];
                D2D1_POINT_2F c{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
                float rad = (r.right - r.left) / 2;
                bool custom = k == it.colors.size();
                D2D1_COLOR_F col = custom ? it.color : it.colors[k];
                bool sel = custom ? !matched : (ToRgb(col) == ToRgb(it.color));
                if (!custom && sel) matched = true;
                if (custom) {
                    // Hue ring = "pick any colour"; the centre shows the current colour.
                    for (int a = 0; a < 24; ++a) {
                        float a0 = a * 15.f * 3.14159265f / 180.f;
                        D2D1_POINT_2F p0{c.x + std::cos(a0) * (rad - 2.5f), c.y + std::sin(a0) * (rad - 2.5f)};
                        float a1 = (a + 1) * 15.f * 3.14159265f / 180.f;
                        D2D1_POINT_2F p1{c.x + std::cos(a1) * (rad - 2.5f), c.y + std::sin(a1) * (rad - 2.5f)};
                        dc->DrawLine(p0, p1, p.Brush(HsvToRgb(a * 15.f, 0.85f, 1.f)), 4.f);
                    }
                    dc->FillEllipse(D2D1::Ellipse(c, rad - 6, rad - 6), p.Brush(it.color));
                    if (it.pickerOpen || sel)
                        dc->DrawEllipse(D2D1::Ellipse(c, rad + 2.5f, rad + 2.5f), p.Brush(th.text), 1.5f);
                } else {
                    dc->FillEllipse(D2D1::Ellipse(c, rad - (sel ? 3.5f : 0.f), rad - (sel ? 3.5f : 0.f)), p.Brush(col));
                    dc->DrawEllipse(D2D1::Ellipse(c, rad - (sel ? 3.5f : 0.f), rad - (sel ? 3.5f : 0.f)),
                                    p.Brush(ui::WithAlpha(th.controlStrong, th.controlStrong.a * 0.4f)), 1.f);
                    if (sel) dc->DrawEllipse(D2D1::Ellipse(c, rad, rad), p.Brush(th.text), 1.5f);
                }
            }
            if (it.pickerOpen) {
                // SV square: white->hue horizontally, transparent->black vertically.
                ComPtr<ID2D1GradientStopCollection> gs1, gs2;
                D2D1_GRADIENT_STOP s1[] = {{0, D2D1::ColorF(1, 1, 1)}, {1, HsvToRgb(it.hh, 1, 1)}};
                D2D1_GRADIENT_STOP s2[] = {{0, D2D1::ColorF(0, 0, 0, 0)}, {1, D2D1::ColorF(0, 0, 0, 1)}};
                dc->CreateGradientStopCollection(s1, 2, &gs1);
                dc->CreateGradientStopCollection(s2, 2, &gs2);
                ComPtr<ID2D1LinearGradientBrush> g1, g2;
                if (gs1) dc->CreateLinearGradientBrush({{it.sv.left, 0}, {it.sv.right, 0}}, gs1.Get(), &g1);
                if (gs2) dc->CreateLinearGradientBrush({{0, it.sv.top}, {0, it.sv.bottom}}, gs2.Get(), &g2);
                auto rr = D2D1::RoundedRect(it.sv, ui::Tok::RadiusSm, ui::Tok::RadiusSm);
                if (g1) dc->FillRoundedRectangle(rr, g1.Get());
                if (g2) dc->FillRoundedRectangle(rr, g2.Get());
                D2D1_POINT_2F k{it.sv.left + it.ss * (it.sv.right - it.sv.left), it.sv.top + (1 - it.vv) * (it.sv.bottom - it.sv.top)};
                dc->DrawEllipse(D2D1::Ellipse(k, 7, 7), p.Brush(D2D1::ColorF(1, 1, 1)), 2.f);
                dc->DrawEllipse(D2D1::Ellipse(k, 8.5f, 8.5f), p.Brush(D2D1::ColorF(0, 0, 0, 0.35f)), 1.f);
                // Hue bar
                D2D1_GRADIENT_STOP hs[7];
                for (int q = 0; q < 7; ++q) hs[q] = {q / 6.f, HsvToRgb(q * 60.f, 1, 1)};
                ComPtr<ID2D1GradientStopCollection> hgs;
                dc->CreateGradientStopCollection(hs, 7, &hgs);
                ComPtr<ID2D1LinearGradientBrush> hb;
                if (hgs) dc->CreateLinearGradientBrush({{it.hue.left, 0}, {it.hue.right, 0}}, hgs.Get(), &hb);
                if (hb) dc->FillRoundedRectangle(D2D1::RoundedRect(it.hue, 7, 7), hb.Get());
                float hx = it.hue.left + it.hh / 360.f * (it.hue.right - it.hue.left);
                float hy = (it.hue.top + it.hue.bottom) / 2;
                dc->FillEllipse(D2D1::Ellipse({hx, hy}, 8, 8), p.Brush(D2D1::ColorF(1, 1, 1)));
                dc->FillEllipse(D2D1::Ellipse({hx, hy}, 5.5f, 5.5f), p.Brush(HsvToRgb(it.hh, 1, 1)));
                dc->DrawEllipse(D2D1::Ellipse({hx, hy}, 8, 8), p.Brush(D2D1::ColorF(0, 0, 0, 0.3f)), 1.f);
                uint32_t rgb = ToRgb(it.color);
                p.Text(Format(L"#%06X", rgb), it.hex, ui::Tok::Text, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, false, true);
                p.Text(Format(L"R %u  G %u  B %u", (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255), it.hex, ui::Tok::Text, th.textDim, 2);
            }
            break;
        }
        case PanelItem::Numbers:
            for (size_t k = 0; k < it.nums.size(); ++k) {
                auto& n = it.nums[k];
                D2D1_RECT_F r = it.sub[k];
                p.Text(n.label, {r.left, r.top - 20, r.right, r.top - 2}, ui::Tok::Caption, th.textDim);
                bool focus = m_->focusLabel == n.label;
                float uw = n.unit.empty() ? 0.f : p.MeasureText(n.unit, ui::Tok::Text) + 10;
                if (focus) m_->field.Draw(p, dc, DWrite(), r, L"", uw + 4);
                else {
                    p.TextField(r, false, false);
                    D2D1_RECT_F tr{r.left + ui::Tok::S3, r.top, r.right - (n.isText ? ui::Tok::S3 : uw + 4), r.bottom};
                    const std::wstring t = Impl::FieldText(n);
                    if (n.isText && t.empty()) { p.Text(n.placeholder, tr, ui::Tok::Body, th.textDisabled); continue; }
                    dc->PushAxisAlignedClip(tr, D2D1_ANTIALIAS_MODE_ALIASED);   // long text: its start
                    p.Text(t, n.isText ? D2D1_RECT_F{tr.left, tr.top, tr.left + p.MeasureText(t, ui::Tok::Body) + 4, tr.bottom} : tr, ui::Tok::Body, th.text);
                    dc->PopAxisAlignedClip();
                }
                if (!n.unit.empty()) p.Text(n.unit, {r.right - uw, r.top, r.right - 8, r.bottom}, ui::Tok::Text, th.textDim, 2);
            }
            break;
        case PanelItem::Buttons:
            for (size_t k = 0; k < it.buttons.size(); ++k) {
                auto& bd = it.buttons[k];
                auto& b = it.btns[k];
                b.enabled = bd.Enabled() && !job_;
                auto kind = bd.accent ? ui::BtnKind::Primary : ui::BtnKind::Secondary;
                if (b.rect.bottom - b.rect.top <= ui::Tok::Ctl + 0.5f) p.TextButton(b, bd.text, kind, bd.icon);
                else {
                    p.TextButton(b, L"", kind);
                    auto ink = p.Brush(bd.accent ? th.textOnAccent : b.enabled ? th.text : th.textDisabled);
                    auto r = b.rect;
                    r.left += ui::Tok::S3; r.right -= ui::Tok::S3;
                    if (bd.icon) {
                        p.Glyph(bd.icon, {r.left, r.top, r.left + 16, r.bottom}, ui::Tok::Icon,
                                bd.accent ? th.textOnAccent : b.enabled ? th.text : th.textDisabled);
                        r.left += ui::Tok::S5;
                    }
                    ComPtr<IDWriteTextLayout> text;
                    if (SUCCEEDED(g_dev.dw->CreateTextLayout(bd.text.c_str(), UINT32(bd.text.size()), m_->wrapFmt.Get(),
                                                            r.right - r.left, r.bottom - r.top, &text))) {
                        text->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        text->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        dc->DrawTextLayout({r.left, r.top}, text.Get(), ink);
                    }
                }
            }
            break;
        case PanelItem::Histogram: {
            const auto r = it.ctl;
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, 4, 4), p.Brush(th.card));
            if (it.bins.empty()) break;
            auto peak = *std::max_element(it.bins.begin(), it.bins.end());
            if (!peak) break;
            const float dx = (r.right - r.left - 8) / it.bins.size();
            auto* brush = p.Brush(th.accent);
            for (size_t i = 0; i < it.bins.size(); ++i) {
                if (!it.bins[i]) continue;
                float x = r.left + 4 + dx * i;
                float h = 46 * std::sqrt(float(it.bins[i]) / peak);
                dc->FillRectangle({x, r.bottom - 4 - h, x + dx, r.bottom - 4}, brush);
            }
            break;
        }
        case PanelItem::Gap: break;
        }
    }
    // scroll indicator
    if (m_->panelContentH > viewH + 1) {
        float th2 = std::max(30.f, viewH * viewH / m_->panelContentH);
        float ty = pr.top + (viewH - th2) * (m_->panelScroll / (m_->panelContentH - viewH));
        p.ScrollThumb({pr.right - 12, ty + 2, pr.right, ty + th2 - 2}, false);
    }
    dc->PopAxisAlignedClip();
}

void EditorWindow::DrawOverlay(ui::Painter& p) {
    if (!job_ || m_->jobFlags == JobFlags::Quiet || NowMs() - m_->jobStart < 150) return;
    const Theme& th = theme_;
    ID2D1DeviceContext* dc = dc_.Get();
    D2D1_SIZE_F sz = dc->GetSize();
    dc->FillRectangle({0, 0, sz.width, sz.height}, p.Brush(th.smoke));
    float w = std::min(380.f, sz.width - 2 * ui::Tok::S4), h = m_->jobFlags == JobFlags::NoCancel ? 112.f : 152.f;
    D2D1_RECT_F r{sz.width / 2 - w / 2, sz.height / 2 - h / 2, sz.width / 2 + w / 2, sz.height / 2 + h / 2};
    p.Panel(r, 8.f, 1.f);
    p.Text(m_->jobTitle, {r.left + 24, r.top + 18, r.right - 24, r.top + 42}, 14.f, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    float f = job_->Fraction();
    std::wstring detail = job_->Text();
    p.Text(detail.empty() ? (f > 0 ? Format(L"%.0f%%", f * 100) : L"Working…") : detail + Format(L"  ·  %.0f%%", f * 100),
           {r.left + 24, r.top + 44, r.right - 24, r.top + 64}, ui::Tok::Text, th.textDim);
    D2D1_RECT_F bar{r.left + 24, r.top + 76, r.right - 24, r.top + 80};
    p.ProgressBar(bar, f > 0.001f ? f : -1.f, float(std::fmod((NowMs() - m_->jobStart) / 1400.0, 1.0)));
    if (m_->jobFlags != JobFlags::NoCancel) {
        m_->cancelB.rect = {r.right - 24 - 96, r.bottom - 24 - 32, r.right - 24, r.bottom - 24};
        m_->cancelB.enabled = job_->CanCancel();
        p.TextButton(m_->cancelB, job_->Cancelled() ? msg::Get(msg::Id::EditStopping) : msg::Get(msg::Id::EditCancel));
    }
}

// ================================================================================ services
void EditorWindow::Post(std::function<void()> fn) {
    if (!hwnd_ || !fn) return;
    auto* heap = new std::function<void()>(std::move(fn));
    if (!PostMessageW(hwnd_, WM_APP_RUN, 0, (LPARAM)heap)) delete heap;
}

bool EditorWindow::InspectorHidden() const { return m_->inspectorHidden; }

void EditorWindow::ToggleInspector() {
    if (!InspectorAction() || m_->panelCapture || m_->capture == Impl::Region::Canvas) return;
    m_->inspectorHidden = !m_->inspectorHidden;
    if (m_->inspectorHidden && m_->keyAt >= 1000) { m_->inspectorKey = m_->keyAt; m_->keyAt = 0; }
    else if (!m_->inspectorHidden && m_->inspectorKey) {
        if (!m_->keyAt) m_->keyAt = m_->inspectorKey;
        m_->inspectorKey = 0;
    }
    ScheduleInspector(m_->inspectorHidden ? 0 : 350);
    // Leave the panel, active object, scroll offset and partial edit buffer intact.
    m_->tip.clear();
    Layout();
    Invalidate();
}

void EditorWindow::SetTool(int id) {
    if (m_->inspectorHidden) ToggleInspector();
    if (id == tool_) return;
    m_->panelScroll = 0;
    m_->focusLabel.clear();
    int old = tool_;
    tool_ = id;
    LayoutTools();
    OnToolChanged(old, id);
    RebuildPanel();
    Invalidate();
}

void EditorWindow::RebuildPanel() {
    if (m_->panelCapture) { m_->rebuildPending = true; return; }
    m_->rebuildPending = false;
    // Keep the colour picker open state across rebuilds.
    std::vector<std::wstring> openPickers;
    for (auto& it : m_->pdata.items) if (it->kind == PanelItem::Swatches && it->pickerOpen) openPickers.push_back(it->label);
    Panel np;
    if (m_->openFailed.empty()) try { BuildPanel(np); } catch (...) {}
    for (auto& it : np.items)
        if (it->kind == PanelItem::Swatches && std::find(openPickers.begin(), openPickers.end(), it->label) != openPickers.end())
            it->pickerOpen = true;
    {   // switches glide on from where they were (a change usually rebuilds the panel)
        auto each = [](std::vector<std::unique_ptr<PanelItem>>& v, auto f) {
            std::wstring section;
            for (auto& x : v) {
                if (x->kind == PanelItem::Section) section = x->label;
                else if (x->kind == PanelItem::Toggle) f(section + L"\n" + x->label, *x);
            }
        };
        std::map<std::wstring, PanelItem*> old;
        if (m_->panelTitle == PanelTitle()) each(m_->pdata.items, [&](const std::wstring& k, PanelItem& x) { old.emplace(k, &x); });
        each(np.items, [&](const std::wstring& k, PanelItem& x) {
            if (auto it = old.find(k); it != old.end()) x.toggle.Continue(it->second->toggle);
        });
    }
    bool had = !m_->pdata.items.empty();
    RestorePanelKey(np);
    m_->pdata = std::move(np);
    m_->panelTitle = PanelTitle();
    // focused number field still there?
    if (!m_->focusLabel.empty()) {
        bool found = false;
        for (auto& it : m_->pdata.items)
            for (auto& n : it->nums) if (n.label == m_->focusLabel) found = true;
        if (!found) m_->focusLabel.clear();
    }
    if (had != !m_->pdata.items.empty()) Layout();
    m_->panelDirty = true;
    m_->tip.clear();
    Invalidate();
}

void EditorWindow::SetStatusCaption(size_t index, const std::wstring& caption) {
    if (index >= m_->statusList.size()) return;
    auto& old = m_->statusList[index].text;
    if (old == caption) return;
    // Zoom percentages use tabular digits. Do not reflow the inspector on
    // every wheel tick when only the value changes.
    bool resize = old.size() != caption.size() || !caption.ends_with(L"%") || !old.ends_with(L"%");
    old = caption;
    if (resize) Layout();
    Invalidate();
}

void EditorWindow::SetStatusButtons(std::vector<StatusButton> b) {
    m_->statusList = std::move(b);
    m_->statusB.assign(m_->statusList.size(), ui::Button{});
    Layout();
    Invalidate();
}

void EditorWindow::Note(const std::wstring& text, bool error) {
    m_->note = text;
    m_->noteError = error;
    m_->noteInfo = false;
    if (hwnd_) SetTimer(hwnd_, kTimerNote, error ? 9000 : 4500, nullptr);
    TLog((error ? L"error: " : L"note: ") + text);
    ui::Announce(hwnd_, text);
    Invalidate();
}
void EditorWindow::NoteInfo(const std::wstring& text) {
    Note(text);
    m_->noteInfo = true;
}
void EditorWindow::SetHint(const std::wstring& text) {
    if (m_->hint == text) return;
    m_->hint = text;
    Invalidate();
}

void EditorWindow::PushUndo(const std::wstring& label, std::function<void()> undo, std::function<void()> redo,
                            const std::wstring& mergeKey, size_t retainedBytes) {
    bool wasDirty = undo_.Dirty();
    undo_.Push({label, std::move(undo), std::move(redo), mergeKey, 0, retainedBytes});
    if (wasDirty != undo_.Dirty()) UpdateTitle();
    OnHistoryChanged();
    Invalidate();
}

// ---- jobs ----------------------------------------------------------------------------------------
void EditorWindow::RunJob(const std::wstring& title, JobWork work, JobDone done, JobFlags flags) {
    if (job_) { m_->jobQueue.push_back({title, std::move(work), std::move(done), flags}); return; }
    job_ = std::make_shared<Job>();
    m_->jobTitle = title;
    m_->jobFlags = flags;
    m_->jobStart = NowMs();
    m_->jobDone = std::move(done);
    m_->jobOk = false;
    m_->jobErr.clear();
    m_->cancelB = ui::Button{};
    m_->tip.clear();
    auto job = job_;
    HWND h = hwnd_;
    Impl* impl = m_.get();
    auto run = [job, work = std::move(work), h, impl]() {
        ComInit com(COINIT_MULTITHREADED);
        bool ok = false;
        std::wstring err;
        try { ok = work ? work(*job, err) : true; } catch (...) { ok = false; err = L"unexpected error"; }
        // impl outlives the thread: the window joins it before it is destroyed.
        impl->jobOk = ok;
        impl->jobErr = err;
        PostMessageW(h, WM_APP_JOBDONE, 0, 0);
    };
    try { m_->jobThread = std::thread(std::move(run)); }
    catch (...) {
        // Keep completion asynchronous so callers can finish their state
        // changes. FinishJob also clears the overlay and any pending close.
        m_->jobErr = L"Unable to start a background task. Try again.";
        PostMessageW(h, WM_APP_JOBDONE, 0, 0);
    }
    if (flags != JobFlags::Quiet) { SetTimer(hwnd_, kTimerJob, 160, nullptr); Kick(); }
}

void EditorWindow::FinishJob() {
    if (m_->jobThread.joinable()) m_->jobThread.join();
    if (!job_) return;
    bool cancelled = job_->Cancelled();
    bool ok = m_->jobOk && !cancelled;
    std::wstring err = m_->jobErr;
    JobDone done = std::move(m_->jobDone);
    m_->jobDone = nullptr;
    job_.reset();
    KillTimer(hwnd_, kTimerJob);
    try { if (done) done(ok, cancelled, err); } catch (...) {}
    Invalidate();
    if (!hwnd_) return;
    if (m_->closing) return;
    if (m_->closeAfterJob && !job_) {
        // Finishing or cancelling an export doesn't save the editable project.
        // Recheck dirty state after the completion callback, including quiet saves.
        // A take can finish while a quiet save is still running. Drain it
        // before discarding queued work or prompting about unsaved edits.
        auto& queue = m_->jobQueue;
        auto required = std::find_if(queue.begin(), queue.end(), [](const auto& q) { return q.flags == JobFlags::NoCancel; });
        if (required != queue.end()) {
            auto q = std::move(*required);
            queue.erase(required);
            RunJob(q.title, std::move(q.work), std::move(q.done), q.flags);
            return;
        }
        m_->closeAfterJob = false;
        m_->jobQueue.clear();
        m_->afterJobs = nullptr;
        RequestClose();
        return;
    }
    if (!job_ && !m_->jobQueue.empty()) {
        auto q = std::move(m_->jobQueue.front());
        m_->jobQueue.pop_front();
        RunJob(q.title, std::move(q.work), std::move(q.done), q.flags);
    }
    if (!job_ && m_->afterJobs) { auto f = std::move(m_->afterJobs); m_->afterJobs = nullptr; f(); }
}

// ---- dialogs -------------------------------------------------------------------------------------
static std::wstring NoAmp(std::wstring s) { s.erase(std::remove(s.begin(), s.end(), L'&'), s.end()); return s; }

int EditorWindow::Ask(const std::wstring& title, const std::wstring& text, const std::vector<std::wstring>& buttons,
                      const std::wstring& verify, bool* verified, int testDefault, const std::wstring& fileName) {
    if (g_testMode) {
        int pick = testDefault;
        std::wstring a;
        if (!g_answers.empty()) { a = Simplify(g_answers.front()); g_answers.pop_front(); }
        if (!a.empty()) {
            size_t da = a.find(L"dontask");
            if (da != std::wstring::npos) { if (verified) *verified = true; a.erase(da, 7); }
            if (a == L"cancel" || a == L"no") pick = -1;
            for (size_t i = 0; i < buttons.size(); ++i)
                if (Simplify(NoAmp(buttons[i])) == a || ((a == L"ok" || a == L"yes") && i == 0)) { pick = (int)i; break; }
        }
        TLog(L"dialog: \"" + title + L"\" -> " + (pick < 0 ? std::wstring(L"Cancel") : NoAmp(buttons[pick])));
        return pick;
    }
    ui::DialogOptions d;
    d.owner = hwnd_;
    d.title = title;
    d.fileName = fileName;
    d.body = text;
    d.buttons = buttons;
    d.buttons.push_back(L"Cancel");
    d.primary = 0;
    d.cancel = (int)buttons.size();
    d.check = verify;
    d.dark = theme_.dark ? 1 : 0;
    d.icon = ui::DialogIcon::None;
    int pressed = ui::ShowDialog(d);
    if (verified) *verified = d.checked;
    return pressed >= 0 && pressed < (int)buttons.size() ? pressed : -1;
}

bool EditorWindow::PickSavePath(SaveRequest& r) {
    auto formats = SaveFormats();
    if (formats.empty()) return false;
    auto formatOfName = [&](const std::wstring& path) -> int {
        std::wstring name = ToLower(NameOf(path));
        // Try the longest suffix first, so .tar.gz wins before .gz.
        for (size_t dot = name.find(L'.'); dot != std::wstring::npos; dot = name.find(L'.', dot + 1)) {
            if (dot + 1 == name.size() || name.find(L';', dot) != std::wstring::npos) continue;
            std::wstring suffix = L";" + name.substr(dot + 1) + L";";
            for (size_t i = 0; i < formats.size(); ++i) {
                if ((L";" + ToLower(formats[i].exts) + L";").find(suffix) != std::wstring::npos) return int(i);
            }
        }
        return -1;
    };
    auto firstExt = [&](int f) { std::wstring e = formats[f].exts; size_t s = e.find(L';'); return s == std::wstring::npos ? e : e.substr(0, s); };
    if (g_testMode) {
        if (g_pendingSaveAs.empty() && HasPendingName()) {   // the dialog would be pre-filled with exactly this
            TLog(L"save as dialog: name \"" + m_->renameTo + L"\" in " + DirOf(path_));
            g_pendingSaveAs = DirOf(path_) + L"\\" + m_->renameTo;
        }
        if (g_pendingSaveAs.empty()) { TLog(L"save as: no saveas: path in the script - cancelled"); return false; }
        r.path = g_pendingSaveAs;
        g_pendingSaveAs.clear();
        r.format = formatOfName(r.path);
        if (r.format < 0) { r.format = 0; r.path += L"." + firstExt(0); }
        r.option = formats[r.format].options.empty() ? -1 : (g_pendingOption >= 0 ? g_pendingOption : formats[r.format].defaultOption);
        g_pendingOption = -1;
        return true;
    }
    ComPtr<IFileSaveDialog> fd;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
    std::vector<std::wstring> specs;
    for (auto& f : formats) {
        std::wstring s;
        size_t a = 0;
        std::wstring e = f.exts + L";";
        for (size_t b; (b = e.find(L';', a)) != std::wstring::npos; a = b + 1)
            if (b > a) s += (s.empty() ? L"*." : L";*.") + e.substr(a, b - a);
        specs.push_back(s);
    }
    std::vector<COMDLG_FILTERSPEC> fs;
    for (size_t i = 0; i < formats.size(); ++i) fs.push_back({formats[i].label.c_str(), specs[i].c_str()});
    fd->SetFileTypes((UINT)fs.size(), fs.data());
    bool renamed = HasPendingName();
    // Default type: the renamed file's, else the suggested name's (an editor may suggest another format), else the file's.
    std::wstring suggested = renamed ? L"" : SuggestedSaveName();
    int def = FormatForExt(renamed ? ExtOf(m_->renameTo) : !suggested.empty() ? ExtOf(suggested) : Ext());
    if (def < 0) def = FormatForExt(Ext());
    if (def < 0) def = 0;
    fd->SetFileTypeIndex(def + 1);
    fd->SetDefaultExtension(firstExt(def).c_str());
    std::wstring name = renamed ? m_->renameTo : SuggestedSaveName();
    if (name.empty()) {
        std::wstring n = FileName();
        size_t d = n.find_last_of(L'.');
        name = (d == std::wstring::npos ? n : n.substr(0, d)) + L" (edited)." + firstExt(def);
    }
    fd->SetFileName(name.c_str());
    TLog(L"save as dialog: name \"" + name + L"\" in " + DirOf(path_));
    ComPtr<IShellItem> folder;
    if (SUCCEEDED(SHCreateItemFromParsingName(DirOf(path_).c_str(), nullptr, IID_PPV_ARGS(&folder)))) fd->SetFolder(folder.Get());
    fd->SetTitle(L"Save a copy");
    FILEOPENDIALOGOPTIONS opts = 0;
    fd->GetOptions(&opts);
    fd->SetOptions((opts & ~FOS_OVERWRITEPROMPT) | FOS_FORCEFILESYSTEM | FOS_NOREADONLYRETURN);
    // Per-format options (JPEG quality ...) as a combo box, visible only for its file type.
    std::vector<int> groupOfType(formats.size(), -1);
    ComPtr<IFileDialogCustomize> cz;
    if (SUCCEEDED(fd.As(&cz))) {
        for (size_t i = 0; i < formats.size(); ++i) {
            auto& f = formats[i];
            if (f.options.empty()) continue;
            DWORD gid = DWORD(2000 + i), cid = DWORD(1000 + i);
            cz->StartVisualGroup(gid, f.optionLabel.c_str());
            cz->AddComboBox(cid);
            for (size_t k = 0; k < f.options.size(); ++k) cz->AddControlItem(cid, DWORD(k), f.options[k].c_str());
            cz->SetSelectedControlItem(cid, DWORD(std::clamp(f.defaultOption, 0, (int)f.options.size() - 1)));
            cz->EndVisualGroup();
            groupOfType[i] = (int)gid;
        }
    }
    auto* ev = new DialogEvents(groupOfType);
    DWORD cookie = 0;
    fd->Advise(ev, &cookie);
    ev->Sync(fd.Get());
    HRESULT hr = fd->Show(hwnd_);
    fd->Unadvise(cookie);
    ev->Release();
    if (FAILED(hr)) return false;
    ComPtr<IShellItem> res;
    PWSTR p = nullptr;
    if (FAILED(fd->GetResult(&res)) || FAILED(res->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
    r.path = p;
    CoTaskMemFree(p);
    UINT t = 1;
    fd->GetFileTypeIndex(&t);
    r.format = std::clamp(int(t) - 1, 0, (int)formats.size() - 1);
    int byExt = formatOfName(r.path);
    if (byExt >= 0) r.format = byExt;                       // a typed extension wins
    else r.path += L"." + firstExt(r.format);
    r.option = -1;
    if (!formats[r.format].options.empty()) {
        r.option = formats[r.format].defaultOption;
        DWORD sel = 0;
        if (cz && SUCCEEDED(cz->GetSelectedControlItem(DWORD(1000 + r.format), &sel))) r.option = (int)sel;
    }
    return true;
}

// ---- save / close --------------------------------------------------------------------------------
bool EditorWindow::CommitTyped() {
    if (!m_->contentReady || m_->closing || (job_ && m_->jobFlags != JobFlags::Quiet)) return true;
    if (m_->renaming) CommitRename(true);
    LeaveField();
    return (job_ && m_->jobFlags != JobFlags::Quiet) || CommitTyping();
}

void EditorWindow::Save() {
    if (!m_->contentReady) return;
    const bool busy = job_ && m_->jobFlags != JobFlags::Quiet;
    if (!CommitTyped()) { m_->closeAfterSave = false; return; }
    if (auto reason = Blocked()) { m_->closeAfterSave = false; Note(reason,true); return; }
    if (job_) { if (!busy) m_->afterJobs = [this] { Save(); }; return; }   // also a job that the typed value just started
    if (EditsInProject()) { SaveDraft(); return; }
    if (CopyCommand()) { RunCopyCommand(); return; }
    if (NewCopyOnly()) { SaveAs(); return; }
    if (HasPendingName() && !SaveInPlace()) { SaveAs(); return; }   // renamed: Save = Save as with that name
    int fmt = FormatForExt(Ext());
    if (fmt < 0) {
        Note(L"Pluto can't write " + ToLower(Ext()) + L" files. Choose a format to save a copy.");
        SaveAs();
        return;
    }
    if (!undo_.Dirty()) {
        NoteInfo(L"No changes to save");
        if (m_->closeAfterSave) { m_->closeAfterSave = false; DoClose(); }
        return;
    }
    if (CfgBool(L"edit.confirm_overwrite", true) && !g_testNoConfirm) {
        bool dontAsk = false;
        std::wstring custom = ConfirmSaveText();
        int a = !SaveInPlace()
            ? Ask(L"Replace the original?", L"Your edits will overwrite this file. This can't be undone." +
                  (custom.empty() ? L"" : L"\n" + custom),
                  {L"&Replace", L"Save a &copy…"}, L"Don't ask again", &dontAsk, -1, FileName())
            : Ask(L"Apply the changes?", custom, {L"&Apply"}, L"Don't ask again", &dontAsk, -1);
        if (a < 0) { m_->closeAfterSave = false; return; }
        if (dontAsk && a == 0) {
            if (g_testMode) { g_testNoConfirm = true; TLog(L"don't ask again: edit.confirm_overwrite=0 (test: not written)"); }
            else CfgSetInt(L"edit.confirm_overwrite", 0);
        }
        if (a == 1) { SaveAs(); return; }
    }
    auto formats = SaveFormats();
    SaveRequest r;
    r.path = path_;
    r.format = fmt;
    r.option = formats[fmt].options.empty() ? -1 : formats[fmt].defaultOption;
    if (g_testMode && g_pendingOption >= 0 && !formats[fmt].options.empty()) { r.option = g_pendingOption; g_pendingOption = -1; }
    r.overwrite = true;
    StartSave(r, m_->openedRevision);
}

void EditorWindow::ReviewSavedCopy(CopyReviewAction review) {
    if (!m_->contentReady || m_->closing || m_->closeAfterSave || m_->closeAfterJob) return;
    if (job_) {
        if (m_->jobFlags == JobFlags::Quiet) m_->afterJobs = [this, review] { ReviewSavedCopy(review); };
        return;
    }
    if (NeedsRenderedCopy() || HasPendingName()) {
        if (Ask(L"Save an edited copy first?",
                L"This action reads a saved file. Save your changes to a new copy to include them and keep the original.",
                {L"&Save a copy and continue"}, L"", nullptr, -1) == 0)
            SaveAs(review);
        return;
    }
    if (!m_->openedRevision.Valid()) {
        Note(L"Couldn't verify the saved file. Save a new copy first.", true);
        return;
    }
    OpenCopyReview({Path(), Hwnd()}, review == CopyReviewAction::Pack, &m_->openedRevision);
}

void EditorWindow::SaveAs(CopyReviewAction review) {
    if (!m_->contentReady) return;
    const bool busy = job_ && m_->jobFlags != JobFlags::Quiet;
    if (!CommitTyped()) { m_->closeAfterSave = false; return; }
    if (auto reason = Blocked()) { m_->closeAfterSave = false; Note(reason,true); return; }
    if (SaveInPlace()) { Save(); return; }
    if (job_) { if (!busy) m_->afterJobs = [this, review] { SaveAs(review); }; return; }
    SaveRequest r;
    r.review = review;
    if (!PickSavePath(r)) { m_->closeAfterSave = false; return; }
    r.overwrite = _wcsicmp(r.path.c_str(), path_.c_str()) == 0;
    if (r.overwrite) {
        m_->closeAfterSave = false;
        Note(L"Choose a different name to save a copy.", true);
        return;
    }
    auto destination = std::make_shared<EditFileRevision>();
    auto inspect = InspectNewCopy(r);
    bool fresh = bool(inspect);
    RunJob(L"Saving " + NameOf(r.path), [path = r.path, destination, inspect](Job& job, std::wstring& err) {
        job.Progress(0.f, L"Checking the destination");
        *destination = ReadEditFileRevision(path);
        return !inspect || !destination->Missing() || inspect(job, err);
    }, [this, r, destination, fresh](bool ok, bool cancelled, const std::wstring& err) {
        if (!ok) {
            m_->closeAfterSave = false;
            if (!cancelled && !err.empty()) Note(err, true);
            return;
        }
        if (!destination->Valid() && !destination->Missing()) {
            m_->closeAfterSave = false;
            Note(L"Couldn't check " + NameOf(r.path) + L": " + SysError(destination->error), true);
            return;
        }
        if ((fresh || NewCopyOnly() || r.review != CopyReviewAction::None) && !destination->Missing()) {
            m_->closeAfterSave = false;
            Note(L"Choose a new file name to preserve the existing file.", true); return;
        }
        if (destination->SameFile(m_->openedRevision)) {
            m_->closeAfterSave = false;
            Note(L"That name points to the original. Choose a different name or use Replace original.", true);
            return;
        }
        if (destination->Valid() && Ask(L"Replace existing file?", r.path + L" will be replaced with your edits.",
                                       {L"&Replace"}, L"", nullptr, -1) < 0) {
            m_->closeAfterSave = false;
            return;
        }
        // Save As can replace a different file, but it must still be the one the user confirmed.
        StartSave(r, *destination);
    }, JobFlags::DocumentSave);
}

void EditorWindow::StartSave(const SaveRequest& r, const EditFileRevision& expected) {
    const bool inPlace = SaveInPlace();
    if (!inPlace && r.overwrite && !expected.Valid()) {
        m_->closeAfterSave = false;
        Note(L"Couldn't verify the original. Choose Save a copy to keep your edits.", true);
        return;
    }
    std::wstring err;
    SaveWork work;
    try { work = PrepareSave(r, err); } catch (...) { err = L"unexpected error"; }
    if (!work) { Note(err.empty() ? L"Nothing to save" : err, true); m_->closeAfterSave = false; return; }
    auto published = std::make_shared<EditFileRevision>();
    auto kept = std::make_shared<std::wstring>();   // where a failed save left the edited copy
    double t0 = NowMs();
    TLog(L"save started: " + r.path + Format(L" (format %d, option %d)", r.format, r.option));
    RunJob(L"Saving " + NameOf(r.path),
        [work, r, expected, inPlace, published, kept](Job& job, std::wstring& e) {
            if (inPlace) return work({}, job, e);
            auto explain = [&](DWORD why) {
                if (why == ERROR_REVISION_MISMATCH)
                    return std::wstring(L"the destination changed. Choose Save a copy and pick another name.");
                if (why == ERROR_RETRY)
                    return std::wstring(L"the destination changed during replacement. The previous file was kept for recovery.");
                if (why == ERROR_FILE_EXISTS || why == ERROR_ALREADY_EXISTS)
                    return std::wstring(L"that name is already in use. Choose a new name.");
                return SysError(why);
            };
            if (expected.Valid() && !ReadEditFileRevision(r.path).Matches(expected)) {
                e = explain(ERROR_REVISION_MISMATCH);
                return false;
            }
            if (job.Cancelled()) return false;
            EditSaveStage stage;
            if (DWORD result = stage.Create(r.path); result != ERROR_SUCCESS) {
                e = explain(result);
                return false;
            }
            stage.Attach(job);
            if (!work(stage.File(), job, e) || job.Cancelled()) return false;
            const DWORD result = stage.Publish(r.path, expected, job, *published);
            if (result == ERROR_SUCCESS) return true;
            e = explain(result);
            if (!stage.CompanionError().empty()) e = stage.CompanionError() + L" " + e;
            *kept = stage.Recovery();
            return false;
        },
        [this, r, published, kept, inPlace, t0](bool ok, bool cancelled, const std::wstring& e) {
            double ms = NowMs() - t0;
            if (ok) {
                if (!r.overwrite && RetainSourceAfterCopy(r)) {
                    // A lossy export is not a save of the editable document.
                    Note(L"Saved " + NameOf(r.path) + L" · Still editing " + FileName());
                    TLog(L"exported copy, kept source: " + r.path);
                    try { OnCopied(r); } catch (...) {}
                    if (ctx_.onSaved) { try { ctx_.onSaved(r.path); } catch (...) {} }
                    if (m_->closeAfterSave) { m_->closeAfterSave = false; RequestClose(); }
                    return;
                }
                path_ = r.path;
                m_->canReplaceSource = !NewCopyOnly() && FormatForExt(Ext()) >= 0;
                m_->openedRevision = *published;
                m_->renameTo.clear();
                if (!EditsInProject()) undo_.MarkSaved();
                UpdateTitle();
                if (inPlace) Note(L"Changes applied");
                else if (published->Valid()) Note(Format(L"Saved %s (%s)", NameOf(r.path).c_str(), FormatSize(published->size).c_str()));
                else Note(L"Saved " + NameOf(r.path));
                TLog(Format(L"saved %s in %.1f ms", r.path.c_str(), ms));
                try { OnSaved(r); } catch (...) {}
                if (ctx_.onSaved) { try { ctx_.onSaved(r.path); } catch (...) {} }
                if (m_->closeAfterSave) {
                    m_->closeAfterSave = false;
                    // A flattened export can finish while the project still has unsaved edits.
                    if (EditsInProject()) RequestClose();
                    else DoClose();
                } else if (r.review != CopyReviewAction::None && !NeedsRenderedCopy()) ReviewSavedCopy(r.review);
            } else {
                m_->closeAfterSave = false;
                if (cancelled) {
                    Note(L"Save cancelled");
                    TLog(Format(L"save cancelled after %.1f ms", ms));
                } else {
                    std::wstring failure = L"Couldn't save: " + (e.empty() ? std::wstring(L"unknown error") : e);
                    Note(failure, true);
                    TLog(failure);
                    if (!kept->empty()) SaveKept(e, *kept);
                }
            }
        }, JobFlags::DocumentSave);
}

// The edited copy is safe, but under a name nobody would find: say where, for as long as it takes to read.
void EditorWindow::SaveKept(const std::wstring& why, const std::wstring& folder) {
    TLog(L"dialog: \"Couldn't save\" Recovery files: " + folder);
    if (g_testMode) return;
    ui::DialogOptions d;
    d.owner = hwnd_;
    d.title = L"Couldn't save";
    d.fileName = FileName();
    d.body = (why.empty() ? L"" : wchar_t(towupper(why[0])) + why.substr(1) + (why.back() == L'.' ? L"" : L".") + L"\n\n") +
             L"Your edited copy is kept in this folder:\n" + folder;
    d.buttons = {L"&Open folder", L"&Close"};
    d.cancel = 1;
    d.dark = theme_.dark ? 1 : 0;
    d.icon = ui::DialogIcon::Error;
    if (ui::ShowDialog(d) == 0) ShellExecuteW(hwnd_, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void EditorWindow::RequestClose() {
    // WM_CLOSE can still be sent to a disabled owner from the taskbar. Never
    // stack another save prompt or discard changes underneath a modal window.
    if (m_->closing || !IsWindowEnabled(hwnd_)) return;
    if (!job_) {
        if (!CommitTyped()) return;
        if (job_) { m_->closeAfterJob = true; return; }   // the typed value started it: let it finish, then ask
    }
    if (!job_) PrepareForClose();
    if (job_) {
        // Only the document save handler consumes closeAfterSave. A frame,
        // subtitles or a draft may also have a title beginning with "Saving".
        if (m_->jobFlags == JobFlags::DocumentSave) {
            Note(L"Saving. The editor closes when it's done.");
            m_->closeAfterSave = true;
            return;
        }
        if (m_->jobFlags != JobFlags::NoCancel && (m_->jobFlags != JobFlags::Quiet || !HasDrafts())) job_->Cancel();
        m_->closeAfterJob = true;
        return;
    }
    if (undo_.Dirty() && m_->contentReady && EditsInProject()) {
        int a = Ask(L"Save changes to the image project?",
                    L"Exported copies are separate. Discarding also removes this session's recovery file.",
                    {L"&Save project", L"&Discard changes"}, L"", nullptr, -1, FileName());
        if (a < 0) return;
        if (a == 0) { SaveDraft(false, [this](bool saved) { if (saved) DoClose(); }); return; }
    } else if (undo_.Dirty() && m_->contentReady && HasDrafts()) {
        if (m_->videoWorkspace) {
            int a = Ask(L"Save your project?", L"Exported videos do not include editable clips, layers or titles. Save a draft to continue later.",
                        {L"&Save draft", L"Do&n't save"}, L"", nullptr, 1, FileName());
            if (a < 0) return;
            if (a == 0) { SaveDraft(false, [this](bool saved) { if (saved) DoClose(); }); return; }
        } else {
            int a = Ask(L"Save your edit?", L"A draft keeps the clips, cuts and titles so you can continue later. The video itself stays as it is.",
                        {L"&Save draft", SaveReplaces() ? L"&Replace original" : L"Save a &copy…", L"Do&n't save"}, L"", nullptr, 2, FileName());
            if (a < 0) return;
            if (a == 0) { SaveDraft(false, [this](bool saved) { if (saved) DoClose(); }); return; }
            if (a == 1) { m_->closeAfterSave = true; Save(); return; }
        }
    } else if (undo_.Dirty() && m_->contentReady) {
        int a = Ask(L"Save changes?", L"Your edits will be lost if you don't save them.",
                    {SaveInPlace() ? L"&Save" : SaveReplaces() ? L"&Replace original" : L"Save a &copy…", L"Do&n't save"}, L"", nullptr, 1, FileName());
        if (a < 0) return;
        if (a == 0) { m_->closeAfterSave = true; Save(); return; }
    }
    DoClose();
}

// Windows asks every window before it signs out or restarts. A reason beside the name tells the user why it waits.
bool EditorWindow::HoldsWindows() {
    if (m_->closing || !hwnd_ || !m_->contentReady) return false;
    const bool saving = job_ && m_->jobFlags == JobFlags::DocumentSave;
    const bool idle = !job_;
    const bool unfinished = !CommitTyped() || (idle && job_);   // a typed name or value that is being applied
    if (!saving && !unfinished && !undo_.Dirty()) return false;
    ShutdownBlockReasonCreate(hwnd_, ((saving ? L"Saving " : L"Unsaved changes in ") + FileName()).c_str());
    return true;
}

bool EditorWindow::AskOneEnding(bool& crlf) {
    const int a = Ask(L"Use one line ending?", L"This file mixes line endings, and lines were added, removed or moved. Saving gives every line the same ending.",
                      {L"&Windows (CRLF)", L"&Unix (LF)"}, L"", nullptr, -1, FileName());
    if (a >= 0) crlf = a == 0;
    return a >= 0;
}

// ---- rename ---------------------------------------------------------------------------------------
// Only sets the name the next Save writes (a new file in the original folder); the file on disk is never renamed.
static const wchar_t* const kBadNameChars = L"\\/:*?\"<>|";
std::wstring EditorWindow::SaveName() const { return m_->saveText; }

bool EditorWindow::CanRename() const {
    std::wstring e = ExtOf(path_);
    return !SaveInPlace() && e != L"lnk" && e != L"url";
}
bool EditorWindow::SaveReplaces() const { return !HasPendingName() && m_->canReplaceSource; }
bool EditorWindow::HasPendingName() const { return !m_->renameTo.empty() && m_->renameTo != FileName(); }
std::wstring EditorWindow::DisplayName() const { return HasPendingName() ? m_->renameTo : FileName(); }

void EditorWindow::ArmPreparedRows(std::function<void(StartFileDrag)> prepare) {
    const auto pt = m_->mouse;
    filedrag::Arm(hwnd_, {LONG(pt.x * scale_), LONG(pt.y * scale_)},
        [prepare = std::move(prepare)](filedrag::Ticket ticket) {
            prepare([ticket](std::vector<std::wstring> files) { filedrag::Files(ticket, std::move(files)); });
        });
}

void EditorWindow::ArmFileRows(std::vector<std::wstring> files) {
    if (files.empty()) return;
    ArmPreparedRows([files = std::move(files)](StartFileDrag start) mutable { start(std::move(files)); });
}

void EditorWindow::AcceptFileDrops() { if (hwnd_) DragAcceptFiles(hwnd_, TRUE); }

void EditorWindow::BeginRename() {
    if (m_->renaming || !m_->openFailed.empty() || !CanRename() || !m_->contentReady || job_ || m_->closing) return;
    m_->renaming = true;
    m_->rnText = DisplayName();
    size_t d = m_->rnText.find_last_of(L'.');
    m_->rnAnchor = 0;
    m_->rnCaret = int(d == std::wstring::npos || d == 0 ? m_->rnText.size() : d);   // stem selected, extension left alone
    m_->capture = Impl::Region::None;
    SetFocus(hwnd_);
    Invalidate();
}

void EditorWindow::CommitRename(bool accept) {
    if (!m_->renaming) return;
    m_->renaming = false;
    Invalidate();
    if (!accept) return;
    std::wstring n = m_->rnText;
    while (!n.empty() && (n.back() == L' ' || n.back() == L'.')) n.pop_back();
    while (!n.empty() && n.front() == L' ') n.erase(0, 1);
    std::wstring orig = FileName();
    size_t od = orig.find_last_of(L'.');
    std::wstring origDotExt = od == std::wstring::npos || od == 0 ? L"" : orig.substr(od);   // ".jpg" as written
    if (n.empty()) { Note(L"A file name can't be empty", true); return; }
    // Keep the extension when the user removed it (a different but writable one, e.g. .png, is a deliberate format change).
    if (!origDotExt.empty()) {
        size_t d = n.find_last_of(L'.');
        std::wstring ne = d == std::wstring::npos || d == 0 ? L"" : ToLower(n.substr(d + 1));
        if (ne != ToLower(origDotExt.substr(1)) && (ne.empty() || FormatForExt(ne) < 0)) n += origDotExt;
        else if (d == 0 && n.size() == origDotExt.size()) { Note(L"A file name can't be empty", true); return; }
    }
    std::wstring oldv = m_->renameTo, newv = n == orig ? std::wstring() : n;
    if (oldv == newv) return;
    m_->renameTo = newv;
    PushUndo(L"Rename", [this, oldv] { m_->renameTo = oldv; UpdateTitle(); }, [this, newv] { m_->renameTo = newv; UpdateTitle(); });
    UpdateTitle();
    Note(newv.empty() ? L"Name restored" : L"Save will create " + newv);
    TLog(L"rename: \"" + orig + L"\" -> \"" + (newv.empty() ? orig : newv) + L"\"");
}

void EditorWindow::RenameChar(wchar_t ch) {
    if (ch < 32) return;   // Enter / Esc / Backspace come through RenameKey
    if (wcschr(kBadNameChars, ch)) { Note(L"A file name can't contain  \\ / : * ? \" < > |", true); return; }
    int a = std::min(m_->rnAnchor, m_->rnCaret), b = std::max(m_->rnAnchor, m_->rnCaret);
    m_->rnText.replace(a, b - a, 1, ch);
    m_->rnCaret = m_->rnAnchor = a + 1;
    Invalidate();
}

bool EditorWindow::RenameKey(UINT vk, bool ctrl, bool shift) {
    auto& t = m_->rnText;
    int n = (int)t.size();
    auto move = [&](int c) { m_->rnCaret = std::clamp(c, 0, n); if (!shift) m_->rnAnchor = m_->rnCaret; };
    auto delSel = [&]() {
        int a = std::min(m_->rnAnchor, m_->rnCaret), b = std::max(m_->rnAnchor, m_->rnCaret);
        if (a == b) return false;
        t.erase(a, b - a); m_->rnCaret = m_->rnAnchor = a; return true;
    };
    switch (vk) {
    case VK_RETURN: case VK_TAB: CommitRename(true); return true;
    case VK_ESCAPE: CommitRename(false); return true;
    case VK_LEFT: if (!shift && m_->rnAnchor != m_->rnCaret) move(std::min(m_->rnAnchor, m_->rnCaret)); else move((int)doc::PrevChar(t, m_->rnCaret)); break;
    case VK_RIGHT: if (!shift && m_->rnAnchor != m_->rnCaret) move(std::max(m_->rnAnchor, m_->rnCaret)); else move((int)doc::NextChar(t, m_->rnCaret)); break;
    case VK_HOME: move(0); break;
    case VK_END: move(n); break;
    case VK_BACK: if (!delSel() && m_->rnCaret > 0) { const int to = (int)doc::PrevChar(t, m_->rnCaret); t.erase(to, m_->rnCaret - to); m_->rnCaret = m_->rnAnchor = to; } break;
    case VK_DELETE: if (!delSel() && m_->rnCaret < n) t.erase(m_->rnCaret, doc::NextChar(t, m_->rnCaret) - m_->rnCaret); break;
    default:
        if (ctrl && vk == 'A') { m_->rnAnchor = 0; m_->rnCaret = n; }
        else if (ctrl && vk == 'V' && OpenClipboard(hwnd_)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                if (auto* s = (const wchar_t*)GlobalLock(h)) {
                    std::wstring clip;
                    for (const wchar_t* c = s; *c && clip.size() < 260; ++c) if (*c >= 32 && !wcschr(kBadNameChars, *c)) clip += *c;
                    GlobalUnlock(h);
                    delSel();
                    t.insert(m_->rnCaret, clip);
                    m_->rnCaret = m_->rnAnchor = m_->rnCaret + (int)clip.size();
                }
            }
            CloseClipboard();
        }
        break;   // every other key is swallowed while typing (letters arrive as WM_CHAR)
    }
    Invalidate();
    return true;
}

void EditorWindow::ScheduleInspector(UINT delayMs) {
    if (!hwnd_) return;
    KillTimer(hwnd_, kTimerInspector);
    if (delayMs && !m_->closing) SetTimer(hwnd_, kTimerInspector, delayMs, nullptr);
}

void EditorWindow::ScheduleRecovery(UINT delayMs) {
    if (!hwnd_) return;
    KillTimer(hwnd_, kTimerRecovery);
    if (delayMs && !m_->closing) SetTimer(hwnd_, kTimerRecovery, delayMs, nullptr);
}

void EditorWindow::DoClose() {
    if (!hwnd_ || m_->closing) return;
    m_->closing = true;
    filedrag::Cancel(hwnd_);
    // remember the size (DIPs) + maximized state
    WINDOWPLACEMENT wp{sizeof wp};
    if (!g_testMode && GetWindowPlacement(hwnd_, &wp)) {
        RECT r = wp.rcNormalPosition;
        CfgSet(L"edit.window", Format(L"%d,%d,%d,%d,%d", r.left, r.top, int((r.right - r.left) / Scale()),
                                      int((r.bottom - r.top) / Scale()), wp.showCmd == SW_SHOWMAXIMIZED ? 1 : 0));
    }
    ScheduleRecovery(0);
    if (auto cleanup = CloseCleanup()) {
        // Only reach here after the user has committed to closing. Never block
        // the window thread on filesystem calls or remove a draft on Cancel.
        RunJob(L"Closing project", std::move(cleanup), [this](bool ok, bool, const std::wstring& err) {
            if (!ok) { m_->closing = false; Note(err, true); return; }
            PostMessageW(hwnd_, WM_APP_DESTROY, 0, 0);
        }, JobFlags::NoCancel);
        return;
    }
    // Destroy from a fresh message: callers up the stack (job done, button click) still use `this`.
    PostMessageW(hwnd_, WM_APP_DESTROY, 0, 0);
}

// ================================================================================ input
void EditorWindow::Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM w) {
    m_->mouse = pt;
    using R = Impl::Region;
    auto regionAt = [&](D2D1_POINT_2F p) {
        if (m_->canvasOnly) return R::Canvas;
        if (ui::InRect(m_->cmd, p)) return R::Cmd;
        if (ui::InRect(m_->status, p)) return R::Status;
        if (m_->hasPanel && ui::InRect(m_->panel, p)) return R::Panel;
        if (!m_->toolList.empty() && ui::InRect(m_->tools, p)) return R::Tools;
        if (ui::InRect(m_->canvas, p)) return R::Canvas;
        return R::None;
    };
    bool down = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN;
    bool up = msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP;
    if (down && !m_->fromKeys) {
        m_->keyAt = 0;
        if (CanvasEditing() && !ui::InRect(m_->canvas, pt)) CanvasFocus(0);
    }
    if (msg == WM_LBUTTONUP) m_->ReleaseStatus();
    // ---- modal job overlay: only Cancel works
    if (job_ && m_->jobFlags != JobFlags::Quiet) {
        // Preparing a ZIP selection can outlast the press that triggered it.
        // The drag subclass has retired its ticket on button-up, but the
        // canvas still owns capture until the normal mouse-up path runs.
        if (up && m_->capture == R::Canvas && !(w & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON))) {
            m_->capture = R::None;
            if (GetCapture() == hwnd_) ReleaseCapture();
        }
        if (m_->jobFlags != JobFlags::NoCancel && m_->cancelB.Track(msg, pt) && job_->CanCancel()) { job_->Cancel(); TLog(L"job cancel requested"); }
        Invalidate();
        return;
    }
    if (m_->renaming && down) {
        if (ui::InRect(m_->rnRect, pt)) {
            ui::Painter mp(nullptr, theme_, DWrite());
            float rel = pt.x - (m_->rnRect.left + 8) + m_->rnOffset;
            int best = 0; float bd = 1e9f;
            for (int i = 0; i <= (int)m_->rnText.size(); ++i) {
                float d = std::fabs(mp.MeasureText(m_->rnText.substr(0, i), 14.f) - rel);
                if (d < bd) { bd = d; best = i; }
            }
            m_->rnCaret = best;
            if (!(w & MK_SHIFT)) m_->rnAnchor = best;
            if (msg == WM_LBUTTONDBLCLK) {
                size_t dot = m_->rnText.find_last_of(L'.');
                m_->rnAnchor = 0;
                m_->rnCaret = int(dot && dot != std::wstring::npos ? dot : m_->rnText.size());
            }
            Invalidate();
            return;
        }
        CommitRename(true);   // a click anywhere else accepts
    }
    R reg = m_->capture != R::None ? m_->capture : regionAt(pt);
    if (down && m_->capture == R::None) { m_->capture = regionAt(pt); reg = m_->capture; SetCapture(hwnd_); }
    // A click outside a focused number field commits it.
    bool keepField = false;
    if (down && reg == R::Status)
        for (size_t i = 0; i < m_->statusB.size(); ++i)
            if (m_->statusList[i].keepField && m_->statusB[i].Hit(pt)) keepField = true;
    if (down && !keepField && !m_->focusLabel.empty()) {
        EnsurePanelLayout();
        bool inField = false;
        if (reg == R::Panel) {
            for (auto& it : m_->pdata.items)
                for (size_t k = 0; k < it->nums.size() && k < it->sub.size(); ++k)
                    if (it->nums[k].label == m_->focusLabel && ui::InRect(it->sub[k], pt)) inField = true;
        }
        if (!inField) LeaveField();
    }
    // ---- hover / tooltips
    std::wstring tip;
    D2D1_RECT_F tipRect{};
    int tipSide = 0;
    auto track = [&](ui::Button& b, const std::wstring& t, int side) -> bool {
        bool click = b.Track(msg, pt);
        if (b.hover && !t.empty()) { tip = t; tipRect = b.rect; tipSide = side; }
        return click;
    };
    D2D1_RECT_F fileIcon{10.f, 0, 40.f, kCmdH};
    if (ui::InRect(fileIcon, pt) && !CopyCommand() && !m_->renaming && m_->contentReady && !job_) {
        const bool allowed = CanDragSavedFile();
        tip = EditsInProject() ? L"Save a flattened copy and drag it from Explorer" :
              !allowed ? L"Save a copy before dragging your changes" :
              Dirty() ? L"Drag the saved file (without pending edits)" : L"Drag the saved file";
        tipRect = fileIcon;
        if (msg == WM_LBUTTONDOWN) {
            if (!allowed) Note(tip, true);
            else ArmFileRows({Path()});
        }
    }
    // Every widget gets every message so hover states clear when the mouse leaves.
    D2D1_POINT_2F offPt{-1e6f, -1e6f};
    auto feed = [&](R r) { return reg == r || msg == WM_MOUSELEAVE; };
    {
        UINT m = feed(R::Cmd) ? msg : WM_MOUSELEAVE;
        std::swap(msg, m);
        std::wstring ku = keys::First(L"edit.undo"), kr = keys::First(L"edit.redo");
        if (track(m_->undoB, L"Undo " + undo_.UndoLabel() + (ku.empty() ? L"" : L" (" + ku + L")"), 0) && undo_.CanUndo()) {
            undo_.Undo(); UpdateTitle(); OnHistoryChanged(); RebuildPanel(); TLog(L"undo");
        }
        if (track(m_->redoB, L"Redo " + undo_.RedoLabel() + (kr.empty() ? L"" : L" (" + kr + L")"), 0) && undo_.CanRedo()) {
            undo_.Redo(); UpdateTitle(); OnHistoryChanged(); RebuildPanel(); TLog(L"redo");
        }
        std::wstring ks = keys::First(L"edit.save"), ka = keys::First(L"edit.save_as");
        bool sa = track(m_->saveAsB, ExportTool() >= 0 ? std::wstring(tool_ == ExportTool() ? L"Export with these settings" : L"Choose export settings for a new copy") : L"Choose the name, folder and format for a copy" + (ka.empty() ? L"" : L" (" + ka + L")"), 0);
        const std::wstring saveTip = m_->videoWorkspace ? std::wstring(L"Save or reopen an editable project draft") :
            EditsInProject() ? std::wstring(L"Save the editable image project") : HasDrafts() ? std::wstring(L"Save or open a draft, or replace the original") : CopyCommand() ? CopyCommand() : SaveInPlace() ? L"Apply changes to " + FileName()
            : HasPendingName() ? L"Save a copy named " + m_->renameTo
            : m_->canReplaceSource ? L"Replace " + FileName() : std::wstring(L"Choose the name, folder and format for a copy");
        bool sv = track(m_->saveB, saveTip + (ks.empty() || HasDrafts() ? L"" : L" (" + ks + L")"), 0);
        if (track(m_->commandsB, L"More commands", 0)) {
            m_->capture = R::None;
            if (GetCapture() == hwnd_) ReleaseCapture();
            Menu menu;
            menu.Add(1, L"Undo", ku, m_->undoB.enabled);
            menu.Add(2, L"Redo", kr, m_->redoB.enabled);
            if (m_->saveB.rect.bottom <= 0) {
                menu.Separator();
                menu.Add(3, m_->videoWorkspace ? L"Project" : MenuLiteral(saveTip),
                         m_->videoWorkspace ? std::wstring() : ks, m_->saveB.enabled);
            }
            POINT at{LONG(m_->commandsB.rect.left * scale_), LONG((m_->commandsB.rect.bottom + 4) * scale_)};
            ClientToScreen(hwnd_, &at);
            UINT cmd = menu.Show(hwnd_, at);
            if (cmd == 1 || cmd == 2) {
                if (cmd == 1) undo_.Undo(); else undo_.Redo();
                UpdateTitle(); OnHistoryChanged(); RebuildPanel();
            }
            sv = cmd == 3;
        }
        std::wstring kr2 = keys::First(L"edit.rename");
        if (track(m_->renameB, L"Rename the saved copy" + (kr2.empty() ? L"" : L" (" + kr2 + L")"), 2) && CanRename()) { m_->capture = R::None; ReleaseCapture(); BeginRename(); }
        if (msg == WM_LBUTTONDBLCLK && CanRename() && !m_->renaming && ui::InRect(m_->nameRect, pt)) { m_->capture = R::None; ReleaseCapture(); BeginRename(); }
        std::swap(msg, m);
        if (sa) { m_->capture = R::None; ReleaseCapture(); if (ExportTool() < 0) SaveAs(); else if (tool_ == ExportTool()) ExportNow(); else SetTool(ExportTool()); }
        if (sv) {
            m_->capture = R::None; ReleaseCapture();
            if (HasDrafts() && (m_->videoWorkspace || !NewCopyOnly())) {
                const auto& anchor = m_->saveB.rect.bottom > 0 ? m_->saveB.rect : m_->commandsB.rect;
                POINT at{LONG(anchor.left * scale_), LONG((anchor.bottom + 4) * scale_)};
                ClientToScreen(hwnd_, &at);
                ShowSaveMenu(at);
            } else Save();
        }
    }
    {
        UINT m = feed(R::Tools) ? msg : WM_MOUSELEAVE;
        std::swap(msg, m);
        int clicked = -1;
        for (size_t i = 0; i < m_->toolList.size(); ++i) {
            auto& t = m_->toolList[i];
            if (m_->toolB[i].rect.bottom <= 0) continue;
            std::wstring k = t.action ? keys::First(t.action) : L"";
            if (track(m_->toolB[i], t.label + (k.empty() ? L"" : L"  (" + k + L")"), 1)) clicked = (int)i;
        }
        bool more = m_->moreTools.rect.bottom > 0 && track(m_->moreTools, L"All tools", 1);
        std::swap(msg, m);
        if (more) { m_->capture = R::None; ReleaseCapture(); ShowTools(); Invalidate(); return; }
        if (clicked >= 0) { SetTool(ExportTool() >= 0 && tool_ == m_->toolList[clicked].id ? -1 : m_->toolList[clicked].id); TLog(L"tool: " + m_->toolList[clicked].label); }
    }
    {
        UINT m = feed(R::Status) ? msg : WM_MOUSELEAVE;
        std::swap(msg, m);
        int clicked = -1;
        for (size_t i = 0; i < m_->statusList.size() && i < m_->statusB.size(); ++i)
            if (track(m_->statusB[i], m_->statusList[i].tip, 2)) clicked = (int)i;
        std::swap(msg, m);
        if (reg == R::Status && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) {
            for (size_t i = 0; i < m_->statusB.size(); ++i) {
                if (!m_->statusB[i].Hit(pt) || !m_->statusList[i].onHold) continue;
                m_->heldStatus = m_->statusList[i].onHold;
                m_->heldStatus(true);
                break;
            }
        }
        if (clicked >= 0) {
            auto click = m_->statusList[clicked].onClick;
            if (click) click();
        }
    }
    // ---- panel. Callbacks are deferred until after the loop: they may rebuild the panel (items die).
    std::vector<std::function<void()>> after;
    if (m_->hasPanel) {
        UINT m = feed(R::Panel) ? msg : WM_MOUSELEAVE;
        D2D1_POINT_2F pp = feed(R::Panel) ? pt : offPt;
        if (msg == WM_MOUSEWHEEL && reg == R::Panel) {
            m_->panelScroll -= GET_WHEEL_DELTA_WPARAM(w) / 120.f * 48.f;
            m_->panelDirty = true;
        } else {
            // Key(VK_RETURN) above can call RebuildPanel during this message.
            if (reg == R::Panel) EnsurePanelLayout();
            bool stop = false;
            for (auto& upi : m_->pdata.items) {
                if (stop) break;
                PanelItem& it = *upi;
                bool mine = !m_->panelCapture || m_->panelCapture == &it;
                UINT mm = mine ? m : WM_MOUSELEAVE;
                switch (it.kind) {
                case PanelItem::Slider: {
                    if (mm == WM_LBUTTONDBLCLK && ui::InRect(it.slider.rect, pp) && !std::isnan(it.def)) {
                        it.value = it.def;
                        it.slider.value = (it.value - it.vmin) / (it.vmax - it.vmin);
                        it.slider.dragging = false;
                        if (m_->panelCapture == &it) m_->panelCapture = nullptr;
                        after.push_back([f = it.onSlide, v = it.value] { if (f) f(v, true); });
                        stop = true;
                        break;
                    }
                    if (it.slider.Track(mm, pp)) {
                        float v = it.vmin + it.slider.value * (it.vmax - it.vmin);
                        if (it.step > 0) v = std::round(v / it.step) * it.step;
                        it.value = std::clamp(v, it.vmin, it.vmax);
                        if (!it.slider.dragging) it.slider.value = (it.value - it.vmin) / (it.vmax - it.vmin);
                        if (it.slider.dragging) m_->panelCapture = &it;
                        after.push_back([f = it.onSlide, v = it.value, fin = !it.slider.dragging] { if (f) f(v, fin); });
                    }
                    break;
                }
                case PanelItem::Toggle:
                    if (it.toggle.Track(mm, pp)) { after.push_back([f = it.onToggle, on = it.toggle.on] { if (f) f(on); }); stop = true; }
                    break;
                case PanelItem::Dropdown:
                    if (it.btns[0].Track(mm, pp)) {
                        std::vector<std::wstring> opts = it.options;
                        int sel = it.sel;
                        POINT sp{LONG(it.ctl.left * scale_), LONG(it.ctl.top * scale_)};
                        ClientToScreen(hwnd_, &sp);
                        RECT ctl{sp.x, sp.y, sp.x + LONG((it.ctl.right - it.ctl.left) * scale_), sp.y + LONG((it.ctl.bottom - it.ctl.top) * scale_)};
                        after.push_back([this, opts, sel, ctl, f = it.onSelect] {
                            Menu menu;
                            for (size_t k = 0; k < opts.size(); ++k) menu.Radio(UINT(k + 1), opts[k], (int)k == sel);
                            UINT id = menu.ShowDropDown(hwnd_, ctl);
                            if (id && f) f(int(id) - 1);
                        });
                        stop = true;
                    }
                    break;
                case PanelItem::Segmented:
                    for (size_t k = 0; k < it.segs.size(); ++k) {
                        if (it.btns[k].Track(mm, pp)) {
                            it.sel = (int)k;
                            after.push_back([f = it.onSelect, k] { if (f) f((int)k); });
                            stop = true;
                        } else if (it.btns[k].hover && !it.segs[k].tip.empty()) { tip = it.segs[k].tip; tipRect = it.btns[k].rect; tipSide = 0; }
                    }
                    break;
                case PanelItem::Buttons:
                    for (size_t k = 0; k < it.buttons.size(); ++k) {
                        it.btns[k].enabled = it.buttons[k].Enabled() && !job_;
                        if (!it.btns[k].enabled && mm == WM_MOUSEMOVE && ui::InRect(it.btns[k].rect, pp)) {
                            tip = it.buttons[k].Help(); tipRect = it.btns[k].rect; tipSide = 0;
                        }
                        if (it.btns[k].Track(mm, pp)) { after.push_back(it.buttons[k].onClick); stop = true; }
                        else if (it.btns[k].hover && !it.buttons[k].tip.empty()) { tip = it.buttons[k].Help(); tipRect = it.btns[k].rect; tipSide = 0; }
                    }
                    break;
                case PanelItem::Swatches: {
                    if (mm == WM_LBUTTONDOWN || mm == WM_LBUTTONDBLCLK) {
                        for (size_t k = 0; k < it.sub.size() && !stop; ++k) {
                            if (!ui::InRect(it.sub[k], pp)) continue;
                            if (k == it.colors.size()) {
                                it.pickerOpen = !it.pickerOpen;
                                m_->panelDirty = true;
                            } else {
                                it.color = it.colors[k];
                                RgbToHsv(it.color, it.hh, it.ss, it.vv);
                                after.push_back([f = it.onColor, c = it.color] { if (f) f(c, true); });
                            }
                            stop = true;
                        }
                        if (stop) break;
                        if (it.pickerOpen && ui::InRect(Inset(it.sv, -6, -6), pp)) it.pickDrag = 1, m_->panelCapture = &it;
                        else if (it.pickerOpen && ui::InRect(Inset(it.hue, -6, -6), pp)) it.pickDrag = 2, m_->panelCapture = &it;
                    }
                    if (it.pickDrag && (mm == WM_MOUSEMOVE || mm == WM_LBUTTONDOWN || mm == WM_LBUTTONDBLCLK || mm == WM_LBUTTONUP)) {
                        if (it.pickDrag == 1) {
                            it.ss = std::clamp((pp.x - it.sv.left) / (it.sv.right - it.sv.left), 0.f, 1.f);
                            it.vv = 1 - std::clamp((pp.y - it.sv.top) / (it.sv.bottom - it.sv.top), 0.f, 1.f);
                        } else it.hh = std::clamp((pp.x - it.hue.left) / (it.hue.right - it.hue.left), 0.f, 1.f) * 359.9f;
                        it.color = HsvToRgb(it.hh, it.ss, it.vv);
                        bool fin = mm == WM_LBUTTONUP;
                        if (fin) it.pickDrag = 0;
                        after.push_back([f = it.onColor, c = it.color, fin] { if (f) f(c, fin); });
                    }
                    break;
                }
                case PanelItem::Numbers:
                    if (mm == WM_MOUSEMOVE && (w & MK_LBUTTON) && m_->fieldDrag) m_->field.MouseAt(pp, false, true);
                    if (mm == WM_LBUTTONUP) m_->fieldDrag = false;
                    if (mm == WM_LBUTTONDOWN || mm == WM_LBUTTONDBLCLK)
                        for (size_t k = 0; k < it.nums.size() && k < it.sub.size(); ++k)
                            if (ui::InRect(it.sub[k], pp)) {
                                // The first click selects everything, the next one puts the cursor there.
                                if (m_->focusLabel != it.nums[k].label) m_->FocusField(it.nums[k]);
                                else if (mm == WM_LBUTTONDBLCLK) m_->field.SelectAll();
                                else { m_->field.MouseAt(pp, true, (w & MK_SHIFT) != 0); m_->fieldDrag = true; }
                                SetFocus(hwnd_);
                                stop = true;
                            }
                    break;
                default: break;
                }
            }
        }
        if (up && m_->panelCapture) {
            m_->panelCapture->slider.dragging = false;
            m_->panelCapture->pickDrag = 0;
            m_->panelCapture = nullptr;
        }
    }
    // ---- canvas
    if (!m_->openFailed.empty()) {}   // no content to work on
    else if (reg == R::Canvas || (msg == WM_MOUSELEAVE && m_->canvasHover)) {
        D2D1_POINT_2F cp = CanvasPoint(pt);
        m_->canvasHover = msg != WM_MOUSELEAVE && ui::InRect(m_->canvas, pt);
        try { CanvasMouse(msg, cp, w); } catch (...) {}
    } else if (m_->canvasHover && msg == WM_MOUSEMOVE) {
        m_->canvasHover = false;
        CanvasMouse(WM_MOUSELEAVE, {-1e6f, -1e6f}, 0);
    }
    if (up && m_->capture != R::None) {
        bool anyDown = (w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) != 0;
        if (!anyDown) { m_->capture = R::None; if (GetCapture() == hwnd_) ReleaseCapture(); }
    }
    if (tip != m_->tip) { m_->tip = tip; m_->tipRect = tipRect; m_->tipSide = tipSide; m_->tipSince = NowMs(); m_->tipShown.clear(); }
    else if (!tip.empty()) m_->tipRect = tipRect;
    if (down) m_->tip.clear();
    for (auto& f : after) { try { if (f) f(); } catch (...) {} }
    if (!m_->panelCapture && m_->rebuildPending) RebuildPanel();
    Invalidate();
}

bool EditorWindow::Key(UINT vk, bool ctrl, bool shift, bool scriptedHistory) {
    // Read the event once. Synthetic history steps have explicit modifiers
    // and must not depend on another application's live Alt state.
    const auto historyKey = scriptedHistory ? keys::Combo{vk, ctrl, shift, false} : keys::Pressed(vk, ctrl, shift);
    // ---- modal job: Esc cancels
    if (job_ && m_->jobFlags != JobFlags::Quiet) {
        if (vk == VK_ESCAPE && m_->jobFlags != JobFlags::NoCancel && job_->CanCancel()) { job_->Cancel(); TLog(L"job cancel requested"); Invalidate(); }
        return true;
    }
    if (m_->composing || vk == VK_PROCESSKEY) return false;
    if (m_->renaming) return RenameKey(vk, ctrl, shift);
    if (ControlKey(vk, ctrl, shift)) { Invalidate(); return true; }
    if (CanvasEditing() && !ctrl) {
        if (vk == VK_ESCAPE) FocusCanvas(0);
        else OnKey(vk, ctrl, shift);
        return true;
    }
    if (auto action = InspectorAction(); action && keys::Is(action, vk, ctrl, shift)) {
        if (!keys::IsRepeat()) ToggleInspector();
        return true;
    }
    // ---- focused number field
    if (!m_->focusLabel.empty() && (!m_->inspectorHidden || vk == VK_RETURN)) {
        Panel::Num* num = nullptr;
        for (auto& it : m_->pdata.items) for (auto& n : it->nums) if (n.label == m_->focusLabel) num = &n;
        if (!num) { m_->focusLabel.clear(); }
        else {
            auto commit = [&](double v) {
                v = std::clamp(v, num->vmin, num->vmax);
                auto f = num->onCommit;
                num->value = v;
                m_->field.Set(Impl::FieldText(*num));
                if (f) f(v);
            };
            auto typed = [&] {
                wchar_t* end = nullptr;
                const double v = wcstod(m_->field.text.c_str(), &end);
                return end == m_->field.text.c_str() ? std::nan("") : v;
            };
            switch (vk) {
            case VK_RETURN: case VK_TAB:
                m_->focusLabel.clear();
                if (num->isText) {
                    auto f = num->onText;
                    std::wstring v = m_->field.text;
                    num->text = v;
                    if (f) f(v);
                } else if (const double v = typed(); !std::isnan(v)) commit(v);
                Invalidate();
                return true;
            case VK_ESCAPE: m_->focusLabel.clear(); Invalidate(); return true;
            case VK_UP: case VK_DOWN:
                if (num->isText) break;
                commit((std::isnan(typed()) ? num->value : typed()) + (vk == VK_UP ? num->step : -num->step) * (shift ? 10 : 1));
                Invalidate();
                return true;
            }
            // Copy, cut and paste belong to the field while it has the keyboard, never to what is selected behind it.
            // AltGr (Ctrl + Alt) types characters on many keyboards.
            const bool letter = vk >= 'A' && vk <= 'Z';
            bool changed = false;
            if (!(ctrl && (GetKeyState(VK_MENU) < 0 || (shift && letter))) && m_->field.Key(vk, ctrl, shift, hwnd_, &changed)) {
                if (std::exchange(m_->field.cut, false)) Note(L"The pasted text was too long and was shortened.", true);
                Invalidate();
                return true;
            }
            if (!ctrl) return true;   // characters arrive as WM_CHAR; swallow other keys while typing
        }
    }
    // ---- editor first (it returns true only for keys it really used)
    if (m_->openFailed.empty()) try { if (OnKey(vk, ctrl, shift)) { Invalidate(); return true; } } catch (...) {}
    // ---- shell shortcuts
    if (!m_->canvasOnly && !m_->toolList.empty() && keys::Is(L"menu", vk, ctrl, shift)) {
        ShowTools();
        return true;
    }
    if (keys::Is(L"edit.undo", historyKey)) {
        if (undo_.CanUndo()) { std::wstring l = undo_.UndoLabel(); undo_.Undo(); UpdateTitle(); OnHistoryChanged(); RebuildPanel(); Note(L"Undid " + l); }
        return true;
    }
    if (keys::Is(L"edit.redo", historyKey)) {
        if (undo_.CanRedo()) { std::wstring l = undo_.RedoLabel(); undo_.Redo(); UpdateTitle(); OnHistoryChanged(); RebuildPanel(); Note(L"Redid " + l); }
        return true;
    }
    if (keys::Is(L"edit.save", vk, ctrl, shift)) { Save(); return true; }
    if (keys::Is(L"edit.save_as", vk, ctrl, shift)) { SaveAs(); return true; }
    if (keys::Is(L"edit.close", vk, ctrl, shift)) { RequestClose(); return true; }
    if (keys::Is(L"edit.rename", vk, ctrl, shift)) { if (CanRename()) BeginRename(); return true; }
    for (auto& t : m_->toolList)
        if (t.action && keys::Is(t.action, vk, ctrl, shift)) { SetTool(t.id); return true; }
    return false;
}

#include "edit/edit_shell_keys.h"

// ================================================================================ window procedure
LRESULT CALLBACK EditorWindow::WndProcStatic(HWND h, UINT m, WPARAM w, LPARAM l) {
    EditorWindow* self = nullptr;
    if (m == WM_NCCREATE) {
        self = static_cast<EditorWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd_ = h;
    } else self = reinterpret_cast<EditorWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self) return DefWindowProcW(h, m, w, l);
    return self->WndProc(m, w, l);
}

LRESULT EditorWindow::WndProc(UINT msg, WPARAM w, LPARAM l) {
    HWND h = hwnd_;
    auto dip = [this](LPARAM lp) { return D2D1::Point2F(GET_X_LPARAM(lp) / scale_, GET_Y_LPARAM(lp) / scale_); };
    // Look inputs: Windows dark mode / accent / transparency / high contrast / energy saver, or Settings in the resident
    // (its message: this process has its own copy of pluto.ini, read it again first).
    if ((msg && msg == ConfigSavedMessage()) || msg == ui::LookChangedMessage()) {
        if (msg == ui::LookChangedMessage()) ConfigReloadThen(h,WM_APP + 176);
        else if (!l && w != GetCurrentProcessId()) ConfigReloadThen(h,0);
        return 0;
    }
    if (msg == WM_SETTINGCHANGE) {
        const float requested = ui::TextScale();
        if (requested != requestedText_) {
            requestedText_ = requested;
            Layout();
            ShowInPanel(m_->keyAt);
            Invalidate();
        }
    }
    if (msg == WM_APP + 176 || ui::IsLookChange(msg, w, l)) {
        LoadTheme();
        Invalidate();
        if (msg == WM_APP + 176) return 0;
    }
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        Paint();
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) return 0;
        Layout();
        if (m_->shown && dc_) { EnsureSwapChain(); Paint(); }   // draw now: smooth live resizing
        return 0;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(w);
        scale_ = dpi_ / 96.f;
        if (dc_) dc_->SetDpi((float)dpi_, (float)dpi_);
        if (dc_) dc_->SetTarget(nullptr);
        m_->backBuffer.Reset();   // recreated with the new DPI
        const RECT* r = reinterpret_cast<const RECT*>(l);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        Invalidate();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(l);
        float s = GetDpiForWindow(h) / 96.f;
        mm->ptMinTrackSize = {LONG(720 * s), LONG(480 * s)};
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            POINT p; GetCursorPos(&p); ScreenToClient(h, &p);
            D2D1_POINT_2F pt{p.x / scale_, p.y / scale_};
            HCURSOR c = nullptr;
            if (job_ && m_->jobFlags != JobFlags::Quiet) c = LoadCursorW(nullptr, IDC_APPSTARTING);
            else if (m_->openFailed.empty() && ui::InRect(m_->canvas, pt) &&
                     (m_->canvasOnly || (!ui::InRect(m_->panel, pt) && !ui::InRect(m_->tools, pt)))) { try { c = CanvasCursor(CanvasPoint(pt)); } catch (...) {} }
            else if (m_->hasPanel && ui::InRect(m_->panel, pt)) {
                EnsurePanelLayout();
                for (auto& it : m_->pdata.items) for (auto& r : it->sub) if (it->kind == PanelItem::Numbers && ui::InRect(r, pt)) c = LoadCursorW(nullptr, IDC_IBEAM);
            }
            SetCursor(c ? c : LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        if (!m_->tracking) {
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0};
            TrackMouseEvent(&tme);
            m_->tracking = true;
        }
        Mouse(msg, dip(l), w);
        return 0;
    case WM_MOUSELEAVE:
        m_->tracking = false;
        if (GetCapture() != h) Mouse(msg, {-1e6f, -1e6f}, 0);
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        SetFocus(h);
        Mouse(msg, dip(l), w);
        return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        Mouse(msg, dip(l), w);
        return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)l != h) { m_->ReleaseStatus(); OnViewInterrupted(); }
        if ((HWND)l != h && m_->capture != Impl::Region::None) {
            // Lost capture mid-drag (Alt+Tab ...): finish the gesture where the mouse is.
            Impl::Region r = m_->capture;
            if (r == Impl::Region::Canvas) {
                D2D1_POINT_2F cp = CanvasPoint(m_->mouse);
                if (!CancelCanvasGesture()) CanvasMouse(WM_LBUTTONUP, cp, 0);
            }
            m_->capture = Impl::Region::None;
            if (m_->panelCapture) { m_->panelCapture->slider.dragging = false; m_->panelCapture->pickDrag = 0; m_->panelCapture = nullptr; }
            Invalidate();
        }
        return 0;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &p);
        Mouse(msg, {p.x / scale_, p.y / scale_}, w);
        return 0;
    }
    case WM_KEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        keys::g_repeat = (l & (1 << 30)) != 0;
        if (Key((UINT)w, ctrl, shift)) return 0;
        break;
    }
    case WM_SYSKEYDOWN:   // Alt + key goes on only when an editor shortcut uses it; the rest stays with Windows (Alt+F4, Alt+Space)
        if (w != VK_MENU && GetKeyState(VK_MENU) < 0) {
            const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
            bool bound = false;
            for (auto& a : keys::Actions()) if (!wcscmp(a.area, L"Editor") && keys::Is(a.id, (UINT)w, ctrl, shift)) { bound = true; break; }
            if (!bound) break;
            keys::g_repeat = (l & (1 << 30)) != 0;
            if (Key((UINT)w, ctrl, shift)) return 0;
        }
        break;
    case WM_SYSKEYUP:
    case WM_KEYUP:
        if (OnKeyUp((UINT)w)) { Invalidate(); return 0; }
        break;
    case WM_IME_STARTCOMPOSITION: m_->composing = true; break;
    case WM_IME_ENDCOMPOSITION: m_->composing = false; break;
    case WM_CHAR: {
        wchar_t ch = (wchar_t)w;
        if (job_ && m_->jobFlags != JobFlags::Quiet) return 0;
        if (m_->renaming) { RenameChar(ch); return 0; }
        if (!m_->focusLabel.empty() && !m_->inspectorHidden) {
            const bool digit = (ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L',' || ch == L'-';
            bool changed = false;
            if (digit || !m_->field.number) m_->field.Char(ch, &changed);   // another key must not delete the selection
            m_->field.cut = false;
            Invalidate();
            return 0;
        }
        if (m_->keyAt && !CanvasEditing()) return 0;   // the key belonged to a button
        if (m_->openFailed.empty() && (ch >= 32 || ch == L'\r' || ch == L'\t')) { try { if (OnChar(ch)) Invalidate(); } catch (...) {} }
        return 0;
    }
    case WM_TIMER:
        if (w == kTimerInspector) {
            KillTimer(h, kTimerInspector);
            if (!m_->closing) OnInspectorIdle();
            return 0;
        }
        if (w == kTimerRecovery) {
            KillTimer(h, kTimerRecovery);
            if (!m_->closing) OnRecoveryTimer();
            return 0;
        }
        if (w == kTimerDrain && m_->closing) {
            KillTimer(h, kTimerDrain);
            PostMessageW(h, WM_APP_DESTROY, 0, 0);
            return 0;
        }
        if (w == kTimerAnim) {
            InvalidateRect(h, nullptr, FALSE);
            ui::KillFrameTimer(h, kTimerAnim);
            m_->timerOn = false;   // Draw re-arms it while something still animates
            return 0;
        }
        if (w == kTimerShow) { KillTimer(h, kTimerShow); ShowNow(); return 0; }
        if (w == kTimerNote) { KillTimer(h, kTimerNote); m_->note.clear(); Invalidate(); return 0; }
        if (w == kTimerJob) { KillTimer(h, kTimerJob); Kick(); Invalidate(); return 0; }
        break;
    case WM_APP_RUN:
        if (l) {
            auto* fn = reinterpret_cast<std::function<void()>*>(l);
            try { (*fn)(); } catch (...) {}
            delete fn;
        }
        Invalidate();
        return 0;
    case WM_APP_JOBDONE:
        FinishJob();
        return 0;
    case WM_APP_DESTROY:
        if (!ReadyToDestroy() && SetTimer(h, kTimerDrain, 15, nullptr)) {
            if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
            return 0;
        }
        DestroyWindow(h);   // WM_NCDESTROY deletes this
        return 0;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)w;
        POINT pt{};
        DragQueryPoint(drop, &pt);
        auto files = filedrag::ReadPaths(drop);
        DragFinish(drop);
        if (!(job_ && m_->jobFlags != JobFlags::Quiet) && !files.empty()) {
            try { OnDropFiles(files, CanvasPoint({pt.x / scale_, pt.y / scale_})); } catch (...) {}
            Invalidate();
        }
        return 0;
    }
    case WM_KILLFOCUS:
        m_->composing = false;
        m_->ReleaseStatus();
        OnViewInterrupted();
        if (m_->renaming && !g_testMode) CommitRename(true);   // focus loss accepts (tests never own the focus)
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) { m_->ReleaseStatus(); OnViewInterrupted(); }
        if (LOWORD(w) != WA_INACTIVE) {   // Settings may have changed the theme meanwhile
            Theme was = theme_;
            LoadTheme();
            if (was.dark != theme_.dark || was.backdrop != theme_.backdrop || memcmp(&was.accent, &theme_.accent, sizeof was.accent)) Invalidate();
        }
        break;
    case WM_THEMECHANGED:
        ApplyCaption();
        break;
    case WM_CLOSE:
        RequestClose();
        return 0;
    case WM_QUERYENDSESSION: return HoldsWindows() ? FALSE : TRUE;
    case WM_ENDSESSION:
        if (!w) ShutdownBlockReasonDestroy(h);   // the user stayed
        return 0;
    case WM_NCDESTROY: {
        LRESULT r = DefWindowProcW(h, msg, w, l);
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        if (m_->jobThread.joinable()) { if (job_) job_->Cancel(); m_->jobThread.join(); }
        job_.reset();
        try { OnClose(); } catch (...) {}
        // Producers have stopped. Release callbacks that were posted just before destruction.
        MSG pending{};
        while (PeekMessageW(&pending, h, WM_APP_RUN, WM_APP_RUN, PM_REMOVE)) {
            if (pending.message == WM_QUIT) { PostQuitMessage((int)pending.wParam); break; }
            delete reinterpret_cast<std::function<void()>*>(pending.lParam);
        }
        hwnd_ = nullptr;
        ReleaseDevice();
        Log(L"edit: closed %s, private %.1f MB", FileName().c_str(), PrivateMB());
        TLog(Format(L"window closed, private %.1f MB", PrivateMB()));
        delete this;
        return r;
    }
    }
    return DefWindowProcW(h, msg, w, l);
}

// ================================================================================ PNG snapshot
namespace {
bool WritePngBgra(IWICImagingFactory* wic, const std::wstring& path, UINT w, UINT h, const BYTE* bits, UINT stride) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(wic->CreateStream(&st)) || FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache))) return false;
    if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) return false;
    fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    fr->SetPixelFormat(&pf);
    // WriteSource converts 32bpp BGR rows into whatever the encoder settled on.
    ComPtr<IWICBitmap> src;
    if (FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, stride, stride * h, const_cast<BYTE*>(bits), &src))) return false;
    WICRect all{0, 0, (INT)w, (INT)h};
    if (FAILED(fr->WriteSource(src.Get(), &all))) return false;
    return SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}
} // namespace

bool EditorWindow::SavePng(const std::wstring& path) {
    if (!hwnd_ || !EnsureDevice()) return false;
    Layout();
    RECT wr; GetWindowRect(hwnd_, &wr);
    int W = wr.right - wr.left, H = wr.bottom - wr.top;
    RECT rc; GetClientRect(hwnd_, &rc);
    POINT org{0, 0}; ClientToScreen(hwnd_, &org);
    int cx0 = org.x - wr.left, cy0 = org.y - wr.top;
    if (W <= 0 || H <= 0 || rc.right <= 0 || rc.bottom <= 0) return false;
    // Caption + frame from PrintWindow; the client is rendered offscreen with the same code (a flip-model
    // swap chain doesn't come back from PrintWindow reliably).
    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mdc, bmp);
    PrintWindow(hwnd_, mdc, 2 /*PW_RENDERFULLCONTENT*/);
    GdiFlush();
    bool ok = false;
    ComPtr<ID2D1Bitmap1> target, cpu;
    auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
    if (bits && SUCCEEDED(dc_->CreateBitmap({(UINT32)rc.right, (UINT32)rc.bottom}, nullptr, 0,
                                            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, (float)dpi_, (float)dpi_), &target)) &&
        SUCCEEDED(dc_->CreateBitmap({(UINT32)rc.right, (UINT32)rc.bottom}, nullptr, 0,
                                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf,
                                                            (float)dpi_, (float)dpi_), &cpu)) &&
        Draw(target.Get(), false)) {
        D2D1_POINT_2U o{0, 0};
        D2D1_RECT_U src{0, 0, (UINT32)rc.right, (UINT32)rc.bottom};
        D2D1_MAPPED_RECT mr{};
        if (SUCCEEDED(cpu->CopyFromBitmap(&o, target.Get(), &src)) && SUCCEEDED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mr))) {
            for (int y = 0; y < rc.bottom && cy0 + y < H; ++y) {
                if (cy0 + y < 0) continue;
                int n = std::min<int>(rc.right, W - cx0);
                if (n > 0 && cx0 >= 0) memcpy((BYTE*)bits + size_t(cy0 + y) * W * 4 + size_t(cx0) * 4, mr.bits + size_t(y) * mr.pitch, size_t(n) * 4);
            }
            cpu->Unmap();
            ok = true;
        }
    }
    if (ok) {
        // Crop to the visible frame (DWM's extended bounds), dropping the invisible resize borders.
        RECT fr = wr;
        DwmGetWindowAttribute(hwnd_, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof fr);
        int x0 = std::clamp<int>(fr.left - wr.left, 0, W - 1), y0 = std::clamp<int>(fr.top - wr.top, 0, H - 1);
        int x1 = std::clamp<int>(fr.right - wr.left, x0 + 1, W), y1 = std::clamp<int>(fr.bottom - wr.top, y0 + 1, H);
        ok = WritePngBgra(wic_.Get(), path, x1 - x0, y1 - y0, (BYTE*)bits + size_t(y0) * W * 4 + size_t(x0) * 4, W * 4);
    }
    SelectObject(mdc, old);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    Invalidate();
    return ok;
}

// ================================================================================ test driver
class TestDriver {
public:
    std::wstring file, outDir;
    std::vector<std::wstring> steps;
    size_t idx = 0;
    double nextAt = 0, t0 = 0, deadline = 0;
    bool opened = false, waitingJob = false, waitingReady = true, quitting = false;
    double waitJobUntil = 0;
    HANDLE log = INVALID_HANDLE_VALUE;
    UINT_PTR timer = 0;
    int fails = 0;

    void Write(const std::wstring& s) {
        std::wstring line = Format(L"[%8.1f] ", NowMs() - t0) + s;
        Out(L"%s", line.c_str());
        if (log != INVALID_HANDLE_VALUE) {
            std::string u = WideToUtf8(line) + "\r\n";
            DWORD n; WriteFile(log, u.data(), (DWORD)u.size(), &n, nullptr);
        }
    }
    std::wstring Abs(const std::wstring& p) const {
        if (p.size() > 1 && (p[1] == L':' || (p[0] == L'\\' && p[1] == L'\\'))) return p;
        return outDir + L"\\" + p;
    }
    EditorWindow* Win() const { return g_windows.empty() ? nullptr : g_windows.back(); }

    static UINT KeyCode(const std::wstring& n) {
        std::wstring s = ToLower(n);
        struct { const wchar_t* n; UINT vk; } t[] = {
            {L"enter", VK_RETURN}, {L"return", VK_RETURN}, {L"esc", VK_ESCAPE}, {L"escape", VK_ESCAPE}, {L"space", VK_SPACE},
            {L"tab", VK_TAB}, {L"delete", VK_DELETE}, {L"del", VK_DELETE}, {L"backspace", VK_BACK}, {L"left", VK_LEFT},
            {L"right", VK_RIGHT}, {L"up", VK_UP}, {L"down", VK_DOWN}, {L"home", VK_HOME}, {L"end", VK_END},
            {L"plus", VK_OEM_PLUS}, {L"minus", VK_OEM_MINUS}, {L"pgup", VK_PRIOR}, {L"pgdn", VK_NEXT}};
        for (auto& e : t) if (s == e.n) return e.vk;
        if (s.size() == 1) { wchar_t c = (wchar_t)towupper(s[0]); if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) return c; }
        if (s.size() >= 2 && s[0] == L'f' && iswdigit(s[1])) return VK_F1 + _wtoi(s.c_str() + 1) - 1;
        return (UINT)_wtoi(s.c_str());
    }
    static std::vector<float> Nums(const std::wstring& s) {
        std::vector<float> v;
        const wchar_t* p = s.c_str();
        while (*p) {
            wchar_t* e = nullptr;
            float f = wcstof(p, &e);
            if (e == p) { ++p; continue; }
            v.push_back(f);
            p = e;
        }
        return v;
    }
    D2D1_POINT_2F At(EditorWindow* w, float u, float v) {
        D2D1_RECT_F a = w->TestArea();
        return {w->m_->canvas.left + (a.left + (a.right - a.left) * u) / w->ControlScale(), w->m_->canvas.top + (a.top + (a.bottom - a.top) * v) / w->ControlScale()};
    }
    void Pump(EditorWindow* w) { if (w && w->hwnd_) { UpdateWindow(w->hwnd_); w->Paint(); } }

    // Returns ms to wait before the next step.
    int Run(const std::wstring& step) {
        size_t c = step.find(L':');
        std::wstring cmd = ToLower(c == std::wstring::npos ? step : step.substr(0, c));
        std::wstring arg = c == std::wstring::npos ? L"" : step.substr(c + 1);
        EditorWindow* w = Win();
        double ts = NowMs();
        auto need = [&]() { if (!w) Write(L"  (no editor window)"); return w != nullptr; };
        if (cmd == L"wait") return _wtoi(arg.c_str());
        if (cmd == L"log") { Write(L"log: " + arg); return 0; }
        if (cmd == L"mem") { Write(Format(L"mem %s: private %.1f MB", arg.c_str(), PrivateMB())); return 0; }
        if (cmd == L"answer") { g_answers.clear(); g_answers.push_back(arg); return 0; }   // for the next dialog only
        if (cmd == L"opt") { g_pendingOption = _wtoi(arg.c_str()); return 0; }
        if (cmd == L"theme") {
            g_themeOverride = ToLower(arg);
            for (auto* e : g_windows) { e->LoadTheme(); e->RebuildPanel(); e->Invalidate(); }
            return 60;
        }
        if (cmd == L"style") {   // style:solid|mica|glass - switches the window style live (swap chain kind changes)
            SetEnvironmentVariableW(L"PLUTO_LOOK_STYLE", arg.c_str());
            for (auto* e : g_windows) { e->LoadTheme(); e->Invalidate(); }
            Pump(w);
            Write(L"style " + arg + (w ? Format(L": backdrop %d, composed %d", w->theme_.backdrop, w->m_->composed ? 1 : 0) : L""));
            return 60;
        }
        if (cmd == L"quit") { quitting = true; return 0; }
        if (cmd == L"dropdown") {   // dropdown:<panel label>|<png>  - draws that drop-down's open list into a PNG
            size_t bar = arg.find(L'|');
            std::wstring lab = arg.substr(0, bar), png = bar == std::wstring::npos ? L"" : Abs(arg.substr(bar + 1));
            if (!w) return 0;
            for (auto& ip : w->m_->pdata.items) {
                PanelItem& it = *ip;
                if (it.kind != PanelItem::Dropdown || Simplify(it.label) != Simplify(lab)) continue;
                Menu menu;
                for (size_t k = 0; k < it.options.size(); ++k) menu.Radio(UINT(k + 1), it.options[k], (int)k == it.sel);
                SetMenuTestSnapshot(png);
                RECT r{0, 0, 300, 32};
                menu.ShowDropDown(w->hwnd_, r);
                Write(L"dropdown snap: " + png);
                return 0;
            }
            Write(L"  FAIL: no dropdown " + lab); ++fails;
            return 0;
        }
        if (cmd == L"dialog") {   // dialog:<png>|<scale>|<variant 1..3>  - renders the shared dialog to a PNG (no window)
            std::vector<std::wstring> a;
            for (size_t s0 = 0, e; s0 <= arg.size(); s0 = e + 1) { e = arg.find(L'|', s0); if (e == std::wstring::npos) e = arg.size(); a.push_back(arg.substr(s0, e - s0)); }
            ui::DialogOptions d;
            d.snapPath = Abs(a[0]);
            d.snapScale = a.size() > 1 ? (float)_wtof(a[1].c_str()) : 1.f;
            int v = a.size() > 2 ? _wtoi(a[2].c_str()) : 1;
            d.dark = g_themeOverride == L"light" ? 0 : 1;
            d.title = L"Save changes?";
            if (v == 1) d.fileName = L"photo.jpg";
            d.body = L"Your edits will be lost if you don't save them.";
            d.buttons = {L"&Save", L"Do&n't save", L"Cancel"};
            d.cancel = 2;
            if (v == 2) { d.title = L"Replace the original?"; d.fileName = L"photo.jpg"; d.body = L"Your edits will overwrite this file. This can't be undone."; d.buttons = {L"&Replace", L"Save a &copy…", L"Cancel"}; d.check = L"Don't ask again"; d.icon = ui::DialogIcon::Warning; }
            if (v == 3) { d.title = L"Pluto couldn't be uninstalled"; d.body = L"Access is denied."; d.buttons = {L"OK"}; d.cancel = 0; d.icon = ui::DialogIcon::Error; }
            ui::ShowDialog(d);
            Write(L"dialog snap: " + d.snapPath);
            return 0;
        }
        if (cmd == L"open") { OpenFile(Abs(arg)); waitingReady = true; return 0; }
        if (!need()) return 0;
        if (cmd == L"tool") {
            for (auto& t : w->m_->toolList)
                if (Simplify(t.label).find(Simplify(arg)) == 0) { w->SetTool(t.id); return 40; }
            Write(L"  FAIL: no tool " + arg); ++fails;
            return 0;
        }
        if (cmd == L"keydown" || cmd == L"keyup") {
            if (cmd == L"keydown") w->Key(KeyCode(arg), false, false);
            else w->OnKeyUp(KeyCode(arg));
            Pump(w);
            return 40;
        }
        if (cmd == L"panelend") {
            Pump(w);
            auto& m = *w->m_;
            D2D1_POINT_2F at{m.panel.left + 20, m.panel.top + 20};
            w->Mouse(WM_MOUSEWHEEL, at, MAKEWPARAM(0, (short)-30000));
            Pump(w);
            if (!m.hasPanel || m.panelContentH - m.panelScroll > m.panel.bottom - m.panel.top + 1) {
                Write(L"FAIL: cannot scroll to last control"); ++fails;
            }
            return 40;
        }
        if (cmd == L"header" || cmd == L"statusdown" || cmd == L"statusclick" || cmd == L"rail") {
            Pump(w);
            const auto& m = *w->m_;
            D2D1_RECT_F r{};
            if (cmd == L"header") {
                if (arg == L"name") r = m.renameB.rect;
                if (arg == L"more") r = m.commandsB.rect;
            } else if (cmd == L"rail") {
                if (arg == L"More") r = m.moreTools.rect;
                for (size_t i = 0; i < m.toolList.size(); ++i)
                    if (m.toolList[i].label == arg) r = m.toolB[i].rect;
            } else {
                for (size_t i = 0; i < m.statusList.size(); ++i)
                    if (m.statusList[i].text == arg || m.statusList[i].tip.starts_with(arg)) r = m.statusB[i].rect;
            }
            if (r.bottom <= r.top) { Write(L"FAIL: no visible button " + arg); ++fails; return 0; }
            D2D1_POINT_2F pt{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
            w->Mouse(WM_MOUSEMOVE, pt, 0);
            w->Mouse(WM_LBUTTONDOWN, pt, MK_LBUTTON);
            if (cmd != L"statusdown") w->Mouse(WM_LBUTTONUP, pt, 0);
            Pump(w);
            return 40;
        }
        if (cmd == L"statusrelease") { w->Mouse(WM_LBUTTONUP, {-20, -20}, 0); return 40; }
        if (cmd == L"viewblur") { w->WndProc(WM_KILLFOCUS, 0, 0); return 40; }
        if (cmd == L"viewcapturelost") {
            if (GetCapture() == w->hwnd_) ReleaseCapture();
            w->WndProc(WM_CAPTURECHANGED, 0, 0);
            return 40;
        }
        if (cmd == L"key" || cmd == L"ckey" || cmd == L"skey" || cmd == L"cskey") {
            UINT vk = KeyCode(arg);
            bool ctrl = cmd == L"ckey" || cmd == L"cskey", shift = cmd == L"skey" || cmd == L"cskey";
            w->Key(vk, ctrl, shift);
            w->OnKeyUp(vk);
            Pump(w);
            return 40;
        }
        if (cmd == L"akey") {   // Alt + key the way Windows sends it
            BYTE was[256]{}, now[256]{};
            GetKeyboardState(was);
            memcpy(now, was, sizeof now);
            now[VK_MENU] = 0x80;
            now[VK_CONTROL] = now[VK_SHIFT] = 0;
            SetKeyboardState(now);
            w->WndProc(WM_SYSKEYDOWN, KeyCode(arg), 1 << 29);
            SetKeyboardState(was);
            Pump(w);
            return 40;
        }
        if (cmd == L"type") {
            for (wchar_t ch : arg) {
                UINT vk = (UINT)VkKeyScanW(ch) & 0xFF;
                if (!w->Key(vk, false, iswupper(ch) != 0)) {}
                w->WndProc(WM_CHAR, ch, 0);
            }
            Pump(w);
            return 40;
        }
        // right-click menus. menu:<item> picks that item of the NEXT menu, menusnap:<png> draws it instead; every menu's
        // items are logged ("menu: ..."), and an unarmed menu is dismissed (tests never leave a real menu on the screen).
        if (cmd == L"menu") { SetMenuTestChoice(arg); return 0; }
        if (cmd == L"menusnap") { SetMenuTestSnapshot(Abs(arg)); return 0; }
        if (cmd == L"rclick") {
            auto n = Nums(arg);
            if (n.size() < 2) { Write(L"  FAIL: bad coordinates"); ++fails; return 0; }
            D2D1_POINT_2F p = At(w, n[0], n[1]);
            w->Mouse(WM_MOUSEMOVE, p, 0);
            w->Mouse(WM_RBUTTONDOWN, p, MK_RBUTTON);
            w->Mouse(WM_RBUTTONUP, p, 0);
            Write(L"  menu: " + LastMenuItemsForTest());
            Pump(w);
            return 60;
        }
        if (cmd == L"dropfile" && !arg.empty()) {
            // Deliver an isolated shell drop through the production WM_DROPFILES route.
            // No mouse injection, global hook or OLE drag loop in the test driver.
            HGLOBAL mem = GlobalAlloc(GHND, sizeof(DROPFILES) + (arg.size()+2)*sizeof(wchar_t));
            auto* drop = mem ? static_cast<DROPFILES*>(GlobalLock(mem)) : nullptr;
            if (!drop) {
                if (mem) GlobalFree(mem);
                Write(L"FAIL: could not prepare file drop"); ++fails; return 0;
            }
            auto point = At(w, .5f, .5f);
            drop->pFiles = sizeof(DROPFILES);
            drop->fWide = TRUE;
            drop->pt = {LONG(point.x*w->scale_), LONG(point.y*w->scale_)};
            memcpy(drop+1, arg.data(), arg.size()*sizeof(wchar_t));
            GlobalUnlock(mem);
            w->WndProc(WM_DROPFILES, reinterpret_cast<WPARAM>(mem), 0); // DragFinish frees mem
            Pump(w);
            return 40;
        }
        if (cmd == L"move" || cmd == L"click" || cmd == L"sclick" || cmd == L"cclick" || cmd == L"dblclick" || cmd == L"wheel") {
            auto n = Nums(arg);
            if (n.size() < 2) { Write(L"  FAIL: bad coordinates"); ++fails; return 0; }
            D2D1_POINT_2F p = At(w, n[0], n[1]);
            WPARAM mk = cmd == L"sclick" ? MK_SHIFT : cmd == L"cclick" ? MK_CONTROL : 0;
            w->Mouse(WM_MOUSEMOVE, p, mk);
            if (cmd == L"wheel") w->Mouse(WM_MOUSEWHEEL, p, MAKEWPARAM(0, (short)(n.size() > 2 ? n[2] : 120)));
            if (cmd == L"click" || cmd == L"sclick" || cmd == L"cclick" || cmd == L"dblclick") {
                w->Mouse(WM_LBUTTONDOWN, p, MK_LBUTTON | mk);
                w->Mouse(WM_LBUTTONUP, p, mk);
                if (cmd == L"dblclick") { w->Mouse(WM_LBUTTONDBLCLK, p, MK_LBUTTON); w->Mouse(WM_LBUTTONUP, p, 0); }
            }
            Pump(w);
            return 40;
        }
        if (cmd == L"drag" || cmd == L"sdrag" || cmd == L"mdrag" || cmd == L"rdrag" || cmd == L"canceldrag") {
            auto n = Nums(arg);
            if (n.size() < 4) { Write(L"  FAIL: bad coordinates"); ++fails; return 0; }
            D2D1_POINT_2F a = At(w, n[0], n[1]), b = At(w, n[2], n[3]);
            bool mid = cmd == L"mdrag", right = cmd == L"rdrag";
            WPARAM mk = (cmd == L"sdrag" ? MK_SHIFT : 0) | (mid ? MK_MBUTTON : right ? MK_RBUTTON : MK_LBUTTON);
            UINT dn = mid ? WM_MBUTTONDOWN : right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN, upm = mid ? WM_MBUTTONUP : right ? WM_RBUTTONUP : WM_LBUTTONUP;
            w->Mouse(WM_MOUSEMOVE, a, 0);
            w->Mouse(dn, a, mk);
            const int N = 16;
            for (int i = 1; i <= N; ++i) {
                float t = float(i) / N;
                // A slight curve so pen strokes aren't perfectly straight.
                D2D1_POINT_2F p{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t + std::sin(t * 3.14159f) * (n.size() > 4 ? n[4] : 0.f)};
                w->Mouse(WM_MOUSEMOVE, p, mk);
                if (i % 4 == 0) Pump(w);
            }
            if (cmd == L"canceldrag") w->Key(VK_ESCAPE, false, false);
            w->Mouse(upm, b, mk & MK_SHIFT);
            Pump(w);
            return 50;
        }
        if (cmd == L"clickfield") {
            // Exercise the actual click-away commit, unlike focus: which assigns focus directly.
            // Copy the coordinates first. Mouse can replace the whole panel on button-down.
            Pump(w);
            const auto want = Simplify(arg);
            D2D1_POINT_2F pt{};
            bool found = false;
            for (auto& it : w->m_->pdata.items) {
                for (size_t i = 0; i < it->nums.size() && i < it->sub.size(); ++i) {
                    if (Simplify(it->nums[i].label) != want) continue;
                    const auto& r = it->sub[i];
                    pt = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
                    found = true;
                    break;
                }
                if (found) break;
            }
            if (!found || !w->m_->hasPanel || !ui::InRect(w->m_->panel, pt)) {
                Write(L"  FAIL: no visible field " + arg); ++fails;
                return 0;
            }
            w->Mouse(WM_MOUSEMOVE, pt, 0);
            w->Mouse(WM_LBUTTONDOWN, pt, MK_LBUTTON);
            w->Mouse(WM_LBUTTONUP, pt, 0);
            if (Simplify(w->m_->focusLabel) != want) { Write(L"  FAIL: click missed " + arg); ++fails; }
            Pump(w);
            return 40;
        }
        if (cmd == L"focus") {   // focus:<label> - puts the keyboard into a field of the panel, as a click does
            for (auto& up : w->m_->pdata.items)
                for (auto& nm : up->nums)
                    if (Simplify(nm.label) == Simplify(arg)) {
                        w->m_->FocusField(nm);
                        Pump(w);
                        return 40;
                    }
            Write(L"  FAIL: no field " + arg); ++fails;
            return 0;
        }
        if (cmd == L"set" || cmd == L"press" || cmd == L"presscancel") {
            std::wstring label = arg, value;
            size_t eq = arg.find(L'=');
            if (cmd == L"set" && eq != std::wstring::npos) { label = arg.substr(0, eq); value = arg.substr(eq + 1); }
            std::wstring want = Simplify(label);
            for (auto& up : w->m_->pdata.items) {
                PanelItem& it = *up;
                if (cmd == L"press" || cmd == L"presscancel") {
                    for (size_t k = 0; k < it.buttons.size(); ++k)
                        if (Simplify(it.buttons[k].text) == want || Simplify(it.buttons[k].tip) == want) {
                            if (it.buttons[k].onClick) { auto f = it.buttons[k].onClick; f(); }
                            // Deliver Esc before pumping job completion. Even a very fast
                            // worker must discard its result if cancelled before delivery.
                            if (cmd == L"presscancel") {
                                if (w->job_ && w->job_->CanCancel()) w->Key(VK_ESCAPE, false, false);
                                else { Write(L"FAIL: no cancellable job for " + label); ++fails; }
                            }
                            Pump(w);
                            return 40;
                        }
                    for (size_t k = 0; k < it.segs.size(); ++k)
                        if (Simplify(it.segs[k].text) == want || Simplify(it.segs[k].tip) == want) {
                            it.sel = (int)k;
                            if (it.onSelect) { auto f = it.onSelect; f((int)k); }
                            Pump(w);
                            return 40;
                        }
                    continue;
                }
                for (auto& nm : it.nums)
                    if (Simplify(nm.label) == want) {
                        if (nm.isText) { if (nm.onText) { auto f = nm.onText; f(value); } }
                        else if (nm.onCommit) { auto f = nm.onCommit; f(_wtof(value.c_str())); }
                        Pump(w);
                        return 40;
                    }
                if (Simplify(it.label) != want) continue;
                switch (it.kind) {
                case PanelItem::Slider: {
                    float v = std::clamp((float)_wtof(value.c_str()), it.vmin, it.vmax);
                    it.value = v;
                    if (it.onSlide) { auto f = it.onSlide; f(v, false); f(v, true); }
                    break;
                }
                case PanelItem::Toggle: {
                    bool on = Simplify(value) == L"on" || value == L"1" || Simplify(value) == L"true";
                    if (it.onToggle) { auto f = it.onToggle; f(on); }
                    break;
                }
                case PanelItem::Dropdown: case PanelItem::Segmented: {
                    int pick = -1;
                    for (size_t k = 0; k < it.options.size(); ++k)
                        if (Simplify(it.options[k]) == Simplify(value) || Simplify(SplitOption(it.options[k]).name) == Simplify(value)) pick = (int)k;
                    for (size_t k = 0; k < it.segs.size(); ++k)
                        if (Simplify(it.segs[k].text) == Simplify(value) || Simplify(it.segs[k].tip) == Simplify(value)) pick = (int)k;
                    if (pick < 0) { Write(L"  FAIL: no option " + value); ++fails; return 0; }
                    if (it.onSelect) { auto f = it.onSelect; f(pick); }
                    break;
                }
                case PanelItem::Swatches: {
                    uint32_t rgb = wcstoul(value.c_str() + (value.size() && value[0] == L'#' ? 1 : 0), nullptr, 16);
                    if (it.onColor) { auto f = it.onColor; f(Rgb(rgb), true); }
                    break;
                }
                default: Write(L"  FAIL: not settable: " + label); ++fails; return 0;
                }
                Pump(w);
                return 40;
            }
            Write(L"  FAIL: no panel item " + label); ++fails;
            return 0;
        }
        if (cmd == L"undo" || cmd == L"redo") {
            bool handled = w->Key(KeyCode(L"z"), true, cmd == L"redo", true);
            if (!handled) Write(L"History shortcut unbound or not handled");
            Pump(w); return 40;
        }
        if (cmd == L"save") { w->Save(); return 20; }
        if (cmd == L"nextsaveas") { g_pendingSaveAs = Abs(arg); return 0; }
        if (cmd == L"testsize") {
            auto n = Nums(arg);
            if (n.size() != 2 || n[0] < 720 || n[1] < 480) { Write(L"FAIL: invalid test size"); ++fails; return 0; }
            SetWindowPos(w->hwnd_, nullptr, 0, 0, int(n[0] * w->Scale()), int(n[1] * w->Scale()),
                         SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOZORDER);
            Pump(w);
            return 60;
        }
        if (cmd == L"saveas" || cmd == L"saveasclose") {
            g_pendingSaveAs = Abs(arg);
            w->SaveAs();
            if (cmd == L"saveasclose") w->RequestClose();
            return 20;
        }
        if (cmd == L"cancel") { if (w->job_) { w->job_->Cancel(); Write(L"cancel requested"); } return 0; }
        if (cmd == L"waitjob") { waitingJob = true; waitJobUntil = NowMs() + (arg.empty() ? 60000 : _wtoi(arg.c_str())); return 0; }
        if (cmd == L"screen") {   // screen:<png> - the window as the screen shows it (DWM backdrop included; tests only)
            if (!need()) return 0;
            Pump(w);
            HWND hw = w->hwnd_;
            SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SetForegroundWindow(hw);
            for (int i = 0; i < 6; ++i) { Sleep(80); DwmFlush(); }   // no message pump here: the driver's own timer would re-enter
            RECT r{};
            DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r);
            int W = r.right - r.left, H = r.bottom - r.top;
            bool ok = false;
            if (W > 0 && H > 0) {
                HDC s = GetDC(nullptr), md = CreateCompatibleDC(s);
                BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
                bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HBITMAP b = CreateDIBSection(s, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(md, b);
                BitBlt(md, 0, 0, W, H, s, r.left, r.top, SRCCOPY | CAPTUREBLT);
                GdiFlush();
                ok = bits && WritePngBgra(w->wic_.Get(), Abs(arg), W, H, (BYTE*)bits, W * 4);
                SelectObject(md, old); DeleteObject(b); DeleteDC(md); ReleaseDC(nullptr, s);
            }
            SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            Write(Format(L"screen %s: %s", ok ? L"ok" : L"FAILED", Abs(arg).c_str()));
            return 30;
        }
        if (cmd == L"snap") {
            Pump(w);
            std::wstring p = Abs(arg);
            bool ok = w->SavePng(p);
            Write(Format(L"snap %s: %s (%.1f ms)", ok ? L"ok" : L"FAILED", p.c_str(), NowMs() - ts));
            if (!ok) ++fails;
            return 30;
        }
        if (cmd == L"describe") {   // what a screen reader gets, checked
            std::vector<std::wstring> wrong;
            const auto lines = ui::DescriptionLines(w->hwnd_, wrong);
            if (arg == L"all") for (auto& line : lines) TLog(L"  item: " + line);
            for (auto& line : wrong) TLog(L"  FAIL description: " + line);
            fails += (int)wrong.size() + lines.empty();
            RECT client{}; GetClientRect(w->hwnd_, &client);
            TLog(Format(L"describe: %zu items, %zu wrong, client height %ld", lines.size(), wrong.size(), client.bottom));
            return 20;
        }
        if (cmd == L"walk") {   // Tab reaches every control, and looking at them changes nothing
            if (arg == L"tools") {   // every tool with its own properties
                std::vector<std::wstring> more;
                for (auto& t : w->m_->toolList) for (const std::wstring& s : {L"tool:" + t.label, std::wstring(L"waitjob"), std::wstring(L"describe"), std::wstring(L"walk")}) more.push_back(s);
                steps.insert(steps.begin() + idx, more.begin(), more.end());
                return 0;
            }
            const auto alive = w->m_->alive;
            const bool dirty = w->Dirty();
            auto now = [&] {
                std::vector<ui::Node> all;
                w->Describe(all);
                all.erase(std::remove_if(all.begin(), all.end(), [](const ui::Node& n) { return !Reachable(n) || n.id == kIdContent; }), all.end());
                return all;
            };
            auto all = now();
            std::set<int> seen;
            std::wstring wrong;
            if (!all.empty()) {
                w->KeyboardAt(all.front().id);
                for (size_t i = 0; i < all.size() + 8 && *alive; ++i) {
                    const int at = w->m_->keyAt;
                    if (at) {
                        if (!seen.insert(at).second) break;
                        int marked = 0;
                        for (auto& n : now()) if (n.focused) { marked = n.id; if (n.hidden) wrong += L" not in view: " + n.name + L";"; }
                        if (marked != at) wrong += Format(L" focus on %d instead of %d;", marked, at);
                        w->Key(VK_TAB, false, false);
                    } else for (auto& n : now()) if (n.id > kIdContent && !seen.count(n.id)) { w->KeyboardAt(n.id); break; }   // past the content
                    if (!w->m_->keyAt && !at) break;
                    Pump(w);
                }
                for (auto& n : now()) if (!seen.count(n.id)) wrong += L" never reached: " + n.name + L";";
                if (w->m_->keyAt) w->Key(VK_ESCAPE, false, false);
                if (w->m_->keyAt) wrong += L" Esc keeps the control;";
            }
            if (w->Dirty() != dirty) wrong += L" the walk changed the file;";
            fails += !wrong.empty();
            TLog(Format(L"walk: %zu of %zu controls", seen.size(), all.size()) + (wrong.empty() ? L"" : L" FAIL" + wrong));
            return 40;
        }
        if (cmd == L"control") {   // control=Name: that one has the keyboard; empty: the content
            std::vector<ui::Node> all;
            w->Describe(all);
            std::wstring now;
            for (auto& n : all) if (n.focused) now = n.id == kIdContent ? L"" : n.name;
            const bool ok = arg.empty() ? now.empty() : now == arg || (arg.ends_with(L"*") && now.starts_with(arg.substr(0, arg.size() - 1)));
            TLog(L"control: \"" + now + (ok ? L"\"" : L"\" FAIL, expected \"" + arg + L"\""));
            fails += !ok;
            return 20;
        }
        if (cmd == L"expect") {
            bool pass = true;
            if (arg == L"dirty=1") pass = w->Dirty();
            else if (arg == L"dirty=0") pass = !w->Dirty();
            else if (arg.starts_with(L"windows=")) pass = int(g_windows.size()) == _wtoi(arg.c_str() + 8);
            else if (arg.starts_with(L"inspector=")) pass = w->m_->hasPanel == (arg.substr(10) == L"1");
            else if (arg.starts_with(L"field=")) pass = w->m_->focusLabel + L"=" + w->m_->field.text == arg.substr(6);
            else if (arg.starts_with(L"signout=")) {   // 1: Windows may go on
                const bool goes = w->WndProc(WM_QUERYENDSESSION, 0, 0) != 0;
                DWORD n = 0;
                const bool reason = ShutdownBlockReasonQuery(w->hwnd_, nullptr, &n) && n > 1;
                pass = goes == (arg.substr(8) == L"1") && reason != goes;
                w->WndProc(WM_ENDSESSION, FALSE, 0);
            }
            else if (arg.starts_with(L"tool=")) {
                pass = false;
                for (const auto& t : w->m_->toolList)
                    if (t.id == w->tool_ && t.label == arg.substr(5)) pass = true;
            } else if (arg == L"overflow") {
                const auto& m = *w->m_;
                pass = m.moreTools.rect.bottom > 0 && m.moreTools.rect.bottom <= m.tools.bottom;
                size_t hidden = 0;
                for (size_t i = 0; i < m.toolB.size(); ++i) {
                    const auto& rect = m.toolB[i].rect;
                    if (!rect.bottom) { ++hidden; if (m.toolList[i].id == w->tool_) pass = false; }
                    else if (rect.bottom > m.moreTools.rect.top) pass = false;
                }
                pass = pass && hidden > 0;
            }
            else { std::wstring r = w->TestCommand(L"expect:" + arg); pass = r.rfind(L"PASS", 0) == 0; Write(L"  " + r); }
            Write(std::wstring(pass ? L"PASS " : L"FAIL ") + L"expect " + arg);
            if (!pass) ++fails;
            return 0;
        }
        // Exercise both orderings before the window can process JOBDONE.
        if (cmd == L"closejob") {
            w->RunJob(L"Exporting", [](Job& job, std::wstring&) { return !job.Cancelled(); }, {});
            w->RequestClose();
            return 80;
        }
        if (cmd == L"closeedit") {
            w->RequestClose();
            if (!w->job_ || w->m_->jobFlags != JobFlags::Quiet) { Write(L"FAIL: expected a quiet save"); ++fails; return 0; }
            Write(w->TestCommand(arg));
            return 80;
        }
        if (cmd == L"close") { w->RequestClose(); return 80; }
        if (cmd == L"open") { OpenFile(Abs(arg)); waitingReady = true; return 0; }
        if (cmd == L"x") { std::wstring r = w->TestCommand(arg); Write(L"  " + r); Pump(w); return 40; }
        // quick:<action>|... runs a headless quick action (edit_quick.h); a result starting with FAIL counts as a failure
        if (cmd == L"quick") { std::wstring r = QuickTestCommand(arg); Write(L"  " + r); if (r.rfind(L"FAIL", 0) == 0) ++fails; Pump(w); return 0; }
        Write(L"  FAIL: unknown step " + step); ++fails;
        return 0;
    }

    void Tick() {
        double now = NowMs();
        if (now > deadline) { Write(L"TIMEOUT"); ++fails; Finish(); return; }
        if (!opened) {
            // "delay:<ms>" as the first step: let the host settle first (memory baselines).
            if (idx == 0 && !steps.empty() && steps[0].rfind(L"delay:", 0) == 0) {
                double d = _wtof(steps[0].c_str() + 6);
                if (now - t0 < d) return;
                idx = 1;
                Write(Format(L"baseline after %.0f ms: private %.1f MB", d, PrivateMB()));
            }
            opened = true;
            if (!OpenFile(file)) { ++fails; Finish(); return; }
            nextAt = now;
            return;
        }
        EditorWindow* w = Win();
        if (waitingReady) {
            if (!w) { if (now - t0 > 15000 && g_windows.empty() && idx <= 1) { Write(L"FAIL: editor window never appeared"); ++fails; Finish(); } return; }
            if (!w->m_->contentReady) return;
            waitingReady = false;
            Write(Format(L"content ready %.1f ms after open, private %.1f MB", now - w->m_->openedAt, PrivateMB()));
            nextAt = now + 100;
        }
        Continue(now, w);
    }

    bool OpenFile(const std::wstring& path) {
        {
            // "a.mp4*b.mp4*c.mp4": the first one is opened, the others are EditorContext::more (merge / slideshow).
            std::vector<std::wstring> more;
            std::wstring file = path;
            for (size_t star; (star = file.rfind(L'*')) != std::wstring::npos; file.resize(star)) more.insert(more.begin(), file.substr(star + 1));
            FileInfo fi;
            fi.path = file;
            fi.name = NameOf(file);
            fi.ext = ExtOf(file);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) {
                fi.size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow; fi.attrs = a.dwFileAttributes; fi.modified = a.ftLastWriteTime;
                fi.isDir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (fi.isDir) fi.ext.clear();
            }
            const EditorDesc* d = FindEditor(fi);
            if (!more.empty())   // several files: only the video editor takes them (pictures become clips of a slideshow)
                for (auto& e : AllEditors()) if (!wcscmp(e.name, L"edit.video")) d = &e;
            Write(Format(L"open %s -> %s, private %.1f MB", file.c_str(), d ? d->name : L"(no editor)", PrivateMB()));
            if (!d) return false;
            EditorContext ctx;
            ctx.path = file;
            ctx.more = more;
            ctx.onSaved = [this](const std::wstring& p) { Write(L"onSaved: " + p); };
            double ts = NowMs();
            bool ok = d->open(ctx);
            Write(Format(L"open() returned %d in %.1f ms", ok ? 1 : 0, NowMs() - ts));
            return ok;
        }
    }

    void Continue(double now, EditorWindow* w) {
        if (waitingJob) {
            if (w && (w->job_ || !w->m_->jobQueue.empty() || w->m_->afterJobs) && now < waitJobUntil) return;
            waitingJob = false;
            Write(now >= waitJobUntil ? L"waitjob: TIMEOUT" : L"waitjob: done");
        }
        if (now < nextAt) return;
        if (w && w->m_->animFrame && now < nextAt + 1000) return;   // let view animations finish (stable coordinates)
        if (quitting || idx >= steps.size()) { Finish(); return; }
        std::wstring s = steps[idx++];
        Write(Format(L"step %zu: %s", idx, s.c_str()));
        int ms = Run(s);
        nextAt = NowMs() + ms;
    }

    void Finish() {
        if (timer) { KillTimer(nullptr, timer); timer = 0; }
        g_answers.push_back(L"dontsave");
        while (!g_windows.empty()) {
            EditorWindow* w = g_windows.back();
            size_t n = g_windows.size();
            if (w->job_) { w->job_->Cancel(); if (w->m_->jobThread.joinable()) w->m_->jobThread.join(); w->FinishJob(); }
            if (g_windows.size() == n && g_windows.back() == w) {
                w->undo_.MarkSaved();   // never prompt at the end of a test
                w->DoClose();
                if (w->job_) { if (w->m_->jobThread.joinable()) w->m_->jobThread.join(); w->FinishJob(); }
                if (w->hwnd_) DestroyWindow(w->hwnd_);   // synchronous: deletes w
            }
            if (g_windows.size() == n && g_windows.back() == w) { delete w; }
        }
        Write(Format(L"done: %d failure(s), private %.1f MB", fails, PrivateMB()));
        if (log != INVALID_HANDLE_VALUE) { CloseHandle(log); log = INVALID_HANDLE_VALUE; }
        g_testLog = nullptr;
        PostQuitMessage(fails ? 3 : 0);
    }
};

namespace { TestDriver* g_driver = nullptr; }

void StartTestFromEnvironment() {
    if (_wgetenv(L"PLUTO_TEST_OPEN_EDITOR")) g_testMode = true;
    const wchar_t* env = _wgetenv(L"PLUTO_EDIT_TEST");
    if (!env || !*env) return;
    g_testMode = true;
    FinishInterruptedSaves();
    SetMenuTestMode(true);   // a right-click in a script must never show a real menu (menu: / menusnap: steps pick or draw it)
    std::wstring v = env;
    size_t a = v.find(L'|'), b = v.rfind(L'|');
    if (a == std::wstring::npos || b == a) { Log(L"edit test: PLUTO_EDIT_TEST must be <file>|<script>|<out dir>"); return; }
    auto* d = new TestDriver();
    g_driver = d;
    d->file = v.substr(0, a);
    d->outDir = v.substr(b + 1);
    while (!d->outDir.empty() && (d->outDir.back() == L'\\' || d->outDir.back() == L'/')) d->outDir.pop_back();
    CreateDirectoryW(d->outDir.c_str(), nullptr);
    std::wstring script = v.substr(a + 1, b - a - 1);
    if (!script.empty() && script[0] == L'@') {
        HANDLE f = CreateFileW(script.c_str() + 1, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        std::string bytes;
        if (f != INVALID_HANDLE_VALUE) {
            char buf[65536]; DWORD n = 0;
            while (ReadFile(f, buf, sizeof buf, &n, nullptr) && n) bytes.append(buf, n);
            CloseHandle(f);
        }
        std::wstring text = Utf8ToWide(bytes.data(), bytes.size());
        size_t p = 0;
        while (p <= text.size()) {
            size_t e = text.find(L'\n', p);
            std::wstring line = text.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
            while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t')) line.pop_back();
            size_t s = line.find_first_not_of(L" \t\xFEFF");
            line = s == std::wstring::npos ? L"" : line.substr(s);
            if (!line.empty() && line[0] != L'#') d->steps.push_back(line);
            if (e == std::wstring::npos) break;
            p = e + 1;
        }
    } else {
        std::wstring cur;
        for (wchar_t c : script) { if (c == L';') { if (!cur.empty()) d->steps.push_back(cur); cur.clear(); } else cur += c; }
        if (!cur.empty()) d->steps.push_back(cur);
    }
    d->log = CreateFileW((d->outDir + L"\\edit-test.txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    d->t0 = NowMs();
    const wchar_t* to = _wgetenv(L"PLUTO_EDIT_TEST_TIMEOUT");
    d->deadline = d->t0 + (to ? _wtoi(to) : 120000);
    g_testLog = [d](const std::wstring& s) { d->Write(L"  " + s); };
    d->Write(L"edit test: " + d->file + Format(L" (%zu steps)", d->steps.size()));
    d->timer = SetTimer(nullptr, 0, 10, [](HWND, UINT, UINT_PTR, DWORD) { if (g_driver) g_driver->Tick(); });
}

} // namespace glimpse::edit
