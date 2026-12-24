// Pluto - "Pluto.exe --job <action> <files...>": the quick actions of Pluto's Explorer menu and of the preview's
// "Quick actions" submenu (core/quick_actions.h).
//
//   Ui actions (Preview, grid, Show info, Load full scene): kCopyOpen to the resident (OpenInResident), which starts in this
//   process when none runs (main.cpp). Edit actions: main.cpp turns this process into the editor process.
//   Everything else runs here, below normal priority, one file after the other on a worker thread (app_job_actions.cpp), with a
//   small progress window in the corner of the screen (Cancel). It turns into the notification when the work is done: "Show in
//   folder" / the result (key and tempo) / what went wrong in plain words. Results go next to the originals, never over them.
//
// Tests: --out <file> lists what was made; PLUTO_JOB_TEST=1 closes the window as soon as the work is done; PLUTO_JOB_SNAP=<png>
// draws the finished window into a PNG (also <png>-running.png once it shows progress).
#include "app/app.h"
#include "app/app_job.h"
#include "core/config.h"
#include "core/quick_actions.h"
#include "core/util.h"
#include "ui/dialog.h"
#include "ui/ui.h"
#include <dwmapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace glimpse::app {

// ================================================================================================ Ui actions
std::wstring ShowActionFor(const std::wstring& action) {
    if (action == L"info") return L"info";
    if (action == L"full_scene") return L"model.full_scene";
    return {};
}

std::vector<std::wstring> OpenItems(const std::wstring& action, const std::vector<std::wstring>& files) {
    if (action != L"grid" || files.size() != 1) return files;
    DWORD a = GetFileAttributesW(files[0].c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return files;
    // A folder (or its background): the grid of what is inside, folders first, names in Explorer's order.
    std::wstring dir = files[0];
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    std::wstring base = dir.back() == L'\\' ? dir : dir + L"\\";
    std::vector<std::pair<bool, std::wstring>> found;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
            found.push_back({(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, fd.cFileName});
        } while (found.size() < 5000 && FindNextFileW(f, &fd));
        FindClose(f);
    }
    std::sort(found.begin(), found.end(), [](const auto& x, const auto& y) {
        if (x.first != y.first) return x.first;
        return StrCmpLogicalW(x.second.c_str(), y.second.c_str()) < 0;
    });
    std::vector<std::wstring> out;
    for (auto& [isDir, name] : found) out.push_back(base + name);
    if (out.empty()) out.push_back(files[0]);   // an empty folder: its own preview says so
    return out;
}

bool OpenInResident(const std::wstring& action, const std::vector<std::wstring>& items) {
    std::wstring payload = action;
    for (auto& i : items) { payload += L'\0'; payload += i; }
    return SendToRunning(kCopyOpen, payload);
}

#ifndef GLIMPSE_WITH_EDIT
int RunJob(HINSTANCE, const std::wstring&, const std::vector<std::wstring>&, bool, const std::wstring&) {
    ui::DialogOptions d;
    d.title = L"This Pluto can't do that";
    d.body = L"It was built without the editors that quick actions use.";
    d.buttons = {L"OK"};
    d.cancel = 0;
    ui::ShowDialog(d);
    return 1;
}
#else
namespace {

constexpr UINT WM_JOB_DONE = WM_APP + 1;
constexpr UINT_PTR kTimerPoll = 1, kTimerClose = 2;
constexpr float kW = 380, kPad = ui::Tok::S4, kIcon = 20, kTextX = kPad + kIcon + ui::Tok::S3;
const wchar_t* kClass = L"PlutoJob";

std::wstring NameOf(const std::wstring& p) { size_t s = p.find_last_of(L"\\/"); return s == std::wstring::npos ? p : p.substr(s + 1); }
std::wstring Shorten(const std::wstring& s, size_t n = 52) {
    if (s.size() <= n) return s;
    size_t keep = (n - 1) / 2;
    return s.substr(0, keep) + L"…" + s.substr(s.size() - (n - 1 - keep));
}
bool Env(const wchar_t* name) { return GetEnvironmentVariableW(name, nullptr, 0) > 0; }
std::wstring EnvStr(const wchar_t* name) {
    wchar_t b[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(name, b, _countof(b));
    return n && n < _countof(b) ? std::wstring(b, n) : std::wstring();
}

// What the worker and the window share.
struct State {
    std::mutex mx;
    size_t index = 0, count = 0;
    std::wstring file;
    job::Handle* cur = nullptr;          // the running file's handle (valid under mx)
    bool cancel = false, cancelled = false, done = false;
    job::Result res;
    std::vector<std::pair<std::wstring, std::wstring>> errors;   // file name, what went wrong
    void Cancel() {
        std::lock_guard<std::mutex> l(mx);
        cancel = true;
        if (cur) cur->Cancel();
    }
};

float WrapHeight(IDWriteFactory* dw, const wchar_t* font, float size, DWRITE_FONT_WEIGHT w, const std::wstring& s, float width) {
    ComPtr<IDWriteTextFormat> f;
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dw->CreateTextFormat(font, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f))) return size * 1.5f;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f.Get(), width, 10000.f, &l))) return size * 1.5f;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return std::ceil(m.height) + 2;
}

