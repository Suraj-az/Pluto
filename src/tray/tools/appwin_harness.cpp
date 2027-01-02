// Pluto Settings / Guide window test harness (console). Not part of Pluto.exe; built by
// build-appwin-harness.ps1 from the objects of `.\build.ps1 -Out build/appui` (everything except app/main).
// Never starts resident mode: no keyboard hook, no tray icon. The ini lives next to the harness exe.
//
//   appwin_harness guide <outdir>     workflows, live bindings, links and compact captures with PLUTO_TEST_SCALE
//   appwin_harness shoot <outdir>     PNG of every Settings and Guide page, light + dark (+ "-end" when the page scrolls)
//   appwin_harness selftest           clicks real controls via window messages and checks glimpse.ini + notifications
//   appwin_harness tour <outdir>      the welcome tour: every step in each theme / style / animation setting + keyboard paths
//   appwin_harness traymenu-live <outdir>  every tray menu row by access key, arrow keys and mouse + four pictures
//   appwin_harness about <outdir>     Settings > About in every update state + pictures
//   appwin_harness changelog <outdir>  which version carries "Installed version" in Settings > Changelog
//   appwin_harness logo <outdir>      the accent logo for each accent at every icon size (contact sheets)
//   appwin_harness glyphs <png> <hex>...  Segoe Fluent glyphs in their boxes (icon audit)
#include "tray/tray_window.h"
#include "tray/tray_update.h"
#include "core/app_update.h"
#include "core/registry.h"
#include "tray/tray_components.h"
#include "setup/setup_repair.h"
#include "core/deps_recovery.h"
#include "model/model_common.h"
#include "project/proj_doc.h"
#include "files/fil_zip.h"
#include "core/config.h"
#include "core/storage.h"
#include "core/hardware.h"
#include "model/model_quality.h"
#include <winioctl.h>
#include "core/keymap.h"
#include "core/editor.h"
#include "core/menu.h"
#include "core/prefs.h"
#include "core/registry.h"
#include "core/thumb_reg.h"
#include "core/util.h"
#include "ui/changelog_view.h"
#include "ui/dialog.h"
#include "ui/popup_menu.h"
#include "ui/ui_tree.h"
#include <fstream>
#include <thread>
#include <atomic>
#include <functional>
#include <dwmapi.h>
#include <ole2.h>
#include <wincodec.h>
#include <windowsx.h>
#include <cmath>
#include <cstdio>
#include <string>

using namespace glimpse;
using namespace glimpse::tray;

static int g_fail = 0, g_changed = 0;
static HWND g_owner = nullptr;

static void Check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static void Check(bool ok, const std::wstring& what) { Check(ok, WideToUtf8(what).c_str()); }

static void Pump(int ms) {
    ULONGLONG end = GetTickCount64() + ms;
    do {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        Sleep(5);
    } while (GetTickCount64() < end);
}

static bool WaitFor(const std::function<bool()>& f, int ms);

static std::wstring Ini(const wchar_t* key) {
    ConfigFlush();
    wchar_t buf[256] = L"<missing>";
    GetPrivateProfileStringW(L"Pluto", key, L"<missing>", buf, 256, ConfigPath().c_str());
    return buf;
}

static LRESULT CALLBACK OwnerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_GLIMPSE_TRAYCMD && w == kCmdSettingsChanged) { g_changed++; ConfigLoad(); SettingsReloaded(); return 0; }   // what main does
    LRESULT r = 0;
    if (HandleMessage(h, m, w, l, &r)) return r;
    return DefWindowProcW(h, m, w, l);
}

static std::wstring Slug(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        if (iswalnum(c)) o += (wchar_t)towlower(c);
        else if (!o.empty() && o.back() != L'-') o += L'-';
    }
    while (!o.empty() && o.back() == L'-') o.pop_back();
    return o;
}

static void CloseAll() {
    if (auto* s = detail::SettingsWindow()) DestroyWindow(s->Hwnd());
    if (auto* g = detail::GuideWindow()) DestroyWindow(g->Hwnd());
    Pump(50);
}

// Exercise the links using real rows. Rebuild from the active registry, even when a binding is removed.
static int GuideTasks(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    CfgSet(L"animations", L"off");
    CfgSet(L"trigger", L"ctrlspace");
    keys::Set(L"quick_edit", keys::ParseList(L"Ctrl+F2"));
    keys::Set(L"next", {});
    for (const wchar_t* theme : {L"light", L"dark"}) {
        CfgSet(L"theme", theme);
        OpenGuide(); Pump(120);
        auto* g = detail::GuideWindow();
        if (!g) return 1;
        float scale = TestScale() > 0 ? TestScale() : GetDpiForWindow(g->Hwnd()) / 96.f;
        if (wcscmp(theme, L"dark") == 0)
            SetWindowPos(g->Hwnd(), nullptr, 0, 0, int(790 * scale), int(550 * scale), SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
        for (int i = 0; i < g->PageCount(); ++i) {
            g->Select(i); Pump(35);
            auto base = dir + L"\\" + theme + Format(L"-%02d-", i) + Slug(g->NavItems()[i].text);
            Check(g->ContentHeight() > 0 && g->SavePng(base + L".png"), "Guide page renders");
            if (g->ContentHeight() > g->ViewHeight()) {
                g->ScrollTo(1e6f, false); Pump(15);
                Check(g->SavePng(base + L"-end.png"), "Guide page end renders");
            }
        }
        auto follow = [&](int page, const wchar_t* label, int target) {
            g->Select(page); Pump(50);
            bool clicked = g->TestClick(label); Pump(75);
            Check(clicked && g->CurrentPage() == target, "Guide task link reaches its destination");
        };
        g->Select(0); Pump(50);
        Check(g->FindBlock(L"Select a file and press Ctrl+Space") && g->FindBlock(L"Choose Edit (Ctrl+F2)") &&
              g->FindBlock(L"Try the next file"), "Guide reflects trigger, remapped Edit and unbound Next");
        g->TestKey(VK_TAB);   // the search box
        g->TestKey(VK_TAB);
        g->TestKey(VK_RETURN); Pump(60);
        Check(g->CurrentPage() == 2, "Guide first task opens from the keyboard");
        follow(0, L"Browse a folder or ZIP", 2);
        follow(0, L"Choose an editor", 3);
        const int other = detail::GuidePageOf(L"Everything else");
        const int speed = other + 1, support = other + 2, help = other + 3, setup = other + 4;
        follow(0, L"Preview did not open", help);
        follow(3, L"Recover an edit", help);
        follow(3, L"Editor shortcuts", 1);
        follow(detail::GuidePageOf(L"Text & code"), L"Protect unsaved text", help);
        follow(detail::GuidePageOf(L"Folders & shortcuts"), L"Folder side preview", 2);
        follow(other, L"Check a missing preview", help);
        follow(help, L"Check components or report a problem", support);
        follow(help, L"Check speed and disk use", speed);
        for (auto& cat : detail::FileCategories()) {
            int page = detail::GuidePageOf(cat.name);
            follow(detail::GuideSupportedFilesPage(), cat.name.c_str(), page);
            for (auto& e : AllEditors()) {
                if (!e.category || cat.name != e.category) continue;
                follow(3, e.category, page);
                Check(g->FindBlock(L"Quick Edit file types") != nullptr, "Guide lists live editor types");
                break;
            }
        }
        g->Select(detail::GuidePageOf(L"Images")); Pump(50);
        Check(g->FindBlock(L"Pick a Cryptomatte ID") != nullptr, "Guide includes render inspection");
        g->Select(detail::GuidePageOf(L"Projects")); Pump(50);
        Check(g->FindBlock(L"Houdini") && g->FindBlock(L"PureRef"), "Guide includes project preview limits");
        auto setting = [&](int page, const wchar_t* link, int target) {
            g->Select(page); Pump(50);
            bool clicked = g->TestClick(link); Pump(100);
            auto* s = detail::SettingsWindow();
            Check(clicked && s && s->CurrentPage() == target, std::wstring(L"Guide opens Settings from ") + link);
        };
        setting(0, L"General settings", detail::kSetGeneral);
        setting(1, L"Change shortcuts…", detail::kSetShortcuts);
        setting(2, L"Preview window", detail::kSetPreview);
        setting(detail::GuidePageOf(L"Video"), L"Video and audio settings", detail::kSetVideo);
        setting(detail::GuidePageOf(L"3D models"), L"3D preview quality", detail::kSetPerf);
        setting(help, L"File types", detail::kSetTypes);
        setting(speed, L"Performance", detail::kSetPerf);
        setting(speed, L"Storage", detail::kSetStorage);
        setting(support, L"Dependencies", detail::kSetDeps);
        setting(support, L"Logs & diagnostics", detail::kSetLogs);
        setting(setup, L"Shortcuts", detail::kSetShortcuts);
        setting(setup, L"Changelog", detail::kSetNew);
        CloseAll();
    }
    return g_fail ? 1 : 0;
}

static int Shoot(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    int n = 0;
    for (const wchar_t* theme : {L"light", L"dark"}) {
        if (const wchar_t* only = _wgetenv(L"PLUTO_SHOOT_THEME"); only && wcscmp(only, theme)) continue;
        CfgSet(L"theme", theme);
        for (int kind = 0; kind < 2; ++kind) {
            if (kind == 0) OpenSettings(); else OpenGuide();
            AppWindow* w = kind == 0 ? detail::SettingsWindow() : detail::GuideWindow();
            if (!w) { Check(false, "window opened"); continue; }
            Pump(300);
            for (int p = 0; p < w->PageCount(); ++p) {
                w->Select(p);
                Pump(350);
                std::wstring base = dir + L"\\" + (kind == 0 ? L"settings-" : L"guide-") + theme + L"-" +
                                    Format(L"%02d-", p) + Slug(w->NavItems()[p].text);
                bool ok = w->SavePng(base + L".png");
                n += ok;
                if (!ok) wprintf(L"FAIL  png %s\n", base.c_str());
                std::vector<std::wstring> wrong;   // the same page for a screen reader
                const auto said = ui::DescriptionLines(w->Hwnd(), wrong);
                for (auto& line : wrong) wprintf(L"FAIL  %s: %s\n", base.c_str(), line.c_str());
                Check(wrong.empty() && said.size() > 8, "page described");
                std::ofstream list(base + L".txt", std::ios::binary);
                RECT client{}; GetClientRect(w->Hwnd(), &client);
                list << "client height " << client.bottom << "\n";
                for (auto& line : said) list << WideToUtf8(line) << "\n";
                if (w->ContentHeight() > w->ViewHeight() + 1) {
                    w->ScrollTo(1e6f, false);
                    Pump(250);
                    n += w->SavePng(base + L"-end.png");
                }
            }
            if (kind == 0) {
                // Shortcuts page states: live capture, conflict, search
                std::wstring base = dir + L"\\settings-" + theme + L"-shortcuts-";
                w->Select(detail::kSetShortcuts); Pump(200);
                w->TestClickPart(L"Zoom in", Block::PartRow); Pump(80);
                w->TestKeyCombo(VK_CONTROL, true, true, false); Pump(250);
                n += w->SavePng(base + L"capture.png");
                w->TestKeyCombo(VK_ESCAPE, false, false, false); Pump(80);
                w->TestClickPart(L"Zoom out", Block::PartAdd); Pump(80);
                w->TestKeyCombo('1', false, false, false); Pump(250);   // 1 = Actual size -> conflict
                n += w->SavePng(base + L"conflict.png");
                w->TestKeyCombo(VK_ESCAPE, false, false, false); Pump(80);
                for (wchar_t ch : std::wstring(L"zoom")) w->TestChar(ch);
                Pump(250);
                n += w->SavePng(base + L"search.png");
            }
            CloseAll();
        }
    }
    printf("%d PNGs written to %ls\n", n, dir.c_str());
    return 0;
}

// The window as the screen shows it (DWM composition: backdrop included), brought to the top for a moment.
static bool ScreenPng(HWND h, const std::wstring& path) {
    using Microsoft::WRL::ComPtr;
    SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetForegroundWindow(h);
    Pump(450);
    DwmFlush();
    RECT r{};
    DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r);
    int W = r.right - r.left, H = r.bottom - r.top;
    bool ok = false;
    if (W > 0 && H > 0) {
        HDC s = GetDC(nullptr), m = CreateCompatibleDC(s);
        HBITMAP b = CreateCompatibleBitmap(s, W, H);
        HGDIOBJ old = SelectObject(m, b);
        BitBlt(m, 0, 0, W, H, s, r.left, r.top, SRCCOPY | CAPTUREBLT);
        SelectObject(m, old);
        ComPtr<IWICImagingFactory> wic; ComPtr<IWICBitmap> wb; ComPtr<IWICStream> st; ComPtr<IWICBitmapEncoder> e; ComPtr<IWICBitmapFrameEncode> fr;
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
             SUCCEEDED(wic->CreateBitmapFromHBITMAP(b, nullptr, WICBitmapIgnoreAlpha, &wb)) && SUCCEEDED(wic->CreateStream(&st)) &&
             SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) && SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) &&
             SUCCEEDED(e->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(e->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
             SUCCEEDED(fr->WriteSource(wb.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
        DeleteObject(b); DeleteDC(m); ReleaseDC(nullptr, s);
    }
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return ok;
}

// appwin_harness look <outdir>: Settings > General, the Guide and a dialog in each theme x style, offscreen (SavePng) and as the
// screen shows them (screen-*.png: the DWM backdrop is only visible there).
static int LookShoot(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SetEnvironmentVariableW(L"PLUTO_TEST_GDI_PRESENT", L"1");   // screen captures also where HWND targets don't reach the screen
    int n = 0;
    for (const wchar_t* theme : {L"light", L"dark"})
        for (const wchar_t* style : {L"solid", L"mica", L"glass"}) {
            CfgSet(L"theme", theme);
            CfgSet(L"style", style);
            std::wstring tag = std::wstring(theme) + L"-" + style;
            for (int kind = 0; kind < 2; ++kind) {
                if (kind == 0) OpenSettings(); else OpenGuide();
                AppWindow* w = kind == 0 ? detail::SettingsWindow() : detail::GuideWindow();
                if (!w) continue;
                AppWindow::ReThemeAll();
                w->Select(0);
                Pump(400);
                std::wstring base = dir + (kind == 0 ? L"\\settings-" : L"\\guide-") + tag;
                n += w->SavePng(base + L".png");
                n += ScreenPng(w->Hwnd(), dir + (kind == 0 ? L"\\screen-settings-" : L"\\screen-guide-") + tag + L".png");
                if (kind == 0) {   // Appearance with the colour choice open, then the live dialog over Settings
                    CfgSet(L"accent.windows", L"0");
                    CfgSet(L"accent", L"#9E2A9A");
                    AppWindow::ReThemeAll(); w->Rebuild(); w->ScrollTo(1e6f, false); Pump(350);
                    n += w->SavePng(base + L"-appearance.png");
                    n += ScreenPng(w->Hwnd(), dir + L"\\screen-settings-" + tag + L"-appearance.png");
                    CfgSet(L"accent.windows", L"1");
                    AppWindow::ReThemeAll(); w->Rebuild(); w->ScrollTo(0, false); Pump(100);
                    HWND owner = w->Hwnd();
                    std::wstring png = dir + L"\\screen-dialog-" + tag + L".png";
                    bool shot = false;
                    std::thread t([&] {
                        HWND d = nullptr;
                        for (int i = 0; i < 100 && !d; ++i) {
                            Sleep(30);
                            EnumThreadWindows(GetWindowThreadProcessId(owner, nullptr), [](HWND h, LPARAM l) -> BOOL {
                                wchar_t cls[64]; GetClassNameW(h, cls, 64);
                                if (!wcscmp(cls, L"PlutoDialog") && IsWindowVisible(h)) { *reinterpret_cast<HWND*>(l) = h; return FALSE; }
                                return TRUE; }, LPARAM(&d));
                        }
                        if (!d) return;
                        shot = true;
                        Sleep(1500);   // the timer below captures it meanwhile
                        if (IsWindow(d)) PostMessageW(d, WM_CLOSE, 0, 0);
                    });
                    ui::DialogOptions o;
                    o.owner = owner;
                    o.title = L"Reset all settings?";
                    o.body = L"Every Pluto setting goes back to its default. Your files are not affected.";
                    o.buttons = {L"Reset", L"Cancel"};
                    o.cancel = 1;
                    // capture from inside the modal loop: a timer on this thread fires while the dialog runs
                    static std::wstring s_png;
                    s_png = png;
                    SetTimer(nullptr, 0, 600, [](HWND, UINT, UINT_PTR id, DWORD) {
                        KillTimer(nullptr, id);
                        HWND d = FindWindowW(L"PlutoDialog", nullptr);
                        if (d) ScreenPng(d, s_png);
                    });
                    ui::ShowDialog(o);
                    t.join();
                    n += shot;
                    o.snapPath = dir + L"\\dialog-" + tag + L".png";
                    ui::ShowDialog(o);
                }
            }
            CloseAll();
        }
    printf("%d PNGs written to %ls\n", n, dir.c_str());
    return 0;
}

static void StorageTests(AppWindow* s,const std::wstring& shots={}) {
    auto root=ExeDir()+Format(L"\\cache-fixtures-%lu",GetCurrentProcessId());
    CreateDirectoryW(root.c_str(),nullptr);
    auto video=root+L"\\mpv-cache\\shader_0000000000000123";
    auto scene=root+L"\\blend-cache\\0000000000000234.glb";
    auto draft=root+L"\\edits\\recording";
    auto package=root+L"\\temp\\deps\\download.part";
    CreateDirectoryW((root+L"\\temp").c_str(),nullptr);
    auto exists=[](const std::wstring& path){ return GetFileAttributesW(path.c_str())!=INVALID_FILE_ATTRIBUTES; };
    auto file=[](const std::wstring& path,int mb) {
        CreateDirectoryW(path.substr(0,path.find_last_of(L'\\')).c_str(),nullptr);
        HANDLE h=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
        if (h==INVALID_HANDLE_VALUE) return false;
        DWORD n=0;
        LARGE_INTEGER end{};
        end.QuadPart=mb*1048576ull;
        bool ok=DeviceIoControl(h,FSCTL_SET_SPARSE,nullptr,0,nullptr,0,&n,nullptr) &&
                SetFilePointerEx(h,end,nullptr,FILE_BEGIN) && SetEndOfFile(h);
        CloseHandle(h);
        return ok;
    };
    auto ready=[&] {
        Pump(150);
        return WaitFor([&] { auto* row=s->FindBlock(L"Cache limit"); return row && row->enabled; },5000);
    };
    auto snap=[&](const wchar_t* name) {
        if (shots.empty()) return;
        s->ScrollTo(0,false); Pump(230);
        Check(s->SavePng(shots+L"\\"+name+L".png"),"storage capture");
    };
    Check(file(video,100) && file(scene,1400) && file(draft,30) && file(package,1),"storage fixtures");
    CfgSetInt(L"blend_cache_mb",5120);
    Check(storage::Limit()==(5ull<<30),"large legacy limit preserved");
    CfgSetInt(L"blend_cache_mb",256);
    Check(storage::Limit()==(2ull<<30),"small legacy limit becomes 2 GB");
    s->Select(detail::kSetStorage);
    Check(ready() && s->FindBlock(L"Clear all cache") && !s->FindBlock(L"Blender scenes may use"),"storage meter");
    auto* meter=s->FindBlock(L"Clear all cache");
    Check(meter && std::abs(meter->progress-1500.f/2048)<0.001f,"meter excludes recovery");
    Check(s->FindBlock(L"3D models") && s->FindBlock(L"Video playback"),"two active cache groups");
    snap(L"storage");
    Check(s->TestClick(L"Working files and recovery") && ready() && s->FindBlock(L"Video recovery  \u00b7  30.0 MB"),"protected size on demand");
    Check(s->FindBlock(L"Downloads  \u00b7  1.00 MB"),"storage lists pending downloads in protected files");
    s->TestClick(L"Video playback");
    Check(ready() && !exists(video) && exists(scene),"clear one group");
    HANDLE pin=CreateFileW(scene.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    SetMenuTestChoice(L"512 MB"); s->TestClick(L"Cache limit");
    Check(ready() && Ini(L"cache.limit_mb")==L"512" && Ini(L"blend_cache_mb")==L"256","cache.limit_mb=512 written");
    meter=s->FindBlock(L"Clear all cache");
    Check(meter && meter->text.find(L"paused")!=std::wstring::npos && exists(scene),"locked cache is reported");
    snap(L"storage-locked");
    if (pin!=INVALID_HANDLE_VALUE) CloseHandle(pin);
    s->TestClick(L"Clear all cache");
    Check(ready() && !exists(scene) && !s->FindBlock(L"3D models") && exists(draft),"clear all protects editor data and hides empty groups");
    snap(L"storage-cleared");
    Check(exists(package) && !s->FindBlock(L"Clear all cache"),"empty cache protects downloads and hides clear");
    DeleteFileW(package.c_str());
    DeleteFileW(draft.c_str());
}

static void PerformanceTests(AppWindow* s,const std::wstring& shots={}) {
    auto snap=[&](const wchar_t* name,const wchar_t* row=nullptr) {
        if (shots.empty()) return;
        auto* at=row?s->FindBlock(row):nullptr;
        s->ScrollTo(at?at->y-10:0,false); Pump(230);
        Check(s->SavePng(shots+L"\\"+name+L".png"),"performance capture");
    };
    auto ready=[&] { Pump(150); return WaitFor([&]{return s->FindBlock(L"Current hardware")!=nullptr;},8000); };
    detail::OpenSettingsPage(detail::kSetHardware); Pump(250);
    Check(s->CurrentPage()==detail::kSetPerf && s->FindBlock(L"About this PC") && !s->FindBlock(L"Processor"),
        "legacy hardware link opens collapsed Performance");
    bool old=false;
    for (const auto& n:s->NavItems()) old|=n.text==L"Your PC";
    Check(!old,"single Performance navigation entry");
    s->Select(detail::kSetVideo); Pump(100);
    Check(!s->FindBlock(L"Hardware decoding") && s->TestClick(L"Playback performance") &&
          s->CurrentPage() == detail::kSetPerf && s->FindBlock(L"Hardware decoding"),
          "video preferences link to hardware decoding");
    s->Select(detail::kSetPerf); Pump(100);
    snap(L"performance");
    SetMenuTestChoice(L"Smoother edges");
    s->TestKey(VK_TAB); s->TestKey(VK_TAB); s->TestKey(VK_TAB); s->TestKey(VK_RETURN); Pump(150);
    Check(Ini(L"model.quality")==L"high","keyboard selects smoother edges");
    Check(s->TestClick(L"About this PC") && ready() && s->FindBlock(L"Processor") && s->FindBlock(L"Power") &&
          s->FindBlock(L"Next 3D preview") && s->FindBlock(L"Image sequences"),"hardware read and 3D limits visible");
    snap(L"hardware",L"About this PC");
    SetMenuTestChoice(L"Faster movement"); s->TestClick(L"3D preview quality"); Pump(150);
    auto* row=s->FindBlock(L"Next 3D preview");
    Check(Ini(L"model.quality")==L"fast" && row && (row->text.find(L"smoothing off")!=row->text.npos ||
          row->text.find(L"unavailable")!=row->text.npos),"fast disables 3D smoothing in effective details");
    SetMenuTestChoice(L"Automatic (recommended)"); s->TestClick(L"3D preview quality"); Pump(150);
    Check(Ini(L"model.quality")==L"auto","automatic restores 3D default");
    Check(s->TestClick(L"Current hardware") && ready(),"refresh hardware on demand");
    snap(L"hardware-auto",L"About this PC");
    s->TestClick(L"Current hardware"); s->Select(detail::kSetStorage); Pump(250);
    Check(s->CurrentPage()==detail::kSetStorage && !s->FindBlock(L"Processor"),"leaving during refresh discards hardware result");
    s->Select(detail::kSetPerf); Pump(200);
    Check(!s->FindBlock(L"Current hardware"),"hardware remains collapsed after return");
    constexpr uint64_t hd=1920*1080, uhd=3840*2160, gpu=4ull<<30;
    for (auto key:{L"auto",L"high",L"fast"}) {
        auto sw=ModelLimitsFor(key,true,0,true,uhd);
        Check(sw.fps==30 && sw.samples==1,"software 3D renderer limits");
    }
    auto battery=ModelLimitsFor(L"auto",false,gpu,true,hd);
    auto fast=ModelLimitsFor(L"fast",false,gpu,true,hd);
    auto high=ModelLimitsFor(L"high",false,gpu,true,hd);
    Check(battery.fps==60 && battery.samples==1 && fast.samples==1 && fast.fps==60 &&
          high.samples==4 && high.fps==0,"battery saver matrix");
    Check(ModelLimitsFor(L"auto",false,0,false,uhd).samples==2 &&
          ModelLimitsFor(L"auto",false,gpu,false,hd).samples==4,"3D memory and screen size decision");
    model::AdapterQuality caps;
    caps.x2=true;
    Check(caps.Supported(4)==2 && caps.Supported(1)==1,"driver only supports 2x smoothing");
}

static std::wstring KeyIni(const wchar_t* id) { return Ini((std::wstring(L"key.") + id).c_str()); }
static bool Unset(const std::wstring& v) { return v == L"<missing>" || v.empty(); }

static void ShortcutTests(AppWindow* s) {
    s->Select(detail::kSetShortcuts); Pump(80);
    Check(s->FindBlock(L"Close the preview") && s->FindBlock(L"Zoom in"), "Shortcuts page lists actions");
    int c0 = g_changed;
    constexpr auto follow = L"Follow Explorer selection";
    Check(keys::First(L"view.follow_selection") == L"Ctrl+Shift+F" &&
          s->TestClickPart(follow, Block::PartRow), "Follow Explorer selection has a default shortcut and a capture row");
    s->TestKeyCombo(VK_F8, false, false, false); Pump(100);
    Check(KeyIni(L"view.follow_selection") == L"F8" && g_changed > c0, "rebind follow and notify the preview");
    s->TestClickPart(follow, Block::PartChipX, 0); Pump(100);
    Check(KeyIni(L"view.follow_selection") == L"none", "remove the follow shortcut");
    s->TestClickPart(follow, Block::PartLabel, 0); Pump(100);
    Check(keys::IsDefault(L"view.follow_selection"), "reset the follow shortcut");
    c0 = g_changed;
    // replace the first binding of Zoom in
    Check(s->TestClickPart(L"Zoom in", Block::PartRow), "click the Zoom in row");
    Pump(60);
    Block* zr = s->FindBlock(L"Zoom in");
    Check(zr && zr->capturing, "row switches to 'Press a shortcut...' capture");
    s->TestKeyCombo(VK_CONTROL, true, false, false); Pump(40);
    zr = s->FindBlock(L"Zoom in");
    Check(zr && zr->captureText.find(L"Ctrl+") == 0, "capture shows held modifiers live (Ctrl+...)");
    s->TestKeyCombo(VK_F12, true, true, false); Pump(60);
    Check(KeyIni(L"zoom_in").find(L"Ctrl+Shift+F12") == 0, "Ctrl+Shift+F12 written as the first zoom_in binding");
    Check(keys::Get(L"zoom_in").size() == 2, "zoom_in keeps its second binding");
    Check(g_changed > c0, "rebinding notifies the app");
    // conflict: put the same combo on Zoom out
    s->TestClickPart(L"Zoom out", Block::PartAdd); Pump(60);
    s->TestKeyCombo(VK_F12, true, true, false); Pump(60);
    Block* zo = s->FindBlock(L"Zoom out");
    Check(zo && zo->warn && zo->text.find(L"Zoom in") != std::wstring::npos, "conflict shown inline: also used by Zoom in");
    Check(KeyIni(L"zoom_out").find(L"F12") == std::wstring::npos, "nothing saved before Replace");
    s->TestClickPart(L"Zoom out", Block::PartLabel, 0); Pump(80);   // Replace
    Check(KeyIni(L"zoom_out").find(L"Ctrl+Shift+F12") != std::wstring::npos, "Replace adds it to Zoom out");
    Check(KeyIni(L"zoom_in").find(L"F12") == std::wstring::npos, "...and removes it from Zoom in");
    // conflict + Cancel
    s->TestClickPart(L"Zoom in", Block::PartAdd); Pump(60);
    s->TestKeyCombo(VK_F12, true, true, false); Pump(60);
    s->TestClickPart(L"Zoom in", Block::PartLabel, 1); Pump(60);   // Cancel
    Check(KeyIni(L"zoom_in").find(L"F12") == std::wstring::npos, "conflict Cancel changes nothing");
    // x removes a binding
    s->TestClickPart(L"Mute", Block::PartChipX, 0); Pump(60);
    Check(KeyIni(L"media.mute") == L"none", "x on the only chip -> key.media.mute=none");
    s->TestClickPart(L"Mute", Block::PartAdd); Pump(60);
    s->TestKeyCombo('U', false, false, false); Pump(60);
    Check(KeyIni(L"media.mute") == L"U", "+ then U -> key.media.mute=U");
    // Esc cancels, Backspace removes
    s->TestClickPart(L"Mute", Block::PartRow); Pump(60);
    s->TestKeyCombo(VK_ESCAPE, false, false, false); Pump(60);
    Check(KeyIni(L"media.mute") == L"U" && !s->FindBlock(L"Mute")->capturing, "Esc cancels the capture");
    s->TestClickPart(L"Full screen", Block::PartChip, 0); Pump(60);
    s->TestKeyCombo(VK_BACK, false, false, false); Pump(60);
    Check(KeyIni(L"fullscreen") == L"F11", "Backspace removes the chip being edited (F11 left)");
    // Reset on the row
    s->TestClickPart(L"Full screen", Block::PartLabel, 0); Pump(60);
    Check(Unset(KeyIni(L"fullscreen")) && keys::IsDefault(L"fullscreen"), "row Reset restores the default");
    Check(s->TestClick(L"Changed shortcuts only"), "filter to changed shortcuts"); Pump(100);
    Check(s->FindBlock(L"Mute") && !s->FindBlock(L"Full screen"), "show changed bindings and hide reset rows");
    Check(s->TestClick(L"Changed shortcuts only"), "clear shortcut filter"); Pump(100);
    Check(s->FindBlock(L"Full screen") && s->FindBlock(L"Copy the file"), "all shortcuts are visible again");
    // keyboard: focus a row and press Enter
    s->Select(detail::kSetShortcuts); Pump(60);
    for (int k = 0; k < 5; ++k) s->TestKey(VK_TAB);   // nav -> search -> changed only -> Export -> Import -> first row
    s->TestKey(VK_RETURN); Pump(60);
    int capturing = 0;
    for (auto* t : {L"Close the preview", L"Open in the default app"}) if (Block* b = s->FindBlock(t); b && b->capturing) capturing++;
    Check(capturing == 1, "Enter on a focused row starts the capture");
    s->TestKeyCombo(VK_ESCAPE, false, false, false); Pump(40);
    // search
    for (wchar_t ch : std::wstring(L"mute")) s->TestChar(ch);
    Pump(80);
    Check(s->FindBlock(L"Mute") && !s->FindBlock(L"Zoom in"), "search 'mute' filters the list");
    s->TestKey(VK_ESCAPE); Pump(60);   // clears the search (focus is in it)
    Check(s->FindBlock(L"Zoom in") != nullptr && IsWindow(s->Hwnd()), "Esc in the search box clears it (window stays)");
    // Reset all
    s->TestClick(L"Reset all shortcuts"); Pump(80);
    Check(Unset(KeyIni(L"media.mute")) && Unset(KeyIni(L"zoom_out")) && keys::IsDefault(L"zoom_in"), "Reset all shortcuts");
    // Backup: export, edit the file, import (unknown id, bad syntax, a conflict), undo
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring file = std::wstring(tmp) + L"pluto-keys-test.txt";
    SetEnvironmentVariableW(L"PLUTO_TEST_SHORTCUTS", file.c_str());
    keys::Set(L"close", keys::ParseList(L"Q"));
    std::wstring themeBefore = CfgStr(L"theme", L"x");
    detail::TakeTestLog();
    s->TestClick(L"Export\u2026"); Pump(120);
    std::string txt;
    { FILE* f = _wfopen(file.c_str(), L"rb"); if (f) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) txt.append(b, n); fclose(f); } }
    Check(txt.find("key.close=Q") != std::string::npos && txt.find("changed; default: Space / Esc") != std::string::npos &&
          txt.find("key.media.mute=M") != std::string::npos && txt.find("# Mute") != std::string::npos, "Export writes every action, marks the changed ones");
    { FILE* f = _wfopen(file.c_str(), L"wb"); fputs("[Pluto]\ntheme=light\nkey.close=F9\nkey.bogus=A\nkey.zoom_in=Ctrl+Nonsense\nkey.media.loop=K\n", f); fclose(f); }
    s->TestClick(L"Import\u2026"); Pump(120);
    std::wstring log = detail::TakeTestLog();
    printf("log: %ls\n", log.c_str());
    Check(log.find(L"Imported 2 shortcuts, 1 not recognised, 1 invalid, 1 conflict kept") != std::wstring::npos, "Import result text");
    Check(keys::First(L"close") == L"F9" && keys::First(L"media.loop") == L"K" && keys::IsDefault(L"zoom_in") && CfgStr(L"theme", L"x") == themeBefore, "Import applied, others untouched");
    s->TestClick(L"Undo import"); Pump(120);
    Check(keys::First(L"close") == L"Q" && keys::IsDefault(L"media.loop"), "Undo import restores the previous shortcuts");
    { FILE* f = _wfopen(file.c_str(), L"wb"); fputs("{\"close\": \"Ctrl+W\", \"zoom_in\": [\"Plus\", \"F5\"]}", f); fclose(f); }
    s->TestClick(L"Import\u2026"); Pump(120);
    Check(keys::First(L"close") == L"Ctrl+W" && keys::Text(L"zoom_in") == L"+ / F5", "JSON import");
    keys::ResetAll();
    DeleteFileW(file.c_str());
}

// Settings > General > Appearance: material, accent (Windows / swatches / custom hex), animations - written and live.
static void AppearanceTests(AppWindow* s) {
    {   // Check a file: a reason in a dialog, from a worker thread, for a file that isn't there and for this program
        wchar_t self[MAX_PATH], png[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        GetTempPathW(MAX_PATH, png);
        wcscat_s(png, L"pluto-check-file.png");
        SetEnvironmentVariableW(L"PLUTO_TEST_DIALOG", png);
        const std::wstring files[] = {L"Z:\\not here\\picture.kra", self};
        const wchar_t* says[] = {L"Pluto can't find this file", L"Pluto draws no picture for this type"};
        for (int i = 0; i < 2; ++i) {
            SetEnvironmentVariableW(L"PLUTO_TEST_CHECK", files[i].c_str());
            detail::TakeTestLog();
            s->TestClick(L"Check a file");
            std::wstring log;
            for (int k = 0; k < 60 && log.find(L"check a file:") == log.npos; ++k) { Pump(50); log += detail::TakeTestLog(); }
            Check(log.find(says[i]) != log.npos && s->FindBlock(L"Check a file"), "Check a file: says why");
        }
        Check(GetFileAttributesW(png) != INVALID_FILE_ATTRIBUTES, "Check a file: the answer is a dialog");
        for (auto* v : {L"PLUTO_TEST_DIALOG", L"PLUTO_TEST_CHECK"}) SetEnvironmentVariableW(v, nullptr);
    }
    auto same = [](D2D1_COLOR_F a, D2D1_COLOR_F b) { return std::fabs(a.r - b.r) + std::fabs(a.g - b.g) + std::fabs(a.b - b.b) < 0.02f; };
    Check(s->FindBlock(L"Transparency effects") && !s->FindBlock(L"Window material") && s->FindBlock(L"Use the Windows accent colour") && s->FindBlock(L"Animations"), "Appearance: transparency, accent, animations rows");
    Check(!s->FindBlock(L"Transparency") && !s->FindBlock(L"Window style"), "2.3: no Glass style, no Transparency slider");
    Check(!s->FindBlock(L"Accent colour"), "swatches hidden while the Windows accent is followed");
    Check(same(s->GetTheme().accent, ui::AccentFor(false)), "accent = the Windows accent (light shade rules)");
    s->TestClick(L"Transparency effects"); Pump(200);
    Check(Ini(L"style") == L"solid" && s->GetTheme().backdrop == 0, "style=solid written, solid window");
    Check(ui::BackdropFor(ui::WindowRole::Main) == 0 && ui::BackdropFor(ui::WindowRole::Transient) == 0 && ui::MaterialReason() == L"Transparency effects are off in Pluto",
          "Off: no material for any role, and says why");
    s->TestClick(L"Transparency effects"); Pump(200);
    Check(Ini(L"style") == L"mica" && s->GetTheme().backdrop == ui::BackdropFor(ui::WindowRole::Main), "style=mica written (on)");
    // The one material policy (DESIGN.md "Materials"): Mica for long-lived windows, solid dialogs, Acrylic only for transient popups.
    int mainM = ui::BackdropFor(ui::WindowRole::Main), toolM = ui::BackdropFor(ui::WindowRole::Tool);
    int dlgM = ui::BackdropFor(ui::WindowRole::Dialog), trM = ui::BackdropFor(ui::WindowRole::Transient);
    Check((mainM == ui::kMica || (mainM == 0 && !ui::MaterialReason().empty())) && toolM == mainM, "Main / Tool: Mica (or solid with a reason)");
    Check(dlgM == 0, "Dialog: always solid");
    Check(trM == 0 || trM == ui::kAcrylic, "Transient: Desktop Acrylic or solid, never Mica");
    Check(mainM != ui::kAcrylic && toolM != ui::kAcrylic, "no Acrylic on long-lived windows");
    {
        Microsoft::WRL::ComPtr<IDWriteFactory> dwf;
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwf.GetAddressOf()));
        Theme d = ui::MakeTheme(true, dwf.Get(), ui::WindowRole::Dialog);
        Check(d.backdrop == 0 && d.page.a > 0.99f, "dialog theme: opaque page");
        for (bool dark : {false, true}) {
            Theme popup = ui::MakeTheme(dark, dwf.Get(), ui::WindowRole::Transient);
            Theme solid = ui::MakeTheme(dark, dwf.Get());
            auto c = popup.flyout;
            Check(c.r == solid.flyout.r && c.g == solid.flyout.g && c.b == solid.flyout.b &&
                  (popup.backdrop ? c.a >= .85f && c.a < 1.f : c.a == 1.f),
                  dark ? "dark menu tint over Acrylic or solid fallback" : "light menu tint over Acrylic or solid fallback");
        }
        Theme m = ui::MakeTheme(true, dwf.Get(), ui::WindowRole::Main);
        Check(!m.backdrop || m.page.a < 0.01f, "main theme on Mica: page clear so the material shows");
    }
    { SetEnvironmentVariableW(L"PLUTO_LOOK_STYLE", L"glass"); Check(ui::Look().style == ui::Style::Auto, "an old style=glass reads as Automatic"); SetEnvironmentVariableW(L"PLUTO_LOOK_STYLE", nullptr); }
    s->TestClick(L"Use the Windows accent colour"); Pump(120);
    Check(Ini(L"accent.windows") == L"0" && s->FindBlock(L"Accent colour") != nullptr, "accent.windows=0 written, swatches shown");
    s->TestClick(L"Green"); Pump(120);
    Check(Ini(L"accent") == L"#0F7B0F" && same(s->GetTheme().accent, D2D1::ColorF(0x0F7B0F)), "swatch Green -> accent=#0F7B0F, live");
    Block* sw = s->FindBlock(L"Accent colour");
    Check(sw && sw->sel == 6, "the chosen swatch is marked");
    s->TestClick(L"Custom colour, like #3A86FF"); Pump(50);
    for (wchar_t ch : std::wstring(L"#FFD000")) s->TestChar(ch);
    Pump(80);
    UINT32 rgb = 0;
    Check(Ini(L"accent") == L"#FFD000", "custom hex -> accent=#FFD000");
    D2D1_COLOR_F a = s->GetTheme().accent;
    float l = 0.2126f * a.r + 0.7152f * a.g + 0.0722f * a.b;   // rough: a yellow must have been darkened for white text
    Check(l < 0.55f && ui::ParseHexColor(L"ffd000", &rgb) && rgb == 0xFFD000, "a light custom colour is darkened so white text reads (light theme)");
    sw = s->FindBlock(L"Accent colour");
    Check(sw && sw->sel == -1, "no swatch marked for a custom colour");
    s->TestClick(L"Use the Windows accent colour"); Pump(120);
    Check(Ini(L"accent.windows") == L"1" && !s->FindBlock(L"Accent colour"), "back to the Windows accent");
    SetMenuTestChoice(L"Off"); s->TestClick(L"Animations"); Pump(50);
    Check(Ini(L"animations") == L"off" && !ui::AnimationsEnabled(), "animations=off: AnimationsEnabled() false");
    ui::Anim an; an.Set(1.f);
    Check(!an.Running() && an.Value() == 1.f, "animations off: an Anim jumps");
    SetMenuTestChoice(L"On"); s->TestClick(L"Animations"); Pump(50);
    Check(Ini(L"animations") == L"on" && ui::AnimationsEnabled(), "animations=on");
    SetMenuTestChoice(L"Match Windows"); s->TestClick(L"Animations"); Pump(50);
    Check(Ini(L"animations") == L"auto", "animations=auto");
}