class JobWindow {
public:
    enum class Mode { Running, Done, Failed, Info };
    std::shared_ptr<State> st;
    const qa::Action* act = nullptr;
    HWND hwnd = nullptr;

    bool Create(HINSTANCE inst) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw_.GetAddressOf())))) return false;
        th_ = ui::MakeTheme(AppUsesDark(), dw_.Get(), ui::WindowRole::Tool);
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = Proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        title_ = act && act->title ? act->title : act ? act->label : L"Working";
        btns_.push_back({{}, L"Cancel", ui::BtnKind::Secondary, kCancel});
        Layout();
        thick_ = th_.backdrop != 0;
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kClass, title_.c_str(),
                               WS_POPUP | (thick_ ? WS_THICKFRAME : 0), 0, 0, 10, 10, nullptr, nullptr, inst, this);
        if (!hwnd) return false;
        SetScale(GetDpiForWindow(hwnd) / 96.f);
        Place(true);
        ApplyLook();
        SetTimer(hwnd, kTimerPoll, 50, nullptr);
        return true;
    }
    // Shown only when the work takes a moment: quick jobs (a frame, a font) just end with the notification.
    void ShowIfNeeded() { if (!shown_) { shown_ = true; ShowWindow(hwnd, SW_SHOWNOACTIVATE); } }

    int ExitCode() const { return mode_ == Mode::Failed ? 1 : cancelled_ ? 2 : 0; }