// a switch glides, also when its page is rebuilt around it, changes its setting once per press and stops asking for frames.
static void ToggleMotionTests(AppWindow* s, const std::wstring& shots = {}) {
    CfgSet(L"animations", L"on");
    s->Select(detail::kSetGeneral); Pump(400);
    auto knob = [&](const wchar_t* t) { Block* b = s->FindBlock(t); return b ? b->toggle.knob.Value() : -1.f; };
    auto shot = [&](const wchar_t* n) { if (!shots.empty()) s->SavePng(shots + L"\\switch-" + n + L".png"); };
    for (const wchar_t* t : {L"Follow Explorer selection", L"Use the Windows accent colour"}) {   // the second rebuilds its page
        printf("  %ls\n", t);
        if (!shots.empty()) { if (Block* b = s->FindBlock(t)) s->ScrollTo(b->card.top - 60, false); Pump(100); }
        const float from = knob(t), to = 1 - from;
        int c0 = g_changed;
        double t0 = NowMs();
        s->TestClick(t);
        printf("  click took %.0f ms, at %.2f\n", NowMs() - t0, knob(t));
        std::vector<float> v;
        float last = from;
        bool oneWay = true, rebuilt = false;
        Block* first = s->FindBlock(t);
        while (NowMs() - t0 < 400) {
            // Sample immediately after the click and between messages. Draining the
            // entire queue can miss most of a 150 ms transition on a busy system.
            float k = knob(t);
            rebuilt |= s->FindBlock(t) != first;
            oneWay &= to > from ? k >= last - 0.001f : k <= last + 0.001f;
            if (k != last) v.push_back(k);
            last = k;
            MSG m;
            if (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            } else {
                MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
        }
        int mid = 0;
        for (float k : v) mid += k > 0.02f && k < 0.98f;
        Check(mid >= 3 && oneWay && last == to, Format(L"switch: glides from %.0f to %.0f (%d frames in between%s)", from, to, mid, rebuilt ? L", page rebuilt" : L""));
        Check(g_changed == c0 + 1, "switch: one settings change per press");
        Pump(120);
        Check(!s->FramesRunning(), "switch: no frames asked for once it has arrived");
        s->TestClick(t); Pump(45);
        const double turn = NowMs();
        const float a = knob(t);
        s->TestClick(t);
        const float b = knob(t);
        // The knob keeps moving while the click runs (the second switch rebuilds its page): allow what it covers in that time.
        const float way = 0.05f + 3.f * float((NowMs() - turn) / ui::Tok::DurToggle);
        shot(L"mid");
        Check(std::fabs(a - b) < std::min(way, 0.8f) && b > 0 && b < 1, Format(L"switch: turned round halfway it goes on from there (%.2f, %.2f)", a, b));
        Pump(400);
        Check(knob(t) == to, "switch: and ends where the last press said");
        s->TestClick(t); Pump(400);
    }
    shot(L"end");
    CfgSet(L"animations", L"off");
    s->TestClick(L"Follow Explorer selection");
    const float now = knob(L"Follow Explorer selection");
    Check(now == 0.f || now == 1.f, "switch: animations off - there at once");
    s->TestClick(L"Follow Explorer selection"); Pump(100);
    const bool was = CfgBool(L"follow_selection", true);
    while (s->FocusIndex() < 0) s->TestKey(VK_TAB);
    for (int i = 0; i < 60 && !(s->FindBlock(L"Follow Explorer selection") && s->FocusIndex() == s->FocusIndexOf(L"Follow Explorer selection")); ++i) s->TestKey(VK_TAB);
    SendMessageW(s->Hwnd(), WM_KEYDOWN, VK_SPACE, 1);
    for (int i = 0; i < 5; ++i) SendMessageW(s->Hwnd(), WM_KEYDOWN, VK_SPACE, 1 | (1 << 30));
    Pump(60);
    Check(CfgBool(L"follow_selection", true) != was, "switch: Space held down changes it once");
    CfgSet(L"follow_selection", was ? L"1" : L"0");
    CfgSet(L"animations", L"auto");
    s->Select(detail::kSetGeneral); Pump(100);
}

// Export settings. The file itself is covered by src/core/tools/prefs_test.cpp.
static void ExportSettingsTests(AppWindow* s, const std::wstring& shots = {}) {
    std::map<std::wstring, int> cats;
    for (auto& p : Prefs()) if (p.key.rfind(L"type_", 0) == 0) ++cats[p.key];
    bool same = cats.size() == detail::FileCategories().size();
    for (auto& c : detail::FileCategories()) same &= cats.count(CategoryKey(c.name.c_str())) == 1;
    Check(same, "export: the list has every File types switch");
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring file = Format(L"%spluto-settings-test-%lu.ini", tmp, GetCurrentProcessId());
    auto text = [&] { std::string t; if (FILE* f = _wfopen(file.c_str(), L"rb")) { char b[8192]; t.assign(b, fread(b, 1, sizeof b, f)); fclose(f); } return t; };
    s->Select(detail::kSetGeneral); Pump(80);
    Check(s->FindBlock(L"Export settings") && s->FindBlock(L"Export settings")->text.find(L"Shortcuts are exported separately") != std::wstring::npos, "export: General says shortcuts are separate");
    SetEnvironmentVariableW(L"PLUTO_TEST_SETTINGS_FILE", nullptr);
    detail::TakeTestLog();
    s->TestClick(L"Export settings"); Pump(80);
    Check(detail::TakeTestLog().find(L"settings export") == std::wstring::npos && text().empty(), "export: cancelled - no file, no message");
    SetEnvironmentVariableW(L"PLUTO_TEST_SETTINGS_FILE", file.c_str());
    keys::Set(L"close", keys::ParseList(L"Q"));
    const bool was = CfgBool(L"follow_selection", true);
    s->TestClick(L"Follow Explorer selection"); Pump(50);
    s->TestClick(L"Export settings"); Pump(120);
    const std::string t = text();
    Check(t.find(was ? "\r\nfollow_selection=0\r\n" : "\r\nfollow_selection=1\r\n") != std::string::npos, "export: a switch flipped a moment ago is in the file");
    Check(!t.empty() && t.find("key.") == std::string::npos && t.find("close") == std::string::npos, "export: a changed shortcut is not");
    Block* m = s->FindBlock(L"Exported your settings to " + file);
    Check(m != nullptr, "export: says where the file is");
    if (!shots.empty()) { if (m) s->ScrollTo(m->card.top - 300, false); Pump(250); s->SavePng(shots + L"\\export.png"); }
    s->TestClick(L"Follow Explorer selection"); Pump(50);
    s->TestClick(L"Export shortcuts"); Pump(80);
    Check(s->CurrentPage() == detail::kSetShortcuts, "export: the link opens Shortcuts");
    keys::ResetAll();
    DeleteFileW(file.c_str());
    s->Select(detail::kSetGeneral); Pump(50);
    Check(!s->FindBlock(L"Exported your settings to " + file), "export: the message goes when the page is left");
}

static void SupportSettingsTests(AppWindow* s,const std::wstring& shots={}) {
    auto ready=[&](const wchar_t* name) {
        bool ok=WaitFor([&]{ auto* b=s->FindBlock(name); return b && b->enabled; },5000);
        Pump(100);
        return ok;
    };
    auto snap=[&](const wchar_t* name) {
        if (shots.empty()) return;
        s->ScrollTo(0,false); Pump(230);
        Check(s->SavePng(shots+L"\\"+name+L".png"),"settings capture");
    };
    auto show=[&](const wchar_t* name){ return s->FindBlock(name)!=nullptr; };
    auto text=[&](const wchar_t* name){ Block* b=s->FindBlock(name); return b?b->text:std::wstring{}; };
    s->Select(detail::kSetDeps);
    Check(ready(L"FFmpeg") && show(L"libmpv") && show(L"PDFium") && show(L"Windows tar"),"local component inventory");
    Check(!show(L"Explorer right-click menu"),"retired menu is not a dependency");
    Check(!show(L"Check now") && !show(L"Check automatically") && !show(L"Notify me") &&
          !show(L"How often") && !show(L"Update") && !show(L"Install with winget") &&
          !s->NavItems()[detail::kSetDeps].dot,"no update controls or badge");
    Check(show(L"Reinstall components") && s->TestClick(L"Refresh"),"legacy install has instructions and re-check");
    Pump(250);
    snap(L"legacy");
    s->Select(detail::kSetLogs);
    Check(ready(L"Support report") && !show(L"Copy report"),"review required before copy");
    auto* area = s->FindBlock(L"Problem area");
    auto* privacy = s->FindBlock(L"Include paths and log text");
    auto* review = s->FindBlock(L"Support report");
    Check(area && privacy && review && area->y < privacy->y && privacy->y < review->y,
          "diagnostics: scope and privacy precede review");
    snap(L"diagnostics");
    SetMenuTestChoice(L"Debug"); s->TestClick(L"Log detail"); Pump(130);
    Check(CfgInt(L"log_level",0)==2,"debug detail enabled");
    SetMenuTestChoice(L"Normal"); s->TestClick(L"Log detail"); Pump(90);
    s->TestClick(L"Record activity"); Pump(100);
    Check(!CfgBool(L"log",true) && show(L"Log detail") && !s->FindBlock(L"Log detail")->enabled,"recording off disables detail");
    s->TestClick(L"Record activity"); Pump(100);
    Check(CfgBool(L"log",false),"recording restored");
    s->TestClick(L"Support report");
    Check(ready(L"Copy report") && show(L"Personal paths hidden"),"default report ready");
    snap(L"report");
    std::wstring expected;
    for (auto title:{L"System",L"Recent activity · All features",L"Crash history",L"Component files"}) {
        if (!expected.empty()) expected+=L"\r\n\r\n";
        expected+=std::wstring(title)+L"\r\n"+text(title);
    }
    detail::TakeTestLog();
    s->TestClick(L"Copy report");
    Check(detail::TakeTestLog()==L"clipboard: "+expected && expected.find(L"TestAccount")==expected.npos &&
          expected.find(L":\\")==expected.npos && !show(L"Private paths"),"copy equals reviewed text with no private paths");
    if (!shots.empty()) {
        Check(expected.find(L"0xC0000005")!=expected.npos && expected.find(L"Pluto.exe + 0x0066EBC7")!=expected.npos &&
              expected.find(L"Quick Edit · 1 error")!=expected.npos,"crash code, offset and scoped error count");
    }
    s->TestClick(L"Back"); Pump(120);
    SetMenuTestChoice(L"Quick Edit"); s->TestClick(L"Problem area"); Pump(80);
    s->TestClick(L"Include paths and log text"); Pump(80);
    s->TestClick(L"Support report");
    Check(ready(L"Private paths") && show(L"Contains private details"),"explicit private report");
    if (!shots.empty()) Check(text(L"edit.log").find(L"TestAccount")!=std::wstring::npos &&
        !show(L"worker.log") && show(L"Recent activity · Quick Edit"),"raw messages only from selected log");
    s->TestKeyCombo(VK_ESCAPE,false,false,false); Pump(130);
    auto hidden=[&]{ auto* b=s->FindBlock(L"Include paths and log text"); return b && !b->toggle.on && !show(L"Copy report"); };
    Check(hidden(),"Escape clears private mode");
    if (!shots.empty()) {
        s->TestClick(L"Original crash report"); Pump(130);
        Check(show(L"Contains private details") && text(L"Original crash report").find(L"TestAccount")!=std::wstring::npos,
              "original crash text has separate privacy warning");
        s->TestClick(L"Back"); Pump(100);
        detail::TakeTestLog();
        s->TestClick(L"Old logs"); Pump(150);
        auto log=detail::TakeTestLog();
        Check(log.find(L"pluto.1.log")!=log.npos && log.find(L"edit.log")==log.npos,"old log cleanup spares active logs");
        s->TestClick(L"Crash files"); Pump(150);
        log=detail::TakeTestLog();
        Check(log.find(L"confirm")!=log.npos && log.find(L".txt")!=log.npos && log.find(L".dmp")!=log.npos,"crash cleanup asks first");
    }
    s->TestClick(L"Include paths and log text"); Pump(100);
    s->TestClick(L"Support report"); s->Select(detail::kSetGeneral); s->Select(detail::kSetLogs);
    Check(ready(L"Support report") && hidden(),"leaving discards in-flight private report");
    if (shots.empty()) return;
    auto dir=ExeDir(), source=dir+L"\\diagnostic-fixtures\\source.exe";
    if (!detail::AppWindowTestMode() || !detail::IsDevBuild(source) || !setup::PlainOwnedFile(source)) {
        Check(false,"run test-support.ps1 in a private build folder"); return;
    }
    std::vector<std::wstring> files{L"Pluto.exe",L"libmpv-2.dll",L"pdfium.dll",L"ffmpeg.exe",L"ffprobe.exe",
        L"PlutoHook32.dll",L"PlutoHook32.exe",L"PlutoHook64.dll",L"PlutoThumbs64.dll"};
    Check(setup::repair::Record(dir,source,files),"write repair receipt");
    files.emplace_back(setup::repair::kRecord);
    Check(setup::WriteInstallManifest(dir+L"\\"+setup::kInstallManifest,dir,files),"record in install manifest");
    Check(components::Repair(source).starts_with(L"Test package matched"),"exact source accepted without launch");
    Check(components::Repair(dir+L"\\Pluto.exe").find(L"doesn’t match")!=std::wstring::npos,"different package refused");
    s->Select(detail::kSetDeps);
    Check(ready(L"Verify files") && s->TestClick(L"Verify files"),"receipt enables verification");
    Pump(300);
    auto verified=[&]{ auto b=s->FindBlock(L"FFmpeg"); return b && b->status==L"Verified"; };
    Check(verified(),"matching files verified");
    snap(L"components");
    CfgSet(L"theme",L"light"); s->ReTheme(); Pump(250);
    snap(L"components-light");
    s->Select(detail::kSetLogs);
    Check(ready(L"Support report"),"light diagnostics ready");
    snap(L"diagnostics-light");
}

// filling gaps, replacing everything, one group at a time. Reads the registry for the numbers, writes only the harness' pluto.ini.
static void ThumbnailSettingsTests(AppWindow* s, const std::wstring& shots = {}) {
    auto shot = [&](const wchar_t* name) {
        if (shots.empty()) return;
        s->ScrollTo(260, false); Pump(250);
        s->SavePng(shots + L"\\thumbs-" + name + L".png");
    };
    s->Select(detail::kSetGeneral); Pump(300);
    detail::TakeTestLog();
    Check(s->FindBlock(L"Thumbnail preferences") && s->FindBlock(L"Check a file") && !s->FindBlock(L"Photos and pictures"),
          "thumbnails: general opens with a compact summary and a file check");
    s->TestClick(L"Thumbnail preferences"); Pump(100);
    Check(s->FindBlock(L"Photos and pictures") != nullptr, "thumbnails: groups expand on demand");
    shot(L"fill");
    auto always = [] {
        int n = 0;
        for (auto& g : thumbs::Groups()) n += Ini((std::wstring(g.key) + L".always").c_str()) == L"1";
        return n;
    };
    const int groups = int(thumbs::Groups().size());
    Check(always() == 0, "thumbnails: a new pluto.ini only fills gaps");
    if (!shots.empty()) SetEnvironmentVariableW(L"PLUTO_TEST_DIALOG", (shots + L"\\thumbs-confirm.png").c_str());
    s->TestClick(L"Use Pluto for all supported types"); Pump(120);
    SetEnvironmentVariableW(L"PLUTO_TEST_DIALOG", nullptr);
    Check(always() == groups, "thumbnails: 'Use Pluto for all supported types' sets every group");
    Check(detail::TakeTestLog().find(L"Use Pluto for these thumbnails?") != std::wstring::npos, "thumbnails: asks first, with the providers it replaces");
    shot(L"always");
    SetMenuTestChoice(L"Off"); s->TestClick(L"Music covers"); Pump(80);
    Check(Ini(L"thumbs_music") == L"0" && Ini(L"thumbs_music.always") == L"0" && always() == groups - 1, "thumbnails: one group off, the others stay");
    s->TestClick(L"Use Pluto for all supported types"); Pump(80);   // off again? one group was off, so this turns all on
    Check(always() == groups && Ini(L"thumbs_music") == L"1", "thumbnails: the switch is off while a group differs, and turns all on");
    s->TestClick(L"Use Pluto for all supported types"); Pump(80);
    Check(always() == 0 && Ini(L"thumbs_photos") == L"1", "thumbnails: switching it off goes back to filling gaps");
    SetMenuTestChoice(L"Always use Pluto"); s->TestClick(L"Photos and pictures"); Pump(80);
    Check(Ini(L"thumbs_photos.always") == L"1" && always() == 1, "thumbnails: one group always uses Pluto");
    s->TestClick(L"Thumbnail preferences"); Pump(100);
    Check(!s->FindBlock(L"Photos and pictures") && always() == 1, "thumbnails: folding groups preserves overrides");
    s->Select(detail::kSetTypes); Pump(100);
    s->TestClick(L"File Explorer thumbnails"); Pump(120);
    Check(s->CurrentPage() == detail::kSetGeneral && s->FindBlock(L"Photos and pictures") && always() == 1,
          "thumbnails: File types opens group choices without changing them");
    SetMenuTestChoice(L"Fill missing"); s->TestClick(L"Photos and pictures"); Pump(80);
    Check(always() == 0, "thumbnails: and back");
    s->TestClick(L"Thumbnails for more file types"); Pump(80);
    Check(Ini(L"thumbs") == L"0" && !s->FindBlock(L"Use Pluto for all supported types") && !s->FindBlock(L"Photos and pictures"), "thumbnails: all off hides the groups");
    s->TestClick(L"Thumbnails for more file types"); Pump(80);
    Check(s->FindBlock(L"Photos and pictures") != nullptr, "thumbnails: and shows them again");
}

// the badge follows the version that runs, never the newest entry.
static void ChangelogTests(AppWindow* s, const std::wstring& shots = {}) {
    auto badges = [&] {
        std::wstring v;
        for (auto& e : Changelog())
            if (Block* b = s->FindBlock(e.version); b && !b->status.empty()) v += std::wstring(e.version) + L"=" + b->status + L";";
        return v;
    };
    const std::wstring newest = Changelog().front().version, before = Changelog().size() > 1 ? Changelog()[1].version : L"";
    struct Case { const wchar_t* name; std::wstring version, expect; };
    const Case cases[] = {
        {L"matching", newest, newest + L"=Installed version;"},
        {L"matching-file-version", newest + L".0", newest + L"=Installed version;"},
        {L"older", before, before + L"=Installed version;"},
        {L"not-in-the-list", L"99.1.0", L""},
        {L"unknown", L"unknown", L""},
        {L"test-build", newest + L"-test", L""},
    };
    for (auto& c : cases) {
        if (c.version.empty()) continue;   // the first release has nothing older
        SetEnvironmentVariableW(L"PLUTO_TEST_VERSION", c.version.c_str());
        s->Select(detail::kSetNew, false); Pump(30);
        Check(badges() == c.expect, std::wstring(L"Changelog badge: ") + c.name);
        if (shots.empty() || (c.name != std::wstring(L"older") && c.name != std::wstring(L"unknown"))) continue;
        Pump(350);
        Check(s->SavePng(shots + L"\\changelog-" + c.name + L"-" + CfgStr(L"theme", L"dark") + L".png"), "changelog picture");
    }
    SetEnvironmentVariableW(L"PLUTO_TEST_VERSION", nullptr);
    s->Select(detail::kSetNew, false);
    bool named = false;
    for (const auto& n : s->NavItems()) named |= n.text == L"Changelog";
    Check(named && s->FindBlock(Changelog().back().version), "the page is called Changelog and lists every version");
    if (!shots.empty()) { s->Select(detail::kSetAbout, false); Pump(350); Check(s->SavePng(shots + L"\\about-" + CfgStr(L"theme", L"dark") + L".png"), "About picture"); }
}

// Settings > About: the update card in each state, the links and the even buttons. Nothing goes online in test mode.
static void AboutTests(AppWindow* s, const std::wstring& shots = {}) {
    using update::Step;
    auto show = [&](update::State st, const wchar_t* name) {
        update::SetForTest(st);
        Pump(60);
        s->Select(detail::kSetAbout, false); Pump(60);
        if (!shots.empty()) { Pump(400); Check(s->SavePng(shots + L"\\about-" + name + L"-" + CfgStr(L"theme", L"dark") + L".png"), std::wstring(L"About picture: ") + name); }
    };
    auto does = [&](const std::wstring& title, const wchar_t* want) {
        detail::TakeTestLog();
        s->TestClick(title); Pump(60);
        const std::wstring log = detail::TakeTestLog();
        Check(log.find(want) != std::wstring::npos, L"About: " + title + L" -> " + want);
    };
    auto dot = [&] { return s->NavItems()[detail::kSetAbout].dot; };
    SYSTEMTIME now;
    GetLocalTime(&now);
    CfgSet(L"update.last", Format(L"%04u-%02u-%02u 14:05", now.wYear, now.wMonth, now.wDay));

    show({}, L"current");
    Block* b = s->FindBlock(L"No update found at last check");
    Check(b && b->text.find(L"Last checked today at ") == 0 && !dot(), "About: up to date, checked today, no dot");
    does(L"No update found at last check", L"update: check");
    does(L"Pluto", L"open url: https://buymeacoffee.com/suraj.az");
    does(L"Pluto on GitHub", L"open url: https://github.com/Suraj-az/Pluto");
    does(L"Report a problem", L"open url: https://github.com/Suraj-az/Pluto/issues/new/choose");
    auto width = [&](const wchar_t* title) { Block* x = s->FindBlock(title); return x ? x->ctlRect.right - x->ctlRect.left : 0.f; };
    Check(width(L"No update found at last check") > 100 && width(L"No update found at last check") == width(L"Version " GLIMPSE_VERSION_WSTR) &&
          width(L"Guide") == width(L"Welcome tour") && width(L"Log folder") == width(L"Reset all settings"), "About: the buttons of a card are equally wide");
    s->TestClick(L"Changelog for " GLIMPSE_VERSION_WSTR); Pump(60);
    Check(s->CurrentPage() == detail::kSetNew, "About: Changelog opens the page");
    s->Select(detail::kSetAbout); Pump(60);
    const bool was = CfgBool(L"update.auto", true);
    s->TestClick(L"Check for updates automatically"); Pump(60);
    Check(was && !CfgBool(L"update.auto", true), "About: automatic checks can be switched off");
    s->TestClick(L"Check for updates automatically"); Pump(60);

    update::State st;
    st.version = L"1.10.0"; st.size = 80740352;
    show(st, L"available");
    b = s->FindBlock(L"Pluto 1.10.0 is available");
    Check(b && b->accent && b->text.find(L"77 MB.") == 0 && dot() && !s->FindBlock(L"Guide")->accent, "About: an update is offered, with size and dot");
    does(L"Pluto 1.10.0 is available", L"update: install");
    does(L"Changelog for 1.10.0", L"open url: https://github.com/Suraj-az/Pluto/releases/tag/v1.10.0");
    st.step = Step::Downloading; st.updating = true; st.done = st.size / 2;
    show(st, L"downloading");
    b = s->FindBlock(L"Downloading Pluto 1.10.0");
    Check(b && b->progress > 0.49f && b->progress < 0.51f && b->text == L"39 of 77 MB", "About: download progress");
    st.done = st.size;
    update::SetForTest(st); Pump(80);
    Check(b && b == s->FindBlock(L"Downloading Pluto 1.10.0") && b->progress == 1.f, "About: progress moves without a new page");
    does(L"Downloading Pluto 1.10.0", L"update: cancel");
    st.step = Step::Installing;
    show(st, L"installing");
    Check(s->FindBlock(L"Installing Pluto 1.10.0") != nullptr, "About: installing");
    st.step = Step::Idle; st.error = L"The download didn\u2019t finish. Check your internet connection and try again.";
    show(st, L"failed");
    does(L"Couldn\u2019t update Pluto", L"update: install");
    st = {}; st.error = L"Couldn\u2019t reach GitHub. Check your internet connection and try again.";
    show(st, L"offline");
    does(L"Couldn\u2019t check for updates", L"update: check");
    update::SetForTest({}); Pump(60);
}

// The description of a release: only an untouched one with the right signature counts.
static void UpdateFormatTests() {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE k = nullptr;
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0);
    BCryptGenerateKeyPair(alg, &k, 256, 0);
    BCryptFinalizeKeyPair(k, 0);
    unsigned char blob[8 + 64];
    ULONG n = 0;
    BCryptExportKey(k, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &n, 0);
    auto hex = [](const unsigned char* p, size_t c) { std::string s; char b[3]; for (size_t i = 0; i < c; ++i) { sprintf_s(b, "%02x", p[i]); s += b; } return s; };
    const std::string key = hex(blob + 8, 64);
    auto sign = [&](const std::string& body) {
        fetch::Sha256 sha;
        unsigned char h[32], sig[64];
        sha.Add(body.data(), body.size());
        sha.Finish(h);
        BCryptSignHash(k, nullptr, h, 32, sig, 64, &n, 0);
        return body + "signature " + hex(sig, 64) + "\n";
    };
    auto body = [](const char* version, const char* size) {
        return std::string("pluto-update 1\nversion ") + version + "\nsize " + size + "\nsha256 " + std::string(64, 'a') + "\n";
    };
    appupdate::Release r;
    const std::string good = sign(body("1.2.0", "80740352"));
    Check(appupdate::Read(good, key, r) && r.version == L"1.2.0" && r.size == 80740352 && r.File() == L"PlutoSetup-1.2.0.exe", "update: a signed description is read");
    auto no = [&](const std::string& text, const char* what) { Check(!appupdate::Read(text, key, r), what); };
    std::string s = good;
    s[s.find("1.2.0")] = '9';                        no(s, "update: a changed version is refused");
    s = good; s[s.size() - 3] ^= 1;                  no(s, "update: a changed signature is refused");
    s = good; s.insert(s.find("size"), "note hi\n"); no(s, "update: an extra line is refused");
    no(good + "x\n", "update: text after the signature is refused");
    no(good.substr(0, good.size() - 1), "update: a cut description is refused");
    no("", "update: an empty answer is refused");
    no("<!DOCTYPE html><html>\n", "update: a web page is refused");
    no(body("1.2.0", "80740352") + "signature " + std::string(128, '0') + "\n", "update: a signature of zeros is refused");
    no(sign(body("1.2", "80740352")), "update: a version of two numbers is refused, also when signed");
    no(sign(body("1.2.0\\..", "80740352")), "update: a version that isn't one is refused, also when signed");
    no(sign(body("1.2.0", "0")), "update: no size is refused");
    Check(!appupdate::Read(good, std::string(128, '1'), r) && !appupdate::Read(good, "", r), "update: another key or none is refused");
    Check(appupdate::Compare(L"1.10.0", L"1.9.9") > 0 && appupdate::Compare(L"1.0.0", L"1.0.0") == 0 && appupdate::Compare(L"0.9.0", L"1.0.0") < 0 &&
          appupdate::Compare(L"nonsense", L"1.0.0") < 0, "update: versions compare as numbers");
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(alg, 0);
}