private:
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dw_;
    Theme th_{};
    float scale_ = 1, H_ = 120;
    int pxW_ = 0, pxH_ = 0;
    bool finished_ = false;
    bool glass_ = false, thick_ = false, shown_ = false, tracking_ = false, hover_ = false, cancelled_ = false, snapRunning_ = false;
    Mode mode_ = Mode::Running;
    std::wstring title_, sub_, body_, detail_, percent_;
    float fraction_ = 0;
    double t0_ = NowMs();
    D2D1_RECT_F iconR_{}, titleR_{}, subR_{}, barR_{}, detailR_{}, bodyR_{};
    struct Btn { ui::Button b; std::wstring text; ui::BtnKind kind; int id; };
    std::vector<Btn> btns_;
    enum { kCancel = 1, kFolder, kClose, kCopy };
    HDC dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    void* bits_ = nullptr;

    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        auto* self = reinterpret_cast<JobWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        return self ? self->OnMsg(h, m, w, l) : DefWindowProcW(h, m, w, l);
    }

    // ---- layout (DIPs)
    void Layout() {
        ui::Painter p(nullptr, th_, dw_.Get());
        float textW = kW - kPad - kTextX;
        float y = kPad;
        iconR_ = {kPad, y, kPad + kIcon, y + kIcon};
        float th = std::max(20.f, WrapHeight(dw_.Get(), th_.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD, title_, textW));
        titleR_ = {kTextX, y, kW - kPad, y + th};
        y += th;
        subR_ = {kTextX, y, kW - kPad, sub_.empty() ? y : y + 18};
        y = subR_.bottom;
        if (mode_ == Mode::Running) {
            y += ui::Tok::S3;
            barR_ = {kTextX, y, kW - kPad, y + 4};
            y += 4 + ui::Tok::S2;
            detailR_ = {kTextX, y, kW - kPad, y + 16};
            y += 16;
        } else if (!body_.empty()) {
            y += ui::Tok::S2;
            float bh = WrapHeight(dw_.Get(), th_.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, body_, textW);
            bodyR_ = {kTextX, y, kW - kPad, y + bh};
            y += bh;
        }
        y += ui::Tok::S4;
        float x = kW - kPad;
        for (int i = (int)btns_.size() - 1; i >= 0; --i) {
            float w = std::max(88.f, std::ceil(p.TextButtonWidth(btns_[i].text)) + 2 * ui::Tok::S4);
            btns_[i].b.rect = {x - w, y, x, y + ui::Tok::Ctl};
            x -= w + ui::Tok::S2;
        }
        H_ = y + ui::Tok::Ctl + kPad;
    }
    void SetScale(float s) {
        scale_ = s;
        pxW_ = int(std::ceil(kW * s));
        pxH_ = int(std::ceil(H_ * s));
        if (dib_) { DeleteObject(dib_); dib_ = nullptr; }
    }
    // Bottom-right corner of the work area under the pointer, above other job windows (several jobs at once stack up).
    void Place(bool first) {
        RECT cur{};
        GetWindowRect(hwnd, &cur);
        int bottom;
        MONITORINFO mi{sizeof mi};
        if (first) {
            POINT c{};
            GetCursorPos(&c);
            GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTOPRIMARY), &mi);
            int margin = int(12 * scale_);
            int x = mi.rcWork.right - margin - pxW_;
            bottom = mi.rcWork.bottom - margin;
            for (int k = 0; k < 12; ++k) {   // move up past every other job window in the way
                RECT want{x, bottom - pxH_, x + pxW_, bottom};
                bool moved = false;
                for (HWND o = FindWindowExW(nullptr, nullptr, kClass, nullptr); o; o = FindWindowExW(nullptr, o, kClass, nullptr)) {
                    RECT r, i;
                    if (o == hwnd || !IsWindowVisible(o) || !GetWindowRect(o, &r) || !IntersectRect(&i, &r, &want)) continue;
                    bottom = r.top - int(8 * scale_);
                    moved = true;
                }
                if (!moved) break;
            }
            SetWindowPos(hwnd, nullptr, x, std::max<int>(mi.rcWork.top, bottom - pxH_), pxW_, pxH_, SWP_NOZORDER | SWP_NOACTIVATE);
            return;
        }
        // Later size changes keep the bottom edge where it is.
        SetWindowPos(hwnd, nullptr, cur.left, cur.bottom - pxH_, pxW_, pxH_, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    void ApplyLook() {
        glass_ = ui::ApplyWindowLook(hwnd, th_, -1, false);
        if (!glass_) {
            if (th_.backdrop) th_ = ui::MakeTheme(th_.dark, dw_.Get(), false);
            MARGINS mg{0, 0, 0, 1};   // the system shadow for a borderless popup
            DwmExtendFrameIntoClientArea(hwnd, &mg);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void Relayout() {
        Layout();
        SetScale(scale_);
        Place(false);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    // ---- painting
    void Paint(ID2D1RenderTarget* rt, bool offscreen) {
        ui::Painter p(rt, th_, dw_.Get());
        bool see = glass_ && !offscreen;
        rt->Clear(see ? th_.page : th_.bg);
        p.FillRound({0, 0, kW, H_}, 0, th_.layer);
        wchar_t g = 0xE945;
        D2D1_COLOR_F gc = th_.accent;
        if (mode_ == Mode::Done) { g = ui::Icon::StatusSuccess; gc = th_.success; }
        else if (mode_ == Mode::Failed) { g = ui::Icon::StatusCritical; gc = th_.critical; }
        else if (mode_ == Mode::Info) g = act && act->glyph ? act->glyph : ui::Icon::StatusInfo;
        else if (act && act->glyph) g = act->glyph;
        p.Glyph(g, iconR_, ui::Tok::IconLg, gc);
        p.Text(title_, titleR_, ui::Tok::Body, th_.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        if (!sub_.empty()) p.Text(sub_, subR_, ui::Tok::Caption, th_.textDim);
        if (mode_ == Mode::Running) {
            bool unknown = fraction_ <= 0.001f;
            float phase = float(std::fmod((NowMs() - t0_) / 1400.0, 1.0));
            p.ProgressBar(barR_, unknown ? -1.f : fraction_, phase);
            p.Text(detail_, detailR_, ui::Tok::Caption, th_.textDim);
            if (!unknown) p.Text(percent_, detailR_, ui::Tok::Caption, th_.textDim, 2);
        } else if (!body_.empty()) p.Text(body_, bodyR_, ui::Tok::Body, mode_ == Mode::Info ? th_.text : th_.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
        for (auto& b : btns_) p.TextButton(b.b, b.text, b.kind);
        if (!see) p.StrokeRound({0.5f, 0.5f, kW - 0.5f, H_ - 0.5f}, 0, th_.flyoutStroke);
    }
    bool Render(bool offscreen) {
        if (!dib_) {
            if (!dc_) dc_ = CreateCompatibleDC(nullptr);
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof bi.bmiHeader, pxW_, -pxH_, 1, 32, BI_RGB};
            dib_ = CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0);
            if (!dib_) return false;
            SelectObject(dc_, dib_);
        }
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, glass_ && !offscreen ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE), 96.f * scale_, 96.f * scale_);
        ComPtr<ID2D1DCRenderTarget> rt;
        if (FAILED(d2d_->CreateDCRenderTarget(&props, &rt))) return false;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        RECT rc{0, 0, pxW_, pxH_};
        rt->BindDC(dc_, &rc);
        rt->BeginDraw();
        Paint(rt.Get(), offscreen);
        return SUCCEEDED(rt->EndDraw());
    }
    bool SavePng(const std::wstring& path) {
        if (!Render(true)) return false;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bmp;
        ComPtr<IWICStream> s;
        ComPtr<IWICBitmapEncoder> en;
        ComPtr<IWICBitmapFrameEncode> fr;
        bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                  SUCCEEDED(wic->CreateBitmapFromMemory(pxW_, pxH_, GUID_WICPixelFormat32bppBGR, pxW_ * 4, pxW_ * pxH_ * 4, (BYTE*)bits_, &bmp)) &&
                  SUCCEEDED(wic->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                  SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) && SUCCEEDED(en->Initialize(s.Get(), WICBitmapEncoderNoCache)) &&
                  SUCCEEDED(en->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) &&
                  SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit());
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);   // the next paint goes to the screen again
        return ok;
    }

    // ---- state
    void Poll() {
        bool done;
        {
            std::lock_guard<std::mutex> l(st->mx);
            done = st->done;
            if (!done) {
                float f = st->cur ? st->cur->Fraction() : 0.f;
                std::wstring t = st->cur ? st->cur->Text() : std::wstring();
                size_t n = std::max<size_t>(1, st->count);
                fraction_ = f <= 0.001f && n == 1 ? 0.f : float((st->index + f) / n);
                percent_ = Format(L"%d %%", int(fraction_ * 100 + 0.5f));
                detail_ = t.empty() ? std::wstring(L"Working…") : t;
                std::wstring sub = n > 1 ? Format(L"File %zu of %zu · ", st->index + 1, n) + Shorten(st->file, 40) : Shorten(st->file);
                if (sub != sub_) { sub_ = sub; Layout(); }
            }
        }
        if (done) { Finish(); return; }
        if (!shown_ && NowMs() - t0_ > 400) ShowIfNeeded();
        if (shown_) {
            InvalidateRect(hwnd, nullptr, FALSE);
            std::wstring snap = EnvStr(L"PLUTO_JOB_SNAP");
            if (!snap.empty() && !snapRunning_ && NowMs() - t0_ > 1500) { snapRunning_ = true; SavePng(snap + L"-running.png"); }
        }
    }
    void Finish() {
        if (finished_) return;   // the poll timer and WM_JOB_DONE both get here
        finished_ = true;
        KillTimer(hwnd, kTimerPoll);
        State& s = *st;
        std::lock_guard<std::mutex> l(s.mx);
        cancelled_ = s.cancelled;
        btns_.clear();
        auto& outs = s.res.outputs;
        size_t files = s.count;
        if (cancelled_ && outs.empty() && s.res.info.empty() && s.errors.empty()) {
            DestroyWindow(hwnd);
            return;
        }
        if (cancelled_) {
            mode_ = Mode::Info;
            title_ = L"Job cancelled";
            sub_ = outs.empty() ? std::wstring() : outs.size() == 1 ? std::wstring(L"1 output saved") : Format(L"%zu outputs saved", outs.size());
            body_.clear();
            for (const auto& detail : s.res.info) {
                if (!body_.empty()) body_ += L"\n";
                body_ += detail;
            }
            if (!s.errors.empty()) {
                if (!body_.empty()) body_ += L"\n";
                body_ += s.errors.front().second;
            }
            if (!outs.empty()) btns_.push_back({{}, L"Show in folder", ui::BtnKind::Secondary, kFolder});
            btns_.push_back({{}, L"Close", ui::BtnKind::Primary, kClose});
        } else if (!s.errors.empty()) {
            mode_ = Mode::Failed;
            const auto& e = s.errors[0];
            title_ = files == 1 ? L"Couldn’t finish: " + Shorten(e.first, 40) : Format(L"%zu of %zu files didn’t work", s.errors.size(), files);
            sub_.clear();
            body_ = e.second.empty() ? std::wstring(L"Something went wrong.") : e.second;
            if (!body_.empty()) body_[0] = (wchar_t)towupper(body_[0]);
            if (files > 1) body_ = Shorten(e.first, 40) + L": " + body_ + (s.errors.size() > 1 ? Format(L" (and %zu more)", s.errors.size() - 1) : L"");
            if (!outs.empty()) btns_.push_back({{}, L"Show in folder", ui::BtnKind::Secondary, kFolder});
            btns_.push_back({{}, L"Close", ui::BtnKind::Primary, kClose});
            MessageBeep(MB_ICONWARNING);
        } else if (!s.res.info.empty()) {
            mode_ = Mode::Info;
            if (s.res.info.size() == 1) {
                size_t tab = s.res.info[0].find(L'\t');
                title_ = s.res.info[0].substr(tab + 1);
                sub_ = Shorten(s.res.info[0].substr(0, tab));
                body_.clear();
            } else {
                title_ = act && act->title ? act->title : L"Done";
                if (act && !wcscmp(act->id, L"audio.key")) title_ = L"Key and tempo";
                if (act && !wcscmp(act->id, L"font.install")) title_ = L"Fonts";
                sub_.clear();
                body_.clear();
                for (auto& line : s.res.info) {
                    size_t tab = line.find(L'\t');
                    body_ += (body_.empty() ? L"" : L"\n") + Shorten(line.substr(0, tab), 32) + L"  —  " + line.substr(tab + 1);
                }
            }
            if (act && !wcscmp(act->id, L"audio.key")) btns_.push_back({{}, L"Copy", ui::BtnKind::Secondary, kCopy});
            if (!outs.empty()) btns_.push_back({{}, L"Show in folder", ui::BtnKind::Secondary, kFolder});
            btns_.push_back({{}, L"Close", ui::BtnKind::Primary, kClose});
        } else {
            mode_ = Mode::Done;
            title_ = outs.size() == 1 ? L"Saved " + Shorten(NameOf(outs[0]), 44) : Format(L"Saved %zu files", outs.size());
            sub_ = outs.empty() ? std::wstring() : Shorten(outs[0].substr(0, outs[0].find_last_of(L'\\')));
            body_.clear();
            btns_.push_back({{}, L"Show in folder", ui::BtnKind::Primary, kFolder});
            btns_.push_back({{}, L"Close", ui::BtnKind::Secondary, kClose});
            // A notification: it goes away by itself unless the pointer rests on it.
            SetTimer(hwnd, kTimerClose, 8000, nullptr);
        }
        Relayout();
        if (!shown_) ShowIfNeeded();
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        std::wstring snap = EnvStr(L"PLUTO_JOB_SNAP");
        if (!snap.empty()) SavePng(snap);
        if (Env(L"PLUTO_JOB_TEST")) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    void ShowInFolder() {
        const auto& outs = st->res.outputs;
        if (outs.empty()) return;
        std::wstring dir = outs[0].substr(0, outs[0].find_last_of(L'\\'));
        PIDLIST_ABSOLUTE folder = ILCreateFromPathW(dir.c_str());
        std::vector<PIDLIST_ABSOLUTE> items;
        for (auto& o : outs)
            if (_wcsicmp(o.substr(0, o.find_last_of(L'\\')).c_str(), dir.c_str()) == 0)
                if (PIDLIST_ABSOLUTE p = ILCreateFromPathW(o.c_str())) items.push_back(p);
        std::vector<PCUITEMID_CHILD> kids;
        for (auto p : items) kids.push_back(ILFindLastID(p));
        if (folder) SHOpenFolderAndSelectItems(folder, (UINT)kids.size(), kids.data(), 0);
        for (auto p : items) ILFree(p);
        if (folder) ILFree(folder);
    }
    void CopyInfo() {
        std::wstring t;
        for (auto& line : st->res.info) {
            size_t tab = line.find(L'\t');
            t += (t.empty() ? L"" : L"\r\n") + line.substr(0, tab) + L": " + line.substr(tab + 1);
        }
        if (!OpenClipboard(hwnd)) return;
        EmptyClipboard();
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t))) {
            memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(g);
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
        }
        CloseClipboard();
    }
    void Press(int id) {
        switch (id) {
        case kCancel:
            st->Cancel();
            detail_ = L"Stopping…";
            btns_.clear();
            Relayout();
            break;
        case kFolder: ShowInFolder(); DestroyWindow(hwnd); break;
        case kCopy: CopyInfo(); btns_[0].text = L"Copied"; InvalidateRect(hwnd, nullptr, FALSE); break;
        case kClose: DestroyWindow(hwnd); break;
        }
    }
    void Mouse(UINT msg, LPARAM lp) {
        D2D1_POINT_2F p = msg == WM_MOUSELEAVE ? D2D1_POINT_2F{-1e6f, -1e6f} : D2D1_POINT_2F{GET_X_LPARAM(lp) / scale_, GET_Y_LPARAM(lp) / scale_};
        if (msg == WM_LBUTTONDOWN) SetCapture(hwnd);
        int clicked = 0;
        for (auto& b : btns_) if (b.b.Track(msg, p)) clicked = b.id;
        if (msg == WM_LBUTTONUP && GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        if (clicked) Press(clicked);
    }
    bool OverButton(POINT pt) const {
        D2D1_POINT_2F p{pt.x / scale_, pt.y / scale_};
        for (auto& b : btns_) if (ui::InRect(b.b.rect, p)) return true;
        return false;
    }

    LRESULT OnMsg(HWND h, UINT msg, WPARAM w, LPARAM l) {
        if (msg == ui::LookChangedMessage()) { ConfigReloadThen(h,WM_APP + 176); return 0; }
        if (msg == WM_APP + 176 || ui::IsLookChange(msg,w,l)) {
            th_ = ui::MakeTheme(AppUsesDark(), dw_.Get(), ui::WindowRole::Tool);
            if (hwnd) ApplyLook();
        }
        switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC wdc = BeginPaint(h, &ps);
            if (Render(false)) BitBlt(wdc, 0, 0, pxW_, pxH_, dc_, 0, 0, SRCCOPY);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_NCCALCSIZE: if (w && thick_) return 0; break;   // backdrops need a frame; it stays all client area
        case WM_NCHITTEST: {   // drag it by any empty spot; the frame never resizes
            LRESULT r = DefWindowProcW(h, msg, w, l);
            if (r != HTCLIENT && !(thick_ && r >= HTLEFT && r <= HTBORDER)) return r;
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &pt);
            return OverButton(pt) ? HTCLIENT : HTCAPTION;
        }
        case WM_NCMOUSEMOVE: case WM_MOUSEMOVE:
            if (!hover_) { hover_ = true; KillTimer(h, kTimerClose); }
            if (!tracking_) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE | (msg == WM_NCMOUSEMOVE ? (DWORD)TME_NONCLIENT : 0u), h, 0}; TrackMouseEvent(&t); tracking_ = true; }
            if (msg == WM_MOUSEMOVE) Mouse(msg, l);
            break;
        case WM_MOUSELEAVE: case WM_NCMOUSELEAVE:
            tracking_ = false;
            hover_ = false;
            Mouse(WM_MOUSELEAVE, 0);
            if (mode_ == Mode::Done) SetTimer(h, kTimerClose, 4000, nullptr);
            return 0;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: Mouse(msg, l); return 0;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) Press(mode_ == Mode::Running ? kCancel : kClose);
            return 0;
        case WM_TIMER:
            if (w == kTimerPoll) Poll();
            if (w == kTimerClose && !hover_) DestroyWindow(h);
            return 0;
        case WM_JOB_DONE: Finish(); return 0;
        case WM_DPICHANGED: {
            SetScale(HIWORD(w) / 96.f);
            RECT* r = reinterpret_cast<RECT*>(l);
            SetWindowPos(h, nullptr, r->left, r->top, pxW_, pxH_, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_CLOSE:
            if (mode_ == Mode::Running) { Press(kCancel); return 0; }
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            if (dib_) DeleteObject(dib_);
            if (dc_) DeleteDC(dc_);
            dib_ = nullptr;
            dc_ = nullptr;
            hwnd = nullptr;
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    }
};

} // namespace