// Native Office reading is independent of installed handlers.
static void OfficeDefaultTests(AppWindow* s) {
    const auto cats = detail::FileCategories();
    Check(!cats.empty() && cats.back().name == L"Office", "File types: Office comes last");
    bool rest = true;
    for (auto& c : cats) if (c.name != L"Office") rest &= CategoryOn(c.name.c_str());
    Check(CategoryOn(L"Office") && rest, "File types: native Office starts enabled");
    auto file = [](const wchar_t* ext) { FileInfo f; f.name = std::wstring(L"a.") + ext; f.path = L"C:\\" + f.name; f.ext = ext; f.attrs = FILE_ATTRIBUTE_NORMAL; f.size = 1000; return f; };
    auto names = [](const FileInfo& f) { std::wstring n; for (auto* d : FindPreviewers(f)) n += std::wstring(d->name) + L" "; return n; };
    Check(names(file(L"docx")).find(L"files.word") == 0 && names(file(L"docx")).find(L"files.handler") == std::wstring::npos,
          "Native reading does not invoke installed handlers by default");
    s->Select(detail::kSetTypes); Pump(60);
    s->TestClick(L"Office"); Pump(60);
    for (auto* e : {L"docx", L"doc", L"rtf", L"xlsx", L"xls", L"pptx", L"odt", L"eml", L"msg", L"vcf"}) {
        const std::wstring n = names(file(e));
        Check(n.find(L"files.word") == std::wstring::npos && n.find(L"files.sheet") == std::wstring::npos && n.find(L"files.slides") == std::wstring::npos && n.find(L"files.handler") == std::wstring::npos && n.find(L"docs.") == std::wstring::npos &&
              n.find(L"files.message") == std::wstring::npos && n.find(L"image.saved") == std::wstring::npos && n.find(L"info") != std::wstring::npos, std::wstring(L"Office off: only the details card for ") + e);
    }
    Check(!SwitchedOff(file(L"pdf")) && !SwitchedOff(file(L"txt")) && names(file(L"pdf")).find(L"docs.pdf") == 0, "Office off: other documents stay as they are");
    s->Select(detail::kSetTypes); Pump(60);
    s->TestClick(L"Office"); Pump(60);
    Check(CategoryOn(L"Office") && names(file(L"docx")).find(L"files.word") != std::wstring::npos, "Office on: documents are previewed");
    Check(names(file(L"rtf")).find(L"files.message") == 0 && names(file(L"doc")).find(L"files.word97") == 0 && names(file(L"doc")).find(L"image.saved_office") != std::wstring::npos && names(file(L"ppt")).find(L"files.slides") == 0 && names(file(L"eml")).find(L"files.handler") == std::wstring::npos,
          "Office on: rich text and old documents are read, their saved picture stays the way out, no handler runs");
    Check(!CfgBool(L"office.handlers", false), "Toggling Office does not enable external handlers");
}