int RunJob(HINSTANCE inst, const std::wstring& action, const std::vector<std::wstring>& files, bool log, const std::wstring& outFile) {
    ConfigLoad();
    // Test runs (PLUTO_JOB_TEST) log to %TEMP%pluto-test-logs, never into the user's log folder.
    LogInit(log || CfgBool(L"log", true), false, Env(L"PLUTO_JOB_TEST") ? Format(L"test-job-%lu", GetCurrentProcessId()).c_str() : L"job");
    LogSetLevel(CfgInt(L"log_level", 1));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);   // the user's other work comes first
    OleInitialize(nullptr);
    const qa::Action* act = qa::Find(action.c_str());
    Log(L"job %s: %zu file(s)", action.c_str(), files.size());
    std::vector<std::wstring> lines;
    auto writeOut = [&](int code) {
        if (outFile.empty()) return;
        std::string u;
        for (auto& l : lines) u += WideToUtf8(l) + "\r\n";
        u += "exit " + std::to_string(code) + "\r\n";
        HANDLE h = CreateFileW(outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD n;
        WriteFile(h, u.data(), (DWORD)u.size(), &n, nullptr);
        CloseHandle(h);
    };

    // ---- the quick ones: no window, a dialog only when something is wrong
    if (action == L"copy_path") {
        std::wstring t;
        for (auto& f : files) t += (t.empty() ? L"" : L"\r\n") + f;
        bool ok = OpenClipboard(nullptr);
        if (ok) {
            EmptyClipboard();
            if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t))) {
                memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(g);
                if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            }
            CloseClipboard();
        }
        lines.push_back(L"copied: " + t);
        writeOut(ok ? 0 : 1);
        return ok ? 0 : 1;
    }
    if (action == L"shortcut.target") {
        std::wstring target, err;
        ComPtr<IShellLinkW> sl;
        ComPtr<IPersistFile> pf;
        wchar_t buf[MAX_PATH * 4] = {};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) && SUCCEEDED(sl.As(&pf)) &&
            SUCCEEDED(pf->Load(files[0].c_str(), STGM_READ)) && SUCCEEDED(sl->GetPath(buf, _countof(buf), nullptr, SLGP_RAWPATH))) {
            wchar_t ex[MAX_PATH * 4];
            target = ExpandEnvironmentStringsW(buf, ex, _countof(ex)) ? ex : buf;
        }
        if (target.empty()) err = L"This shortcut doesn't point to a file or folder (it may open a web page or a Windows feature).";
        else if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) err = L"It points to " + target + L", which isn't there any more.";
        lines.push_back(err.empty() ? L"target: " + target : L"error: " + err);
        if (err.empty() && !Env(L"PLUTO_JOB_TEST")) {
            if (PIDLIST_ABSOLUTE p = ILCreateFromPathW(target.c_str())) { SHOpenFolderAndSelectItems(p, 0, nullptr, 0); ILFree(p); }
        } else if (!err.empty() && !Env(L"PLUTO_JOB_TEST")) {
            ui::DialogOptions d;
            d.title = L"The target folder can’t be opened";
            d.body = err;
            d.buttons = {L"OK"};
            d.cancel = 0;
            d.icon = ui::DialogIcon::Warning;
            ui::ShowDialog(d);
        }
        writeOut(err.empty() ? 0 : 1);
        return err.empty() ? 0 : 1;
    }

    // ---- background work with the progress window
    auto st = std::make_shared<State>();
    st->count = job::TakesAll(action) ? 1 : files.size();
    st->file = job::TakesAll(action) ? Format(L"%zu files", files.size()) : NameOf(files[0]);
    JobWindow win;
    win.st = st;
    win.act = act;
    if (!win.Create(inst)) { Log(L"job: no window"); return 1; }
    HWND hwnd = win.hwnd;
    double t0 = NowMs();
    std::thread worker([st, action, files, hwnd] {
        ComInit com(COINIT_MULTITHREADED);
        auto one = [&](size_t i, const std::function<bool(job::Handle&, std::wstring&)>& work, const std::wstring& label) {
            job::Handle h;
            {
                std::lock_guard<std::mutex> l(st->mx);
                if (st->cancel) { st->cancelled = true; return false; }
                st->cur = &h;
                st->index = i;
                st->file = label;
            }
            std::wstring err;
            bool ok = false;
            try { ok = work(h, err); } catch (...) { err = L"something unexpected went wrong"; }
            std::lock_guard<std::mutex> l(st->mx);
            st->cur = nullptr;
            if (!ok) {
                if (st->cancel || h.Cancelled()) { st->cancelled = true; return false; }
                st->errors.push_back({label, err});
                Log(L"job: %s failed: %s", label.c_str(), err.c_str());
            }
            return true;
        };
        if (job::TakesAll(action)) {
            one(0, [&](job::Handle& h, std::wstring& err) {
                job::Result r;
                bool ok = job::RunAll(action, files, h, r, err);
                std::lock_guard<std::mutex> l(st->mx);
                st->res.outputs.insert(st->res.outputs.end(), r.outputs.begin(), r.outputs.end());
                st->res.info.insert(st->res.info.end(), r.info.begin(), r.info.end());
                return ok;
            }, Format(L"%zu files", files.size()));
        } else {
            for (size_t i = 0; i < files.size(); ++i) {
                bool go = one(i, [&](job::Handle& h, std::wstring& err) {
                    job::Result r;
                    bool ok = job::RunOne(action, files[i], h, r, err);
                    std::lock_guard<std::mutex> l(st->mx);
                    st->res.outputs.insert(st->res.outputs.end(), r.outputs.begin(), r.outputs.end());
                    st->res.info.insert(st->res.info.end(), r.info.begin(), r.info.end());
                    return ok;
                }, NameOf(files[i]));
                if (!go) break;
            }
        }
        { std::lock_guard<std::mutex> l(st->mx); st->done = true; }
        PostMessageW(hwnd, WM_JOB_DONE, 0, 0);
    });
    RunLoop();
    st->Cancel();   // the window went away (Close while running is a cancel; this is only a safety net)
    worker.join();
    int code = st->cancelled ? 2 : st->errors.empty() ? 0 : 1;
    for (auto& o : st->res.outputs) lines.push_back(L"output: " + o);
    for (auto& i : st->res.info) lines.push_back(L"info: " + i);
    for (auto& e : st->errors) lines.push_back(L"error: " + e.first + L": " + e.second);
    if (st->cancelled) lines.push_back(L"cancelled");
    lines.push_back(Format(L"time: %.1f s", (NowMs() - t0) / 1000));
    Log(L"job %s: done in %.1f s, %zu made, %zu failed%s", action.c_str(), (NowMs() - t0) / 1000, st->res.outputs.size(), st->errors.size(),
        st->cancelled ? L", cancelled" : L"");
    writeOut(code);
    OleUninitialize();
    return code;
}
#endif

} // namespace glimpse::app