static int SelfTest() {
    CfgSet(L"theme", L"dark");
    int c0;
    OpenSettings();
    AppWindow* s = detail::SettingsWindow();
    Check(s && IsWindow(s->Hwnd()), "Settings window opens");
    if (!s) return 1;
    Pump(200);
    OpenSettings();
    Check(detail::SettingsWindow() == s, "second OpenSettings reuses the window (single instance)");

    Check(!s->FindBlock(L"Pluto in the right-click menu") && s->FindBlock(L"File Explorer thumbnails"),"only thumbnail settings remain for Explorer");
    // General
    c0 = g_changed;
    SetMenuTestChoice(L"Light");
    Check(s->TestClick(L"Theme"), "click Theme dropdown");
    Pump(100);
    Check(Ini(L"theme") == L"light", "theme=light written");
    Check(g_changed == c0 + 1, "kCmdSettingsChanged posted after theme change");
    Check(!s->GetTheme().dark, "Settings window re-themed to light live");
    AppearanceTests(s);
    SetMenuTestChoice(L"Ctrl+Space");
    s->TestClick(L"Preview key"); Pump(50);
    Check(Ini(L"trigger") == L"ctrlspace", "trigger=ctrlspace written");
    s->TestClick(L"Follow Explorer selection"); Pump(50);
    Check(Ini(L"follow_selection") == L"0", "follow_selection=0 written (toggle off)");
    s->TestClick(L"Follow Explorer selection"); Pump(50);
    Check(Ini(L"follow_selection") == L"1", "follow_selection=1 written (toggle on again)");
    s->TestClick(L"Start with Windows"); Pump(50);
    Check(Ini(L"autostart") == L"0", "autostart=0 written");

    ThumbnailSettingsTests(s);
    ToggleMotionTests(s);
    ExportSettingsTests(s);

    // Preview window
    s->Select(detail::kSetPreview); Pump(50);
    s->TestClick(L"Remember window size"); Pump(50);
    Check(Ini(L"keep_size") == L"1", "keep_size=1 written");
    s->TestClick(L"Open videos in full screen"); Pump(50);
    Check(Ini(L"fullscreen_video") == L"1", "fullscreen_video=1 written");
    s->TestClick(L"Show file details in the title bar"); Pump(50);
    Check(Ini(L"title_details") == L"0", "title_details=0 written");

    // Video & audio
    s->Select(detail::kSetVideo); Pump(50);
    s->TestClick(L"Default volume", 30); Pump(50);
    Check(Ini(L"volume") == L"30", "slider click at 30 % -> volume=30");
    // keyboard: Tab into the page until the slider has focus, then Right twice
    s->Select(detail::kSetVideo); Pump(50);
    s->TestKey(VK_TAB); s->TestKey(VK_TAB);   // nav -> Play automatically -> Default volume
    s->TestKey(VK_RIGHT); s->TestKey(VK_RIGHT);
    Check(Ini(L"volume") == L"40", "keyboard Right x2 on slider -> volume=40");
    s->TestKey(VK_UP);   // focus back to the toggle
    s->TestKey(VK_SPACE);
    Check(Ini(L"autoplay") == L"0", "keyboard Space on toggle -> autoplay=0");
    s->TestClick(L"Loop short videos"); Pump(50);
    Check(Ini(L"loop_short") == L"0", "loop_short=0 written");
    s->TestClick(L"Remember volume"); Pump(50);
    Check(Ini(L"remember_volume") == L"0", "remember_volume=0 written");
    Check(!s->FindBlock(L"Hardware decoding") && s->TestClick(L"Playback performance") &&
          s->CurrentPage() == detail::kSetPerf, "playback directs tuning to Performance");
    s->TestClick(L"Hardware decoding"); Pump(50);
    Check(Ini(L"hwdec") == L"0", "hwdec=0 written");

    // Performance
    s->Select(detail::kSetPerf); Pump(50);
    SetMenuTestChoice(L"Normal"); s->TestClick(L"Priority while previewing"); Pump(50);
    Check(Ini(L"priority") == L"normal", "priority=normal written");
    SetMenuTestChoice(L"CPU (software)"); s->TestClick(L"Rendering"); Pump(150);
    Check(Ini(L"software_render") == L"1", "software_render=1 written");
    SetMenuTestChoice(L"GPU (recommended)"); s->TestClick(L"Rendering"); Pump(150);
    Check(Ini(L"software_render") == L"0", "software_render=0 written");
    SetMenuTestChoice(L"After 1 minute"); s->TestClick(L"Free memory after closing"); Pump(50);
    Check(Ini(L"trim_delay") == L"60", "trim_delay=60 written");
    Check(s->FindBlock(L"Keep previews ready") && !s->FindBlock(L"Give memory back"), "one setting for what stays loaded");
    SetMenuTestChoice(L"Save memory"); s->TestClick(L"Keep previews ready"); Pump(120);
    Check(Ini(L"ready") == L"save" && s->FindBlock(L"Give memory back"), "ready=save written, minutes shown");
    SetMenuTestChoice(L"After 30 minutes"); s->TestClick(L"Give memory back"); Pump(50);
    Check(Ini(L"ready.minutes") == L"30", "ready.minutes=30 written");
    SetMenuTestChoice(L"Always"); s->TestClick(L"Keep previews ready"); Pump(120);
    Check(Ini(L"ready") == L"always", "ready=always written");
    SetMenuTestChoice(L"Automatic"); s->TestClick(L"Keep previews ready"); Pump(120);
    Check(Ini(L"ready") == L"auto" && !s->FindBlock(L"Give memory back"), "ready=auto written");

    PerformanceTests(s);
    StorageTests(s);

    // Preview window: stay on top
    s->Select(detail::kSetPreview); Pump(50);
    s->TestClick(L"Preview window stays on top"); Pump(50);
    Check(Ini(L"on_top") == L"0", "on_top=0 written");

    SupportSettingsTests(s);
    std::wstring log;

    OfficeDefaultTests(s);
    // File types
    s->Select(detail::kSetTypes); Pump(50);
    std::wstring key = CategoryKey(L"Text & code");
    s->TestClick(L"Text & code"); Pump(50);
    Check(Ini(key.c_str()) == L"0", "type_text_code=0 written");
    s->TestClick(L"Video"); Pump(50);
    Check(Ini(CategoryKey(L"Video").c_str()) == L"0", "type_video=0 written");

    // Shortcuts
    ShortcutTests(s);

    ChangelogTests(s);
    UpdateFormatTests();
    AboutTests(s);

    // About: buttons (test mode logs instead of opening Explorer)
    s->Select(detail::kSetAbout); Pump(50);
    detail::TakeTestLog();
    s->TestClick(L"Log folder"); s->TestClick(L"Crash reports"); s->TestClick(L"Settings file (advanced)");
    log = detail::TakeTestLog();
    printf("log: %ls\n", log.c_str());
    Check(log.find(L"open folder") != std::wstring::npos && log.find(L"crash") != std::wstring::npos &&
          log.find(L"open settings file") != std::wstring::npos, "About buttons: log folder, crash folder, settings file");
    s->TestClick(L"Guide"); Pump(100);
    Check(detail::GuideWindow() != nullptr, "About > Open Guide opens the Guide");
    c0 = g_changed;
    s->TestClick(L"Reset all settings"); Pump(100);
    Check(Ini(L"theme") == L"<missing>" && Ini(L"volume") == L"<missing>", "Reset all settings clears the ini section");
    Check(g_changed == c0 + 1 && CfgStr(L"theme", L"dark") == L"dark", "reset reloaded config + notified");

    // Guide
    AppWindow* g = detail::GuideWindow();
    if (g) {
        int vp = detail::GuidePageOf(L"Video");
        g->Select(vp); Pump(50);
        Check(g->FindBlock(L"Professional & camera") != nullptr, "Guide > Video lists the 'Professional & camera' group");
        detail::TakeTestLog();
        g->TestClick(L"Copy list"); Pump(50);
        log = detail::TakeTestLog();
        Check(log.find(L".mov") != std::wstring::npos && log.find(L".mxf") != std::wstring::npos, "Copy list copies the extensions");
        Check(g->FindBlock(L"Copied") != nullptr, "Copy list button says 'Copied'");
        Pump(1900);
        Check(g->FindBlock(L"Copy list") != nullptr, "button label reverts");
        g->Select(1); Pump(50);
        Check(g->FindBlock(L"Video & audio") != nullptr && g->FindBlock(L"Change shortcuts\u2026") != nullptr,
              "Guide > Keyboard shortcuts generated from the keymap (+ Change shortcuts link)");
        g->Select(2); Pump(50);
        const auto infoKey = keys::First(L"info.toggle");
        const std::wstring infoLabel = infoKey.empty() ? L"Show file information" : L"Show file information (" + infoKey + L")";
        Check(g->FindBlock(L"Info") && g->FindBlock(infoLabel) && g->FindBlock(L"Find an action"), "Guide > Browse and inspect has Info and its shortcut");
        g->Select(3); Pump(50);
        Check(g->FindBlock(L"Images") != nullptr && g->FindBlock(L"Limits") != nullptr, "Guide > Quick edit lists editors + Not editable");
        int pp = detail::GuidePageOf(L"Projects");
        g->Select(pp); Pump(50);
        Check(pp > 0 && g->FindBlock(L"Premiere Pro") != nullptr && g->FindBlock(L"Missing media") != nullptr, "Guide > Projects page");
        g->Select(detail::GuidePageOf(L"3D models")); Pump(50);
        Check(g->FindBlock(L"Animation") != nullptr && g->FindBlock(L"In Quick Edit") != nullptr, "Guide > 3D models: Animation section");
        g->Select(detail::GuidePageOf(L"Everything else") + 2); Pump(50);
        Check(g->FindBlock(L"Something is missing") != nullptr && g->FindBlock(L"Crash reports") != nullptr, "Guide > Dependencies & logs");
        int p3 = detail::GuidePageOf(L"3D models");
        g->Select(p3); Pump(50);
        Check(p3 > 0 && g->FindBlock(L"glTF") != nullptr, "Guide > 3D models page");
        g->Select(vp); Pump(50);
        // nav keyboard: focus starts in the nav, Down selects the next page
        g->Select(vp); Pump(50);   // resets keyboard focus to the nav pane
        int p0 = g->CurrentPage();
        g->TestKey(VK_DOWN);
        Check(g->CurrentPage() == p0 + 1, "nav Down selects the next page");
        auto ext = detail::CategoryExtensions(L"Video");
        printf("info  Video: %zu extensions, Audio: %zu, Images: %zu, Text & code: %zu\n", ext.size(),
               detail::CategoryExtensions(L"Audio").size(), detail::CategoryExtensions(L"Images").size(),
               detail::CategoryExtensions(L"Text & code").size());
        size_t live = 0;
        for (auto& d : AllPreviewers()) if (d.category && d.exts) live++;
        printf("info  previewers with live category+exts metadata: %zu of %zu\n", live, AllPreviewers().size());
        HWND gh = g->Hwnd();
        g->TestKey(VK_ESCAPE); Pump(100);
        Check(!IsWindow(gh) && detail::GuideWindow() == nullptr, "Esc closes the Guide");
    }
    HWND sh = s->Hwnd();
    SendMessageW(sh, WM_CLOSE, 0, 0); Pump(50);
    Check(!IsWindow(sh) && detail::SettingsWindow() == nullptr, "closing Settings destroys it");
    printf("%s (%d failures)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail);
    return g_fail ? 1 : 0;
}

static std::string FileBytes(const std::wstring& p) {
    std::string s;
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return s;
    char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    fclose(f);
    return s;
}
static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool WaitFor(const std::function<bool()>& f, int ms) {
    for (int t = 0; t < ms; t += 50) { if (f()) return true; Pump(50); }
    return f();
}

static int DepsTest(const std::wstring& inst) {
    auto file = [&](const wchar_t* n) { return inst + L"\\" + n; };
    auto ff0 = FileBytes(file(L"ffmpeg.exe")), fp0 = FileBytes(file(L"ffprobe.exe"));
    if (ff0 != "original" || fp0 != "paired") return 2;
    // State after a process exits between two FFmpeg renames. A locked new target
    // prevents rollback on the first restart, so recovery must retain its journal.
    {
        auto target = file(L"ffmpeg.exe"), bak = target + L".bak";
        auto journal = file(L"pluto-update-ffmpeg");
        bool staged = MoveFileW(target.c_str(), bak.c_str()) &&
                      CopyFileW(file(L"partial.bin").c_str(), target.c_str(), TRUE);
        HANDLE h = CreateFileW(journal.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        BYTE mask[2] = {3, 252};
        DWORD n = 0;
        bool recorded = h != INVALID_HANDLE_VALUE && WriteFile(h, mask, 2, &n, nullptr) && n == 2;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        HANDLE lock = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        glimpse::component_recovery::RecoverLegacySwaps(inst);
        Check(staged && recorded && Exists(bak) && Exists(journal), "locked partial pair retains recovery journal and backup");
        if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
        glimpse::component_recovery::RecoverLegacySwaps(inst);
        Check(!Exists(journal) && FileBytes(target) == ff0 && FileBytes(file(L"ffprobe.exe")) == fp0,
              "restart restores the previous FFmpeg and FFprobe pair");
    }

    glimpse::component_recovery::RecoverLegacySwaps(inst);
    Check(FileBytes(file(L"ffmpeg.exe")) == ff0, "recovery can be repeated");
    return g_fail ? 1 : 0;
}

// appwin_harness news <out.png>: the setup's changelog, top and scrolled (drawing only, no installer code).
static int News(const wchar_t* png) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> wic; ComPtr<ID2D1Factory> d2d; ComPtr<IDWriteFactory> dw; ComPtr<IWICBitmap> bmp; ComPtr<ID2D1RenderTarget> rt;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
    wic->CreateBitmap(1120, 420, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    d2d->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(), &rt);
    Theme t{};
    t.dark = true;
    t.bg = D2D1::ColorF(0x202020); t.text = D2D1::ColorF(0xF2F2F2); t.textDim = D2D1::ColorF(0xA0A0A0); t.accent = D2D1::ColorF(0x60CDFF);
    t.border = D2D1::ColorF(1, 1, 1, 0.1f); t.panel = t.panelHi = D2D1::ColorF(0x2B2B2B);
    t.uiFont = L"Segoe UI"; t.monoFont = L"Consolas"; t.iconFont = L"Segoe Fluent Icons";
    rt->BeginDraw();
    rt->Clear(t.bg);
    ui::Painter p(rt.Get(), t, dw.Get());
    ui::ChangelogView a, b;
    a.rect = D2D1::RectF(32, 20, 528, 220);
    b.rect = D2D1::RectF(592, 20, 1088, 400);
    a.SetVersions(L"", Changelog()[0].version);   // an update: the new version
    b.SetVersions(Changelog()[0].version, L"");
    a.Draw(rt.Get(), dw.Get(), p);
    b.Draw(rt.Get(), dw.Get(), p);
    b.Scroll(100000);
    b.Draw(rt.Get(), dw.Get(), p);
    if (FAILED(rt->EndDraw())) return 1;
    ComPtr<IWICStream> st; ComPtr<IWICBitmapEncoder> en; ComPtr<IWICBitmapFrameEncode> fr;
    wic->CreateStream(&st); st->InitializeFromFilename(png, GENERIC_WRITE);
    wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en); en->Initialize(st.Get(), WICBitmapEncoderNoCache);
    en->CreateNewFrame(&fr, nullptr); fr->Initialize(nullptr); fr->WriteSource(bmp.Get(), nullptr); fr->Commit();
    return SUCCEEDED(en->Commit()) ? 0 : 1;
}

// appwin_harness menu: drives the app's popup menu with keys (posted to this thread) and checks what it returns.
static int MenuTest() {
    HWND owner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, nullptr, nullptr);
    HMENU sub = CreatePopupMenu(), m = CreatePopupMenu();
    AppendMenuW(sub, MF_STRING, 21, L"Sub one");
    AppendMenuW(sub, MF_STRING, 22, L"Sub two");
    AppendMenuW(m, MF_STRING | MF_GRAYED, 1, L"Disabled");
    AppendMenuW(m, MF_STRING, 2, L"Two\tCtrl+2");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"More");
    AppendMenuW(m, MF_STRING, 4, L"&Four");
    DWORD tid = GetCurrentThreadId();
    auto run = [&](std::vector<UINT> keys) {
        std::thread t([keys, tid] { Sleep(120); for (UINT k : keys) { PostThreadMessageW(tid, WM_KEYDOWN, k, 0); Sleep(25); } });
        ui::PopupOptions o;
        UINT id = ui::TrackMenu(m, owner, POINT{60, 60}, o);
        t.join();
        MSG q;
        while (PeekMessageW(&q, nullptr, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE)) {}
        return id;
    };
    Check(run({VK_DOWN, VK_RETURN}) == 2, "Down, Enter skips the disabled row");
    Check(run({VK_DOWN, VK_DOWN, VK_RIGHT, VK_DOWN, VK_RETURN}) == 22, "submenu with the arrow keys");
    Check(run({VK_DOWN, VK_DOWN, VK_RIGHT, VK_LEFT, VK_ESCAPE}) == 0, "Left closes the submenu, Esc the menu");
    Check(run({'F'}) == 4, "mnemonic letter chooses");
    Check(run({VK_UP, VK_RETURN}) == 4, "Up from nothing = last row");
    DestroyMenu(m);
    // The list of a combo box: the current choice opens exactly over the control, inside the screen, and long lists scroll to it.
    auto choice = [&](int count, int sel, RECT control, std::vector<UINT> keys, RECT& box) {
        HMENU l = CreatePopupMenu();
        for (int i = 0; i < count; ++i) AppendMenuW(l, MF_STRING | (i == sel ? MF_CHECKED : 0), UINT(i + 1), (L"Choice " + std::to_wstring(i + 1)).c_str());
        box = {};
        std::thread t([&box, keys, tid] {
            Sleep(250);
            EnumThreadWindows(tid, [](HWND h, LPARAM p) -> BOOL {
                wchar_t c[40]{};
                GetClassNameW(h, c, 40);
                if (wcsncmp(c, L"PlutoMenu", 9) || !IsWindowVisible(h)) return TRUE;
                RECT& r = *reinterpret_cast<RECT*>(p);
                GetWindowRect(h, &r);
                if (!wcscmp(c, L"PlutoMenu")) { const int sh = int(12 * GetDpiForWindow(h) / 96.f); InflateRect(&r, -sh, -sh); }   // the layered one has its shadow inside
                return FALSE;
            }, reinterpret_cast<LPARAM>(&box));
            for (UINT k : keys) { PostThreadMessageW(tid, WM_KEYDOWN, k, 0); Sleep(25); }
        });
        ui::PopupOptions o;
        o.dropFrom = &control;
        o.minWidthPx = control.right - control.left;
        o.overControl = true;
        UINT id = ui::TrackMenu(l, owner, POINT{}, o);
        t.join();
        MSG q;
        while (PeekMessageW(&q, nullptr, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE)) {}
        DestroyMenu(l);
        return id;
    };
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const float k = GetDpiForSystem() / 96.f;
    const RECT control{300, 400, 300 + LONG(220 * k), 400 + LONG(32 * k)};
    const int mid = (control.top + control.bottom) / 2;
    RECT box{};
    Check(choice(3, 1, control, {VK_RETURN}, box) == 2, "choice list: Enter keeps the current choice");
    Check(std::abs(box.top + int((3 + 36 * 1.5f) * k) - mid) <= 2, "choice list: the current choice lies over the control");
    Check(std::abs(box.left + int(5 * k) - control.left) <= 1 && std::abs(box.right - int(5 * k) - control.right) <= 2, "choice list: as wide as the control and its frame");
    Check(choice(3, 1, control, {VK_DOWN, VK_RETURN}, box) == 3, "choice list: Down goes to the next choice");
    Check(choice(3, 2, control, {VK_ESCAPE}, box) == 0 && std::abs(box.top + int((3 + 36 * 2.5f) * k) - mid) <= 2, "choice list: opens upwards for the last choice; Esc closes it");
    Check(choice(3, -1, control, {VK_ESCAPE}, box) == 0 && std::abs(box.top + int((3 + 18) * k) - mid) <= 2, "choice list: no choice yet");
    Check(choice(60, 30, control, {VK_RETURN}, box) == 31 && box.bottom - box.top <= int(505 * k) && box.top < control.top && box.bottom > control.bottom, "choice list: a long one scrolls to the choice");
    const RECT low{300, mi.rcWork.bottom - LONG(40 * k), 300 + LONG(220 * k), mi.rcWork.bottom - LONG(8 * k)};
    Check(choice(6, 0, low, {VK_ESCAPE}, box) == 0 && box.bottom <= mi.rcWork.bottom, "choice list: stays on the screen");
    DestroyWindow(owner);
    printf(g_fail ? "FAILED (%d failures)\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}

// "guide-search [outdir]": what people look for in the Guide, and that a result opens its page at that card.
static int GuideSearch(const std::wstring& dir) {
    OpenGuide();
    AppWindow* w = detail::GuideWindow();
    if (!w) return 1;
    auto results = [&](const std::wstring& q) {
        w->Select(0); Pump(30);
        w->TestChar(L'x'); w->TestKey(VK_ESCAPE); Pump(20);   // typing goes to the box, Esc empties it
        for (wchar_t c : q) w->TestChar(c);
        Pump(60);
        std::vector<std::wstring> wrong, links;
        for (auto& line : ui::DescriptionLines(w->Hwnd(), wrong)) if (line.rfind(L"Link | ", 0) == 0 || (line.rfind(L"Button | ", 0) == 0)) links.push_back(line.substr(line.find(L'|') + 2));
        Check(wrong.empty(), L"described: " + q);
        return links;
    };
    const std::pair<const wchar_t*, const wchar_t*> asked[] = {   // the words, and what one of the first five results names
        {L"sequence", L"Play numbered frames"}, {L"worksheet", L"sheet"}, {L"missing textures", L"Find missing textures"}, {L"ocr", L"text"}, {L"restore", L"Recover"},
        {L"convert", L"xport"}, {L"rebinding", L"hortcut"}, {L".dxf", L"CAD drawings"}, {L"redact", L"Cover"}, {L"how do I cut a video", L"plit"}, {L"noise", L"steady noise"},
        {L"narrator", L"part of the window"}, {L"Ctrl+Shift+P", L"quick action"}, {L"thumbnails", L"rovider"}, {L"variable font", L"variable font"}, {L"formula", L"grid"}, {L"password", L"Protected"}};
    for (auto& [q, want] : asked) {
        const auto r = results(q);
        bool found = false;
        for (size_t i = 0; i < r.size() && i < 5; ++i) found |= ToLower(r[i]).find(ToLower(want)) != std::wstring::npos;
        Check(found, std::wstring(L"search: ") + q);
        if (!found) for (size_t i = 0; i < r.size() && i < 5; ++i) wprintf(L"      %s\n", r[i].substr(0, 150).c_str());
    }
    Check(results(L"zzqx").empty(), "search: nothing found says so");
    results(L"variable font");
    if (!dir.empty()) { CreateDirectoryW(dir.c_str(), nullptr); w->SavePng(dir + L"\\search.png"); }
    w->TestClick(L"Try a variable font"); Pump(500);
    Check(w->NavItems()[w->CurrentPage()].text == L"Fonts", "search: a result opens its page");
    if (!dir.empty()) w->SavePng(dir + L"\\result.png");
    CloseAll();
    return g_fail ? 1 : 0;
}

// "said <dialog|menu|settings|guide>": the real window, left open for a screen reader client in another process (test-window-reader.py).
static int Said(const std::wstring& what, bool readerPipe) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PlutoSaidOwner";
    RegisterClassW(&wc);
    HWND own = CreateWindowExW(0, L"PlutoSaidOwner", L"owner", WS_OVERLAPPEDWINDOW, 100, 100, 900, 600, nullptr, nullptr, wc.hInstance, nullptr);
    if (what == L"dialog") {
        ShowWindow(own, SW_SHOWNOACTIVATE);
        ui::DialogOptions o;
        o.owner = own;
        o.title = L"Save changes?";
        o.body = L"Your edits will be lost if you don't save them.";
        o.buttons = {L"&Save", L"Do&n't save", L"Cancel"};
        o.cancel = 2;
        o.fileName = L"Landscape.png";
        printf("result %d\n", ui::ShowDialog(o));
    } else if (what == L"menu") {
        ShowWindow(own, SW_SHOWNOACTIVATE);
        HMENU sub = CreatePopupMenu(), m = CreatePopupMenu();
        AppendMenuW(sub, MF_STRING, 21, L"&Left");
        AppendMenuW(sub, MF_STRING | MF_CHECKED, 22, L"&Right");
        AppendMenuW(m, MF_STRING, 1, L"&Open\tEnter");
        AppendMenuW(m, MF_STRING | MF_GRAYED, 2, L"&Paste\tCtrl+V");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_POPUP, UINT_PTR(sub), L"&Turn");
        printf("result %u\n", ui::TrackMenu(m, own, POINT{300, 300}, ui::PopupOptions{}));
        DestroyMenu(m);
    } else {
        if (what == L"guide") OpenGuide(); else OpenSettings();
        AppWindow* w = what == L"guide" ? detail::GuideWindow() : detail::SettingsWindow();
        if (!w) return 1;
        // A long shortcuts list can still be enumerating when a fixed timer runs out.
        // Keep answering until the reader signals completion or disconnects.
        for (const ULONGLONG end = GetTickCount64() + (readerPipe ? 65000 : 12000); GetTickCount64() < end;) {
            if (readerPipe) {
                DWORD available = 0;
                if (!PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE), nullptr, 0, nullptr, &available, nullptr) || available)
                    break;
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        }
        printf("follow_selection %ls\n", CfgStr(L"follow_selection", L"1").c_str());
        CloseAll();
    }
    DestroyWindow(own);
    return 0;
}

// "dialog": the real modal window, operated from another thread: keys, mouse, owner disabled meanwhile, focus back afterwards.
static int DialogLive(const std::wstring& dir) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PlutoDlgOwner";
    RegisterClassW(&wc);
    HWND own = CreateWindowExW(0, L"PlutoDlgOwner", L"owner", WS_OVERLAPPEDWINDOW, 100, 100, 900, 600, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(own, SW_SHOWNOACTIVATE);
    auto find = [&](const wchar_t* cls) {
        struct Target { const wchar_t* cls; HWND found; } target{cls, nullptr};
        EnumThreadWindows(GetWindowThreadProcessId(own, nullptr), [](HWND h, LPARAM l) -> BOOL {
            auto& t = *reinterpret_cast<Target*>(l);
            wchar_t c[64]{};
            GetClassNameW(h, c, 64);
            if (!wcscmp(c, t.cls) && IsWindowVisible(h)) { t.found = h; return FALSE; }
            return TRUE;
        }, LPARAM(&target));
        return target.found;
    };
    auto run = [&](const char* what, int expect, std::vector<std::pair<UINT, WPARAM>> msgs, bool draft = false) {
        bool disabled = false, shown = false;
        std::thread t([&] {
            HWND d = nullptr;
            for (int i = 0; i < 100 && !d; ++i) {
                Sleep(30);
                d = find(L"PlutoDialog");
            }
            shown = d != nullptr;
            disabled = !IsWindowEnabled(own);
            Sleep(250);
            for (auto& m : msgs) { PostMessageW(d, m.first, m.second, 0); Sleep(60); }
            for (int i = 0; i < 40 && d && IsWindow(d); ++i) Sleep(50);
            if (d && IsWindow(d)) PostMessageW(d, WM_CLOSE, 0, 0);
        });
        ui::DialogOptions o;
        o.owner = own;
        o.title = L"Save changes?";
        o.fileName = L"a.png";
        o.body = L"Your edits will be lost if you don't save them.";
        o.buttons = {L"&Save", L"Do&n't save", L"Cancel"};
        o.cancel = 2;
        if (draft) {
            o.buttons = {L"&Save draft", L"&Replace original", L"Do&n't save", L"Cancel"};
            o.cancel = 3;
        }
        int r = ui::ShowDialog(o);
        t.join();
        Check(shown && disabled && IsWindowEnabled(own) && r == expect, what);
        if (r != expect || !shown) printf("      result %d shown %d disabled %d\n", r, shown, disabled);
    };
    run("dialog: Enter saves", 0, {{WM_KEYDOWN, VK_RETURN}});
    run("dialog: Esc cancels", 2, {{WM_KEYDOWN, VK_ESCAPE}});
    run("dialog: Tab, Space", 1, {{WM_KEYDOWN, VK_TAB}, {WM_KEYDOWN, VK_SPACE}, {WM_KEYUP, VK_SPACE}});
    run("dialog: access key N", 1, {{WM_KEYDOWN, 'N'}});
    run("dialog: right arrow twice, Enter", 2, {{WM_KEYDOWN, VK_RIGHT}, {WM_KEYDOWN, VK_RIGHT}, {WM_KEYDOWN, VK_RETURN}});
    run("dialog: close command", 2, {{WM_CLOSE, 0}});
    run("dialog: Alt+F4 cancels", 2, {{WM_SYSKEYDOWN, VK_F4}});
    run("dialog: Down moves to the second row in a draft prompt", 2, {{WM_KEYDOWN, VK_DOWN}, {WM_KEYDOWN, VK_RETURN}}, true);

    // Exercise the visible Win32 windows. Never move the real pointer or send system-wide input.
    bool ateClick = false, above = false;
    std::thread outside([&] {
        HWND prompt = nullptr;
        for (int i = 0; i < 100 && !prompt; ++i) { Sleep(30); prompt = find(L"PlutoDialog"); }
        HWND shade = find(L"PlutoDialogScrim");
        if (prompt && shade) {
            ateClick = SendMessageW(shade, WM_MOUSEACTIVATE, WPARAM(shade), MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) == MA_NOACTIVATEANDEAT;
            SendMessageW(shade, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10));
            SendMessageW(shade, WM_LBUTTONUP, 0, MAKELPARAM(10, 10));
            // Force the observed raise even on desktops where no foreground app is active.
            SetWindowPos(shade, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            above = find(L"PlutoDialog") == prompt && IsWindowEnabled(prompt) && !IsWindowEnabled(own);
            HWND h = prompt;
            while (h && h != shade) h = GetWindow(h, GW_HWNDNEXT);
            above = above && h == shade;
            RECT client{};
            GetClientRect(prompt, &client);
            LPARAM pt = MAKELPARAM(client.right / 2, client.bottom - MulDiv(32, GetDpiForWindow(prompt), 96));
            PostMessageW(prompt, WM_LBUTTONDOWN, MK_LBUTTON, pt);
            PostMessageW(prompt, WM_LBUTTONUP, 0, pt);
        }
        for (int i = 0; i < 40 && prompt && IsWindow(prompt); ++i) Sleep(50);
        if (prompt && IsWindow(prompt)) PostMessageW(prompt, WM_CLOSE, 0, 0);
    });
    ui::DialogOptions o;
    o.owner = own;
    o.title = L"Save changes?";
    o.body = L"Your edits will be lost if you don't save them.";
    o.buttons = {L"&Save", L"Do&n't save", L"Cancel"};
    o.cancel = 2;
    o.fileName = L"Landscape-14f5d2dd18bf43c18b3309690d4d.png";
    int result = ui::ShowDialog(o);
    outside.join();
    Check(ateClick, "dialog: outside click cannot activate the dimmer");
    Check(above, "dialog: raised dimmer stays below the prompt");
    Check(result == 1 && IsWindowEnabled(own) && !find(L"PlutoDialogScrim"), "dialog: mouse still works after outside click, owner restored");
    if (!dir.empty()) {
        for (int mode = 0; mode < 3; ++mode) {
            o.dark = mode != 1;
            o.snapScale = mode == 1 ? 2.f : 1.25f;
            o.snapPath = dir + L"\\save-" + std::to_wstring(mode) + L".png";
            if (mode == 1) o.fileName = L"Photo-" + std::wstring(160, L'w') + L"-final-01.png";
            if (mode == 2) {
                o.title = L"Save your edit?";
                o.body = L"A draft keeps the clips, cuts and titles so you can continue later. The video itself stays as it is.";
                o.fileName = L"Studio recording.mp4";
                o.buttons = {L"&Save draft", L"&Replace original", L"Do&n't save", L"Cancel"};
                o.cancel = 3;
            }
            ui::ShowDialog(o);
            Check(GetFileAttributesW(o.snapPath.c_str()) != INVALID_FILE_ATTRIBUTES, "dialog: save prompt rendered");
        }
    }
    DestroyWindow(own);
    return g_fail;
}

// appwin_harness traymenu-live <outdir>: what every row of the tray menu does, by access key, arrow keys and mouse, with
// Settings closed, open and open on another page. Pictures: traymenu-{light,dark}-{active,paused}.png.
static std::vector<UINT> g_trayCmds;
static LRESULT CALLBACK TrayOwnerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_GLIMPSE_TRAYCMD) { g_trayCmds.push_back(UINT(w)); return 0; }
    return DefWindowProcW(h, m, w, l);
}
// Posted clicks carry screen coordinates in lParam; the real pointer is never moved.
static LRESULT CALLBACK ClickHook(int code, WPARAM w, LPARAM l) {
    auto* m = reinterpret_cast<MSG*>(l);
    if (code >= 0 && !m->hwnd && m->message >= WM_MOUSEFIRST && m->message <= WM_MOUSELAST) m->pt = POINT{GET_X_LPARAM(m->lParam), GET_Y_LPARAM(m->lParam)};
    return CallNextHookEx(nullptr, code, w, l);
}
static int TrayMenuLive(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = TrayOwnerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PlutoTrayOwnerTest";
    RegisterClassW(&wc);
    HWND owner = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
    detail::SetOwnerWindowForTest(owner);

    auto rows = [] {
        std::vector<std::wstring> v;
        HMENU m = detail::TrayMenuForTest();
        for (int i = 0, n = GetMenuItemCount(m); i < n; ++i) {
            wchar_t s[128] = {};
            GetMenuStringW(m, UINT(i), s, 128, MF_BYPOSITION);
            std::wstring t;
            for (wchar_t c : std::wstring(s)) if (c != L'&' && c > 2) t += c == L'\t' ? L' ' : c;
            v.push_back(t.empty() ? L"-" : t);
        }
        DestroyMenu(m);
        return v;
    };
    const std::vector<std::wstring> want = {L"Pluto " GLIMPSE_VERSION_WSTR, L"Pause", L"-", L"Settings", L"Shortcuts", L"Storage", L"-",
                                            L"Guide", L"Welcome tour", L"Changelog", L"-", L"Exit"};
    Check(rows() == want, "tray menu: groups and order, with the running version");
    SetPaused(true);
    auto paused = want;
    paused[1] = L"Resume";
    Check(rows() == paused, "tray menu: Resume while paused");
    detail::SnapTrayMenu(dir + L"\\traymenu-light-paused.png", false);
    detail::SnapTrayMenu(dir + L"\\traymenu-dark-paused.png", true);
    SetPaused(false);
    detail::SnapTrayMenu(dir + L"\\traymenu-light-active.png", false);
    detail::SnapTrayMenu(dir + L"\\traymenu-dark-active.png", true);

    const DWORD tid = GetCurrentThreadId();
    HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, ClickHook, nullptr, tid);
    auto menuWnd = [tid] {
        HWND found = nullptr;
        EnumThreadWindows(tid, [](HWND h, LPARAM l) -> BOOL {
            wchar_t c[32];
            GetClassNameW(h, c, 32);
            if (wcsncmp(c, L"PlutoMenu", 9) || !IsWindowVisible(h)) return TRUE;
            *reinterpret_cast<HWND*>(l) = h;
            return FALSE; }, LPARAM(&found));
        return found;
    };
    // how: 0 = access key, 1 = arrow keys and Enter, 2 = mouse. `row` counts separators too.
    auto use = [&](int how, int row, bool isPaused = false) {
        std::thread t([=] {
            HWND w = nullptr;
            for (int i = 0; i < 100 && !w; ++i) { Sleep(20); w = menuWnd(); }
            if (!w) return;
            Sleep(60);
            static const UINT keys[] = {0, 'P', 0, 'S', 'H', 'T', 0, 'G', 'W', 'C', 0, 'X'};
            if (how == 0 && keys[row]) PostThreadMessageW(tid, WM_KEYDOWN, row == 1 && isPaused ? 'R' : keys[row], 0);
            else if (how < 2) {
                for (int i = 0; i <= row; ++i) if (want[i] != L"-") { PostThreadMessageW(tid, WM_KEYDOWN, VK_DOWN, 0); Sleep(10); }
                PostThreadMessageW(tid, WM_KEYDOWN, VK_RETURN, 0);
            } else {
                wchar_t c[32];
                GetClassNameW(w, c, 32);
                RECT r;
                GetWindowRect(w, &r);
                // Match popup_menu.cpp::ScaleAt. The simulated scale need not
                // be the physical DPI of the monitor the popup landed on.
                const float s = TestScale() > 0 ? TestScale() : GetDpiForWindow(w) / 96.f;
                float y = (wcscmp(c, L"PlutoMenuAcrylic") ? 12.f : 0.f) + 4.f;   // shadow of the solid menu, padding
                for (int i = 0; i < row; ++i) y += want[i] == L"-" ? 9.f : ui::Tok::RowH;
                const LPARAM at = MAKELPARAM((r.left + r.right) / 2, r.top + int((y + ui::Tok::RowH / 2) * s));
                for (UINT m : {WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP}) { PostThreadMessageW(tid, m, 0, at); Sleep(20); }
            }
            for (int i = 0; i < 50 && menuWnd(); ++i) Sleep(20);
            if (menuWnd()) PostThreadMessageW(tid, WM_KEYDOWN, VK_ESCAPE, 0);   // the row did nothing: never hang the test
        });
        g_trayCmds.clear();
        detail::ShowTrayMenuForTest(400, 600);
        t.join();
        Pump(60);
    };
    const char* hows[] = {"access key", "arrow keys", "mouse"};
    char what[160];
    auto settings = [](int page) { auto* s = detail::SettingsWindow(); return s && s->CurrentPage() == page; };
    for (int how = 0; how < 3; ++how) {
        auto check = [&](bool ok, const char* row) { sprintf_s(what, "tray menu by %s: %s", hows[how], row); Check(ok, what); };
        // Settings is closed at first, then stays open on whatever page the row before it showed.
        use(how, 3);
        check(detail::SettingsWindow() != nullptr, "Settings opens");
        HWND one = detail::SettingsWindow() ? detail::SettingsWindow()->Hwnd() : nullptr;
        use(how, 4);
        check(settings(detail::kSetShortcuts), "Shortcuts opens its page");
        use(how, 5);
        check(settings(detail::kSetStorage), "Storage opens its page");
        use(how, 9);
        check(settings(detail::kSetNew), "Changelog opens its page");
        use(how, 0);
        check(settings(detail::kSetAbout), "the name and version open About");
        use(how, 3);
        check(settings(detail::kSetAbout) && detail::SettingsWindow()->Hwnd() == one, "Settings again: same window, same page");
        use(how, 7);
        check(detail::GuideWindow() != nullptr, "Guide opens");
        use(how, 8);
        HWND tour = detail::WelcomeTourWindow();
        detail::WelcomeTourClick(L"Preview the selected file");
        detail::WelcomeTourGoTo(1);
        detail::WelcomeTourClick(L"Quick Edit");
        detail::WelcomeTourGoTo(2);
        const bool moved = detail::WelcomeTourStep() == 2;
        use(how, 8);
        check(tour && moved && detail::WelcomeTourWindow() == tour && detail::WelcomeTourStep() == 0, "Welcome tour starts over in the open window");
        check(detail::WelcomeTourState().find(L"sel=-1 open=0 done=000 copied=0 editing=0 saved=0") != std::wstring::npos,
              "replay clears selection, progress and sample edits");
        if (tour) DestroyWindow(tour);
        use(how, 1);
        check(g_trayCmds == std::vector<UINT>{kCmdPause}, "Pause");
        SetPaused(true);
        use(how, 1, true);
        check(g_trayCmds == std::vector<UINT>{kCmdResume}, "Resume");
        SetPaused(false);
        use(how, 11);
        check(g_trayCmds == std::vector<UINT>{kCmdExit}, "Exit");
        CloseAll();
        Pump(100);
    }
    UnhookWindowsHookEx(hook);
    DestroyWindow(owner);
    printf("%s (%d failures)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail);
    return g_fail ? 1 : 0;
}

// appwin_harness tour <outdir>: the welcome tour. Every scene in light / dark x Automatic / Solid x animations on / off,
// frames of each animation, what can be tried in every scene (keyboard, mouse, the app's own keys, changed and removed ones), focus
// and the buttons screen readers use, what it writes (nothing but onboarded=1), the first-start rules, and that it rests.
static int TourTest(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    int n = 0;
    auto has = [](const wchar_t* s) { return detail::WelcomeTourState().find(s) != std::wstring::npos; };
    auto shot = [&](const std::wstring& name) { n += detail::WelcomeTourSavePng(dir + L"\\tour-" + name + L".png"); };
    auto key = [](UINT vk, bool shift = false, bool ctrl = false) { return detail::WelcomeTourKey(vk, shift, ctrl); };
    auto rests = [] { for (int i = 0; i < 80 && detail::WelcomeTourMoving(); ++i) Pump(50); Pump(60); return !detail::WelcomeTourMoving(); };
    keys::Reset(L"next"); keys::Reset(L"prev"); keys::Reset(L"copy_file"); keys::Reset(L"quick_edit"); keys::Reset(L"edit.save_as"); keys::Reset(L"quick.search");
    CfgSet(L"trigger", L"space");

    // ---- every scene, untouched and used, in every look
    for (const wchar_t* anim : {L"on", L"off"})
        for (const wchar_t* theme : {L"light", L"dark"})
            for (const wchar_t* style : {L"mica", L"solid"}) {
                CfgSet(L"theme", theme);
                CfgSet(L"style", style);
                CfgSet(L"animations", anim);
                const bool on = !wcscmp(anim, L"on");
                const std::wstring tag = std::wstring(theme) + L"-" + style + L"-anim" + anim;
                OpenWelcomeTour();
                Check(detail::WelcomeTourWindow() != nullptr, "tour: window opens");
                if (!detail::WelcomeTourWindow()) continue;
                if (on && !wcscmp(theme, L"light") && !wcscmp(style, L"mica"))
                    for (int ms : {700, 1150, 1500}) { static int at = 0; Pump(ms - at); at = ms; shot(tag + L"-1-demo" + std::to_wstring(ms)); }
                Check(rests(), "tour: the demonstration ends and nothing moves after it");
                Check(has(L"demo=0 sel=-1 open=0"), "tour: the demonstration leaves nothing selected");
                shot(tag + L"-1");
                key(VK_DOWN); key(VK_DOWN); key(VK_SPACE); rests();
                shot(tag + L"-1-open");
                key(VK_RIGHT); rests();
                Check(has(L"step=0") && has(L"sel=2 open=1 done=111"), "tour: select, preview key, browse");
                shot(tag + L"-1-next");
                key(VK_RETURN); rests();
                Check(has(L"step=1") && has(L"open=0"), "tour: Enter goes on and closes the sample");
                shot(tag + L"-2");
                detail::WelcomeTourClick(L"Copy the file");
                if (on) { Pump(230); shot(tag + L"-2-copying"); }
                rests();
                shot(tag + L"-2-copied");
                detail::WelcomeTourClick(L"Quick Edit"); rests();
                shot(tag + L"-2-editing");
                detail::WelcomeTourClick(L"Save a copy"); rests();
                Check(has(L"copied=1 editing=1 saved=1"), "tour: copy, edit, save a copy");
                shot(tag + L"-2-saved");
                key(VK_RETURN); rests();
                Check(has(L"step=2"), "tour: Enter reaches the last scene");
                shot(tag + L"-3");
                key(VK_RETURN); Pump(50);
                Check(!detail::WelcomeTourWindow(), "tour: Finish (Enter on the last scene) closes it");
            }

    // ---- keyboard and buttons (animations off: everything is in place at once)
    CfgSet(L"theme", L"system");
    CfgSet(L"style", L"mica");
    CfgSet(L"animations", L"off");
    CfgSet(L"autostart", L"1");
    auto iniText = [] {   // settings are written with a delay: flush, then read
        ConfigFlush();
        std::wstring all;
        FILE* f = nullptr;
        if (!_wfopen_s(&f, ConfigPath().c_str(), L"rb") && f) { for (int c; (c = fgetc(f)) != EOF;) all += wchar_t(c); fclose(f); }
        return all;
    };
    CfgSet(L"onboarded", L"1");
    const std::wstring ini0 = iniText();
    const DWORD clip0 = GetClipboardSequenceNumber();
    OpenWelcomeTour();
    Check(has(L"step=0 demo=0"), "tour: no demonstration without animations");
    key(VK_SPACE);
    Check(has(L"sel=1 open=1"), "tour: the preview key without a selection takes a sample");
    key(VK_LEFT);
    Check(has(L"step=0") && has(L"sel=0 open=1"), "tour: Left browses back while a sample is open");
    key(VK_LEFT);
    Check(has(L"sel=3 open=1"), "tour: browsing goes round");
    key(VK_ESCAPE);
    Check(detail::WelcomeTourWindow() && has(L"open=0"), "tour: Esc closes the sample first");
    key(VK_RIGHT);
    Check(has(L"step=1"), "tour: Right = next scene");
    key(VK_LEFT);
    Check(has(L"step=0"), "tour: Left = back");
    key(VK_LEFT);
    Check(has(L"step=0"), "tour: Left on the first scene stays");
    Check(!detail::WelcomeTourClick(L"Back"), "tour: no Back on the first scene");
    Check(!detail::WelcomeTourClick(L"Save a copy"), "tour: no Save a copy before an edit");
    detail::WelcomeTourClick(L"Next");
    Check(key('C', false, true) && has(L"copied=1"), "tour: Ctrl+C copies in the scene");
    Check(!key('S', true, true) && has(L"saved=0"), "tour: Ctrl+Shift+S does nothing before an edit");
    Check(key('E') && has(L"editing=1 saved=0"), "tour: E starts Quick Edit");
    Check(key('S', true, true) && has(L"saved=1"), "tour: Ctrl+Shift+S saves the copy");
    Check(GetClipboardSequenceNumber() == clip0, "tour: the clipboard isn't touched");
    detail::WelcomeTourClick(L"Next");
    key(VK_RIGHT);
    Check(has(L"step=2"), "tour: exactly three scenes");
    Check(!detail::WelcomeTourClick(L"Skip"), "tour: the last scene has Finish instead of Skip");
    key(VK_ESCAPE);
    Check(!detail::WelcomeTourWindow(), "tour: Esc closes the tour");
    Check(iniText() == ini0, "tour: a replay writes nothing to the settings");

    // ---- mouse: click a file, the key, drag the picture
    OpenWelcomeTour();
    auto mouse = [](UINT m, float x, float y) { detail::WelcomeTourMouse(m, x, y); };
    detail::WelcomeTourSavePng(dir + L"\\tour-mouse.png");
    // Four thumbnail centres in reading order. The old test clicked blank space after a reflow.
    for (int i : {0, 1, 3, 2}) {
        float x = 580.f + 194 * (i % 2), y = 160.f + 134 * (i / 2);
        mouse(WM_LBUTTONDOWN, x, y); mouse(WM_LBUTTONUP, x, y);
        Check(has((L"sel=" + std::to_wstring(i) + L" open=0").c_str()), "tour: each thumbnail selects the matching file");
    }
    Check(has(L"sel=2 open=0"), "tour: a click selects a file");
    Check(detail::WelcomeTourClick(L"Preview the selected file") && has(L"open=1"), "tour: the key on screen can be clicked");
    mouse(WM_LBUTTONDOWN, 580, 160); mouse(WM_LBUTTONUP, 580, 160);
    Check(has(L"sel=2 open=1"), "tour: hidden samples cannot be selected through an open preview");
    detail::WelcomeTourClick(L"Next");
    detail::WelcomeTourSavePng(dir + L"\\tour-mouse.png");
    mouse(WM_LBUTTONDOWN, 600, 220); mouse(WM_MOUSEMOVE, 700, 240); mouse(WM_LBUTTONUP, 700, 240);
    Check(has(L"copied=0"), "tour: a drop outside the message does nothing");
    mouse(WM_LBUTTONDOWN, 600, 220); mouse(WM_MOUSEMOVE, 810, 240);
    shot(L"drag");
    mouse(WM_LBUTTONUP, 810, 240);
    Check(has(L"copied=1"), "tour: a drop on the message");

    // ---- focus: Tab goes through every control once, and a real button takes the keyboard focus (screen readers)
    HWND w = detail::WelcomeTourWindow();
    auto peers = [&] {
        std::wstring all;
        for (HWND c = GetWindow(w, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) { wchar_t b[64] = L""; GetWindowTextW(c, b, 64); all += std::wstring(all.empty() ? L"" : L"|") + b; }
        return all;
    };
    InvalidateRect(w, nullptr, FALSE); UpdateWindow(w); Pump(30);
    std::wstring names = peers();
    printf("  scene 2 controls: %ls\n", names.c_str());
    for (const wchar_t* want : {L"Copy the file", L"Quick Edit", L"Skip", L"Back", L"Next"})
        Check((L"|" + names + L"|").find(std::wstring(L"|") + want + L"|") != std::wstring::npos, "tour: every control has a named button");
    key(VK_TAB); key(VK_TAB);
    shot(L"focus-2");
    key(VK_SPACE);
    Check(has(L"editing=1"), "tour: Space uses the focused control");
    mouse(WM_LBUTTONDOWN, 600, 220); mouse(WM_MOUSEMOVE, 810, 240); mouse(WM_LBUTTONUP, 810, 240);
    Check(has(L"editing=1 saved=0"), "tour: dragging over the sample folder leaves Quick Edit open");
    UpdateWindow(w); Pump(30);
    names = peers();
    Check(names.find(L"Save a copy") != std::wstring::npos, "tour: the new button is announced too");
    for (HWND c = GetWindow(w, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        wchar_t b[64] = L"";
        GetWindowTextW(c, b, 64);
        if (!wcscmp(b, L"Save a copy")) { SendMessageW(c, BM_CLICK, 0, 0); break; }
    }
    Pump(50);
    Check(has(L"saved=1"), "tour: a screen reader can press a control");
    detail::WelcomeTourGoTo(2);
    key(VK_TAB);
    shot(L"focus-3");
    key(VK_TAB); key(VK_TAB); key(VK_TAB);   // Open settings, the Guide, Back, Finish
    key(VK_RETURN);
    Pump(50);
    Check(!detail::WelcomeTourWindow(), "tour: Tab to Finish + Enter closes it");

    // ---- other keys: what is set is shown and works; a removed one isn't shown
    CfgSet(L"trigger", L"ctrlspace");
    keys::Combo c;
    keys::Parse(L"N", c); keys::Set(L"next", {c});
    keys::Parse(L"Ctrl+Alt+Shift+F12", c); keys::Set(L"copy_file", {c});
    keys::Parse(L"F2", c); keys::Set(L"quick_edit", {c});
    keys::Set(L"quick.search", {});
    OpenWelcomeTour();
    key(VK_DOWN);
    Check(!key(VK_SPACE) && has(L"open=0"), "tour: Space alone doesn't preview when the key is Ctrl+Space");
    Check(key(VK_SPACE, false, true) && has(L"open=1"), "tour: Ctrl+Space previews");
    Check(key('N') && has(L"sel=1 open=1"), "tour: the changed key browses");
    // the same with a button focused: real messages to the focused window
    key(VK_TAB); key(VK_TAB); key(VK_TAB);
    UpdateWindow(detail::WelcomeTourWindow()); Pump(30);
    auto press = [](HWND to, UINT vk, bool ctrl) {
        BYTE old[256], now[256];
        GetKeyboardState(old);
        memcpy(now, old, sizeof now);
        now[VK_CONTROL] = ctrl ? 0x80 : 0;
        SetKeyboardState(now);
        SendMessageW(to, WM_KEYDOWN, vk, 1);
        SendMessageW(to, WM_KEYUP, vk, LPARAM(0xC0000001));
        SetKeyboardState(old);
        Pump(50);
    };
    for (HWND b = GetWindow(detail::WelcomeTourWindow(), GW_CHILD); b; b = GetWindow(b, GW_HWNDNEXT)) {
        wchar_t s[64] = L"";
        GetWindowTextW(b, s, 64);
        if (wcscmp(s, L"Next")) continue;
        press(b, VK_SPACE, true);
        Check(has(L"step=0") && has(L"open=0"), "tour: Ctrl+Space previews also while a button has the focus");
        press(b, VK_SPACE, true);
        Check(has(L"step=0") && has(L"open=1"), "tour: ... and again");
        break;
    }
    shot(L"keys-1");
    detail::WelcomeTourClick(L"Next");
    Check(!key('E') && has(L"editing=0"), "tour: the old Quick Edit key does nothing");
    Check(key(VK_F2) && has(L"editing=1"), "tour: the changed Quick Edit key works");
    shot(L"keys-2");
    detail::WelcomeTourClick(L"Next");
    shot(L"keys-3");
    key(VK_ESCAPE);
    keys::Set(L"copy_file", {}); keys::Set(L"quick_edit", {}); keys::Set(L"next", {});
    OpenWelcomeTour();
    key(VK_SPACE, false, true);
    shot(L"nokeys-1");
    detail::WelcomeTourGoTo(1);
    shot(L"nokeys-2");
    detail::WelcomeTourGoTo(2);
    shot(L"nokeys-3");
    key(VK_ESCAPE);
    for (const wchar_t* id : {L"next", L"copy_file", L"quick_edit", L"quick.search"}) keys::Reset(id);
    CfgSet(L"trigger", L"space");

    // ---- the ways out
    detail::TakeTestLog();
    OpenWelcomeTour();
    detail::WelcomeTourGoTo(2);
    detail::WelcomeTourClick(L"Open Settings");
    Pump(50);
    Check(detail::TakeTestLog().find(L"tour: open settings") != std::wstring::npos && !detail::WelcomeTourWindow(), "tour: Open settings");
    OpenWelcomeTour();
    detail::WelcomeTourGoTo(2);
    detail::WelcomeTourClick(L"Open the Guide");
    Pump(50);
    Check(detail::TakeTestLog().find(L"tour: open the guide") != std::wstring::npos && !detail::WelcomeTourWindow(), "tour: Open the Guide");
    OpenWelcomeTour();
    detail::WelcomeTourClick(L"Skip");
    Check(!detail::WelcomeTourWindow(), "tour: Skip");
    OpenWelcomeTour();
    if (HWND x = detail::WelcomeTourWindow()) SendMessageW(x, WM_CLOSE, 0, 0);
    Check(!detail::WelcomeTourWindow(), "tour: the window's close button");

    // ---- nothing stays behind: user and GDI objects after twenty more tours
    auto objects = [] { Pump(100); return GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS) + GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS); };
    const DWORD before = objects();
    for (int i = 0; i < 20; ++i) { OpenWelcomeTour(); Pump(10); detail::WelcomeTourGoTo(1 + i % 2); Pump(10); key(VK_ESCAPE); }
    const DWORD after = objects();
    printf("  windows and GDI objects: %lu before, %lu after 20 tours\n", before, after);
    Check(after <= before + 4, "tour: closing it frees everything");
    // 150 % / 200 %: run "tour" with PLUTO_TEST_SCALE=1.5 / 2 (the scale is read once per process).

    // ---- first start rules (StartupWelcome) + the background notice after the first-start tour
    auto forget = [] { WritePrivateProfileStringW(L"Pluto", L"onboarded", nullptr, ConfigPath().c_str()); ConfigLoad(); };
    detail::TakeTestLog();
    StartupWelcome(0);
    Check(!detail::WelcomeTourWindow(), "tour: not again once onboarded");
    forget();
    StartupWelcome(-1);
    Check(!detail::WelcomeTourWindow() && Ini(L"onboarded") == L"1", "tour: --no-welcome-tour (an update) marks it seen and stays quiet");
    forget();
    StartupWelcome(0);
    Check(detail::WelcomeTourWindow() != nullptr && Ini(L"onboarded") == L"1", "tour: first start (no onboarded) shows it and remembers that");
    key(VK_ESCAPE);
    Check(detail::TakeTestLog().find(L"tray: background notice after the tour") != std::wstring::npos, "tour: the background notice follows the first-start tour");
    StartupWelcome(1);
    Check(detail::WelcomeTourWindow() != nullptr, "tour: --welcome-tour shows it even when onboarded");
    key(VK_ESCAPE);
    printf("%d PNGs written to %ls, %d failures\n", n, dir.c_str(), g_fail);
    return g_fail;
}

// ---------------------------------------------------------------- logo, glyphs, transparency
namespace w12 {
using Microsoft::WRL::ComPtr;
struct Sheet {
    ComPtr<IWICImagingFactory> wic; ComPtr<ID2D1Factory> d2d; ComPtr<IDWriteFactory> dw; ComPtr<IWICBitmap> bmp; ComPtr<ID2D1RenderTarget> rt;
    bool Begin(UINT w, UINT h) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
        if (!wic || !d2d || FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
        if (FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(), &rt))) return false;
        rt->BeginDraw();
        return true;
    }
    ComPtr<ID2D1Bitmap> Logo(const ui::LogoColors& c, int px) {
        std::vector<UINT32> bits(size_t(px) * px);
        ui::RenderLogo(px, c, bits.data(), true);
        ComPtr<ID2D1Bitmap> b;
        rt->CreateBitmap(D2D1::SizeU(px, px), bits.data(), px * 4,
                         D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &b);
        return b;
    }
    bool End(const std::wstring& png) {
        if (FAILED(rt->EndDraw())) return false;
        ComPtr<IWICStream> st; ComPtr<IWICBitmapEncoder> en; ComPtr<IWICBitmapFrameEncode> fr;
        wic->CreateStream(&st); st->InitializeFromFilename(png.c_str(), GENERIC_WRITE);
        wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en); en->Initialize(st.Get(), WICBitmapEncoderNoCache);
        en->CreateNewFrame(&fr, nullptr); fr->Initialize(nullptr); fr->WriteSource(bmp.Get(), nullptr); fr->Commit();
        return SUCCEEDED(en->Commit());
    }
};

// appwin_harness logo <dir>: the accent logo for the Windows accent, each swatch and a few custom colours: every icon size 1:1
// on a light and a dark background (taskbar-like), 16 px magnified, and 256 px. Also checks the cache and Pluto blue identity.
int LogoSheet(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    struct Row { std::wstring name; ui::LogoColors c; };
    std::vector<Row> rows;
    CfgSet(L"accent.windows", L"1");
    ui::LogoColors win = ui::LogoColorsNow();
    rows.push_back({L"Windows accent", win});
    for (auto& s : ui::AccentSwatches()) rows.push_back({s.name, ui::LogoColorsFrom(s.light)});
    for (UINT32 c : {0x3A86FFu, 0xFFD166u, 0x2B2B2Bu, 0xE81123u}) rows.push_back({L"Custom " + ui::HexColor(c), ui::LogoColorsFrom(c)});
    Check(ui::LogoColorsFrom(0x1B5FDB) == ui::LogoColors{}, "Pluto blue gives the icon's own #4FB3FF -> #1E5EFF");
    CfgSet(L"accent.windows", L"0"); CfgSet(L"accent", L"#0F7B0F");
    Check(ui::LogoColorsNow() == ui::LogoColorsFrom(0x0F7B0F), "LogoColorsNow follows the chosen swatch");
    HICON a = ui::LogoIcon(20), b = ui::LogoIcon(20);
    Check(a && a == b, "LogoIcon cached per (colours, size)");
    CfgSet(L"accent", L"#B01E50");
    Check(ui::LogoIcon(20) != a, "a new accent makes a new icon");
    CfgSet(L"accent.windows", L"1");
    for (auto& r : rows) wprintf(L"  %-16s top %s bottom %s\n", r.name.c_str(), ui::HexColor(r.c.top).c_str(), ui::HexColor(r.c.bottom).c_str());

    const int sizes[] = {16, 20, 24, 32, 40, 48, 64};
    const float rowH = 84, labelW = 150, panelW = 16 + 20 + 24 + 32 + 40 + 48 + 64 + 8 * 12;
    UINT W = UINT(labelW + 2 * panelW + 20 + 80 + 20), H = UINT(rows.size() * rowH + 20);
    Sheet sh;
    if (!sh.Begin(W, H)) return 1;
    Theme t = ui::MakeTheme(false, sh.dw.Get());
    sh.rt->Clear(D2D1::ColorF(0xFFFFFF));
    {
        ui::Painter p(sh.rt.Get(), t, sh.dw.Get());
        p.FillRound(D2D1::RectF(labelW, 0, labelW + panelW, float(H)), 0, D2D1::ColorF(0xEEEEEE));                 // light taskbar
        p.FillRound(D2D1::RectF(labelW + panelW, 0, labelW + 2 * panelW, float(H)), 0, D2D1::ColorF(0x1C1C1C));    // dark taskbar
        for (size_t i = 0; i < rows.size(); ++i) {
            float y = 10 + i * rowH;
            p.Text(rows[i].name, D2D1::RectF(10, y, labelW - 8, y + 64), 12.f, t.text, 0);
            for (int side = 0; side < 2; ++side) {
                float x = labelW + side * panelW + 12;
                for (int s : sizes) {
                    auto bm = sh.Logo(rows[i].c, s);
                    float top = std::floor(y + (64 - s) / 2.f);
                    sh.rt->DrawBitmap(bm.Get(), D2D1::RectF(x, top, x + s, top + s), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                    x += s + 12;
                }
            }
            auto b16 = sh.Logo(rows[i].c, 16);
            float x = labelW + 2 * panelW + 20;
            sh.rt->DrawBitmap(b16.Get(), D2D1::RectF(x, y - 8, x + 80, y + 72), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        }
    }
    bool ok = sh.End(dir + L"\\logo-sheet.png");
    // 256 px of each colour (drawn at 128) on alternating light / dark cells
    Sheet big;
    int cols = 6, cell = 150;
    UINT W2 = UINT(cols * cell), H2 = UINT(((rows.size() + cols - 1) / cols) * cell);
    if (!big.Begin(W2, H2)) return 1;
    big.rt->Clear(D2D1::ColorF(0xF3F3F3));
    {
        ui::Painter q(big.rt.Get(), t, big.dw.Get());
        for (size_t i = 0; i < rows.size(); ++i) {
            float x = float((i % cols) * cell), y = float((i / cols) * cell);
            if ((i / cols + i % cols) % 2) q.FillRound(D2D1::RectF(x, y, x + cell, y + cell), 0, D2D1::ColorF(0x202020));
            auto bm = big.Logo(rows[i].c, 256);
            big.rt->DrawBitmap(bm.Get(), D2D1::RectF(x + 11, y + 11, x + 139, y + 139), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    }
    ok = big.End(dir + L"\\logo-256.png") && ok;
    printf("logo sheets in %ls\n", dir.c_str());
    return ok && !g_fail ? 0 : 1;
}

// appwin_harness glyphs <png> <hex> [hex...]: each Segoe Fluent glyph at 16 and 20 DIP (x2) in its box (blue) with the box
// centre lines (red), to check that it renders (no empty box / wrong symbol) and where its ink sits.
int Glyphs(const std::wstring& png, const std::vector<UINT>& cps) {
    Sheet sh;
    int cols = 8; float cw = 120, ch = 90;
    UINT W = UINT(cols * cw), H = UINT(((cps.size() + cols - 1) / cols) * ch);
    if (!sh.Begin(W, H)) return 1;
    Theme t = ui::MakeTheme(false, sh.dw.Get());
    sh.rt->Clear(D2D1::ColorF(0xFFFFFF));
    {
        ui::Painter p(sh.rt.Get(), t, sh.dw.Get());
        for (size_t i = 0; i < cps.size(); ++i) {
            float x = (i % cols) * cw, y = (i / cols) * ch;
            wchar_t hex[16]; swprintf_s(hex, L"%04X", cps[i]);
            p.Text(hex, D2D1::RectF(x, y + 4, x + cw, y + 20), 12.f, t.textDim, 1);
            for (int k = 0; k < 2; ++k) {
                float sz = k ? 40.f : 32.f;   // 20 / 16 DIP at 2x
                float bx = x + 14 + k * 50, by = y + 30;
                D2D1_RECT_F box = D2D1::RectF(bx, by, bx + sz, by + sz);
                p.StrokeRound(box, 0, D2D1::ColorF(0x4F8FFF, 0.6f), 1.f);
                p.FillRound(D2D1::RectF(bx + sz / 2 - 0.5f, by, bx + sz / 2 + 0.5f, by + sz), 0, D2D1::ColorF(0xFF0000, 0.35f));
                p.FillRound(D2D1::RectF(bx, by + sz / 2 - 0.5f, bx + sz, by + sz / 2 + 0.5f), 0, D2D1::ColorF(0xFF0000, 0.35f));
                p.Glyph((wchar_t)cps[i], box, sz, t.text);
            }
        }
    }
    return sh.End(png) ? 0 : 1;
}


} // namespace w12

static int ParserChecks(const std::wstring& dir) {
    std::wstring err;
    zip::Archive archive;
    Check(archive.Open(dir + L"\\ordinary.zip", 2, &err) && archive.Entries().size() == 2 && archive.TotalEntries() == 3,
          "ZIP directory enumeration stops at requested count");
    if (archive.Entries().empty()) return 1;
    const auto entry = archive.Entries().front();
    std::string bytes;
    bool truncated = false;
    Check(archive.Extract(entry, bytes, 256, &truncated) && truncated && bytes == std::string(256, 'z'), "ZIP preview output cap");
    auto start = GetTickCount64();
    Check(!archive.Stream(entry, [](const char*, size_t){ return true; }, []{ return true; }), "ZIP cancellation");
    printf("ZIP cancel %llu ms\n", GetTickCount64() - start);
    zip::Archive limited;
    Check(!limited.Open(dir + L"\\ordinary.zip", 3, &err, 8), "ZIP directory byte cap");
    model::Scene scene;
    Check(model::LoadObj(dir + L"\\triangle.obj", scene, err, {}), "ordinary OBJ triangle");
    model::Scene empty;
    Check(!model::LoadObj(dir + L"\\long.obj", empty, err, {}) && err.find(L"8 MiB") != err.npos, "OBJ statement cap");
    model::LoadCtx stop{[]{ return true; }};
    start = GetTickCount64();
    Check(!model::LoadObj(dir + L"\\long.obj", empty, err, stop), "OBJ cancellation");
    printf("OBJ cancel %llu ms\n", GetTickCount64() - start);
    proj::Doc doc;
    Check(!proj::ParseAepMemory("RIFX", doc, {}, err, false), "short project header returns fallback");
    start = GetTickCount64();
    Check(!proj::ParseAepMemory(std::string("RIFX\0\0\0\14Egg!FREE\0\0\0\0", 20), doc, []{return true;}, err, false),
          "After Effects cancellation");
    printf("AE cancel %llu ms\n", GetTickCount64() - start);
    return g_fail ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    // Called by test-settings-persistence.py in an isolated copy of this harness.
    if (argc == 4 && !wcscmp(argv[1],L"config-write")) {
        ConfigLoad();
        for (int i = 0; i < 100; ++i) CfgSetInt(argv[2],i);
        CfgSet(argv[2],argv[3]);
        ConfigFlush();
        return ConfigSaveError() ? 1 : 0;
    }
    if (argc == 2 && !wcscmp(argv[1],L"config-retry")) {
        ConfigLoad();
        auto path = ConfigPath();
        auto attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !SetFileAttributesW(path.c_str(),attrs | FILE_ATTRIBUTE_READONLY)) return 2;
        CfgSet(L"retry.test",L"kept"); ConfigFlush();
        bool failed = ConfigSaveError() && CfgStr(L"retry.test",L"") == L"kept";
        if (!SetFileAttributesW(path.c_str(),attrs)) return 2;
        ConfigRetry(); ConfigFlush();
        return failed && !ConfigSaveError() ? 0 : 1;
    }
    if (argc == 3 && !wcscmp(argv[1], L"parser-checks")) return ParserChecks(argv[2]);
    if (argc < 2) { printf("usage: appwin_harness shoot <outdir> | selftest\n"); return 2; }
    OleInitialize(nullptr);
    if (argc > 1 && !wcscmp(argv[1], L"menu")) return MenuTest();
    if (argc > 1 && !wcscmp(argv[1], L"dialog")) return DialogLive(argc > 2 ? argv[2] : L"");
    if (argc > 2 && !wcscmp(argv[1], L"traymenu")) return tray::detail::SnapTrayMenu(argv[2], argc < 4) ? 0 : 1;
    if (argc > 2 && !wcscmp(argv[1], L"news")) return News(argv[2]);
    if (argc > 3 && !wcscmp(argv[1], L"glyphs")) {
        std::vector<UINT> cps;
        for (int i = 3; i < argc; ++i) cps.push_back((UINT)wcstoul(argv[i], nullptr, 16));
        return w12::Glyphs(argv[2], cps);
    }
    DeleteFileW((ExeDir() + L"\\pluto.ini").c_str());   // fresh settings next to the harness
    ConfigLoad();
    RegisterAllPreviewers();
    detail::SetAppWindowTestMode(true);
    SetMenuTestMode(true);   // a dropdown that isn't scripted is dismissed instead of shown

    WNDCLASSW wc{};
    wc.lpfnWndProc = OwnerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PlutoHarnessOwner";
    RegisterClassW(&wc);
    g_owner = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    detail::SetOwnerWindowForTest(g_owner);
    printf("ini: %ls\n", ConfigPath().c_str());

    std::wstring cmd = argv[1];
    int r = 2;
    if (cmd == L"shoot" && argc >= 3) r = Shoot(argv[2]);
    else if (cmd == L"said" && argc >= 3) r = Said(argv[2], argc >= 4 && !wcscmp(argv[3], L"--reader-pipe"));
    else if (cmd == L"shortcuts") {
        OpenSettings(); Pump(300);
        ShortcutTests(detail::SettingsWindow());
        r = g_fail;
    }
    else if (cmd == L"guide-search") r = GuideSearch(argc > 2 ? argv[2] : L"");
    else if (cmd == L"guide" && argc >= 3) r = GuideTasks(argv[2]);
    else if (cmd == L"switches" && argc >= 3) {
        CreateDirectoryW(argv[2], nullptr);
        OpenSettings(); Pump(300);
        ToggleMotionTests(detail::SettingsWindow(), argv[2]);
        ExportSettingsTests(detail::SettingsWindow(), argv[2]);
        r = g_fail;
    }
    else if (cmd == L"thumbs" && argc >= 3) {   // Settings > General > File Explorer thumbnails
        CreateDirectoryW(argv[2], nullptr);
        OpenSettings(); Pump(300);
        ThumbnailSettingsTests(detail::SettingsWindow(), argv[2]);
        r = g_fail;
    }
    else if (cmd == L"choices" && argc >= 3) {   // a page of Settings and the open list of one of its controls, as pictures
        CreateDirectoryW(argv[2], nullptr);
        r = 0;
        for (const wchar_t* theme : {L"dark", L"light"}) {
            CfgSet(L"theme", theme);
            OpenSettings(); Pump(300);
            AppWindow* w = detail::SettingsWindow();
            for (int page = 0; w && page < (int)w->NavItems().size(); ++page) {
                w->Select(page); Pump(200);
                SetMenuTestSnapshot(std::wstring(argv[2]) + L"\\list-" + theme + L".png");
                if (!w->TestClick(L"Open the preview")) { SetMenuTestSnapshot(L""); continue; }
                Pump(200);
                if (!w->SavePng(std::wstring(argv[2]) + L"\\page-" + theme + L".png")) r = 1;
                break;
            }
            CloseAll(); Pump(100);
        }
    }
    else if (cmd == L"selftest") r = SelfTest();
    else if ((cmd==L"storage" || cmd==L"performance") && argc>=3) {
        CreateDirectoryW(argv[2],nullptr);
        CfgSet(L"theme",L"dark");
        OpenSettings();
        auto* s=detail::SettingsWindow();
        if (!s) return 1;
        Pump(250);
        if (cmd==L"performance") PerformanceTests(s,argv[2]);
        else StorageTests(s,argv[2]);
        r=g_fail?1:0;
    }
    else if (cmd==L"support-damage") {
        auto state=components::Inspect(true);
        auto status=[&](const wchar_t* name) {
            for (const auto& row:state.items) if (row.name==name) return row.status;
            return std::wstring{};
        };
        Check(state.verified && status(L"FFmpeg")==L"Check failed","modified component identified");
        Check(status(L"Dialog support (32-bit)")==L"Missing","missing companion detected");
        Check(status(L"PDFium")==L"Verified","unaffected component verified");
        Check(components::Repair(ExeDir()+L"\\diagnostic-fixtures\\source.exe").starts_with(L"Test package matched"),
              "original package usable with damaged components");
        r=g_fail?1:0;
    }
    else if (cmd==L"support-legacy") {
        auto state=components::Inspect(true);
        Check(!state.verified && !state.repairable,"unreadable receipt disables launch and verification");
        Check(!components::Repair(ExeDir()+L"\\diagnostic-fixtures\\source.exe").starts_with(L"Test package matched"),
              "unreadable receipt rejects even the original package");
        r=g_fail?1:0;
    }
    else if (cmd==L"support" && argc>=3) {
        CfgSet(L"theme",L"dark");
        detail::OpenSettingsPage(detail::kSetLogs);
        auto* s=detail::SettingsWindow();
        if (!s) return 1;
        Pump(250);
        SupportSettingsTests(s,argv[2]);
        r=g_fail?1:0;
    }
    else if (cmd == L"look" && argc >= 3) r = LookShoot(argv[2]);
    else if (cmd == L"tour" && argc >= 3) r = TourTest(argv[2]);
    else if (cmd == L"traymenu-live" && argc >= 3) r = TrayMenuLive(argv[2]);
    else if (cmd == L"about" && argc >= 3) {
        CreateDirectoryW(argv[2], nullptr);
        for (const wchar_t* theme : {L"light", L"dark"}) {
            CfgSet(L"theme", theme);
            OpenSettings(); Pump(300);
            AboutTests(detail::SettingsWindow(), argv[2]);
            CloseAll();
        }
        r = g_fail ? 1 : 0;
    }
    else if (cmd == L"changelog" && argc >= 3) {
        CreateDirectoryW(argv[2], nullptr);
        for (const wchar_t* theme : {L"light", L"dark"}) {
            CfgSet(L"theme", theme);
            OpenSettings(); Pump(300);
            ChangelogTests(detail::SettingsWindow(), argv[2]);
            CloseAll();
        }
        r = g_fail ? 1 : 0;
    }
    else if (cmd == L"logo" && argc >= 3) r = w12::LogoSheet(argv[2]);
    else if (cmd == L"deps" && argc >= 3) r = DepsTest(argv[2]);
    CloseAll();
    DestroyWindow(g_owner);
    OleUninitialize();
    return r;
}
