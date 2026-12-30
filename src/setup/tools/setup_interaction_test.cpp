// Console test only. Exercise the real progress window without running setup's entry point or any install action.
#include "setup/setup_main.cpp"
#include "core/keymap.h"
#include "core/config.h"

static std::wstring binding;
std::wstring glimpse::CfgStr(const wchar_t*, const wchar_t*) { return binding; }

void glimpse::CfgSet(const wchar_t*, const std::wstring& value) { binding = value; }

static void Require(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL %s (%lu)\n", what, GetLastError());
        exit(1);
    }
}

static int s_anim = 1;   // 1 on, 2 off
static ui::LookPrefs TestLook() { ui::LookPrefs p; p.animations = s_anim; return p; }

// Every page at several scales and with a very long folder: the content must not run into the buttons.
static void Pages(const std::wstring& out) {
    const std::wstring longDir = L"D:\\Programs\\A folder with a long name\\" + std::wstring(90, L'm') + L"\\Another one inside it\\Pluto";
    const wchar_t* states[] = {L"not-installed", L"installed", L"upgrade", L"migrate", L"newer", L"installing", L"repairing", L"updating", L"done", L"done-update",
                               L"uninstall-confirm", L"uninstalling", L"uninstalled", L"error", L"move", L"upgrade-move", L"bad-folder", L"fresh-confirm", L"moving",
                               L"done-move", L"done-fresh"};
    int n = 0;
    for (auto s : states)
        for (auto scale : {L"1", L"1.25", L"1.5", L"2"})
            for (bool longPath : {false, true}) {
                const std::wstring png = out + L"\\" + s + (longPath ? L"-long-" : L"-") + scale + L".png";
                std::vector<std::wstring> a = {L"--ui-test", s, png, L"--scale", scale};
                if (longPath) { a.push_back(L"--query"); a.push_back(longDir); a.push_back(L"--dark"); }
                std::vector<wchar_t*> v;
                for (auto& x : a) v.push_back(x.data());
                g = App{};
                if (RunUiTest(int(v.size()), v.data(), 0) != 0 || g.bottom > kMeta) { fprintf(stderr, "FAIL page %ls %ls (%.0f > %.0f)\n", s, scale, g.bottom, kMeta); exit(1); }
                for (auto& c : g.ctls) if (c.rect.left < 0 || c.rect.right > kW || c.rect.bottom > kH) { fprintf(stderr, "FAIL %ls: %ls is cut off\n", s, c.id.c_str()); exit(1); }
                std::vector<ui::Node> nodes;
                std::vector<std::wstring> wrong;
                Describe(nodes);
                if (ui::NodeLines(nodes, {LONG(kW * g.scale), LONG(kH * g.scale)}, wrong).size() < 3) wrong.push_back(L"hardly anything described");
                for (auto& line : wrong) fprintf(stderr, "FAIL %ls for a screen reader: %ls\n", s, line.c_str());
                if (!wrong.empty()) exit(1);
                ++n;
            }
    g = App{};
    printf("PASS %d pages fit and are described\n", n);
    for (auto phase : {L"0.15", L"1"}) {
        g = App{};
        std::vector<std::wstring> args = {L"--ui-test", L"done-update", out + L"\\celebration-" + phase + L".png", L"--confetti", phase};
        std::vector<wchar_t*> argv;
        for (auto& a : args) argv.push_back(a.data());
        Require(RunUiTest(int(argv.size()), argv.data(), 0) == 0 && !ConfettiRunning(), "client-area celebration frame");
        Require(g.celebration.empty() == !wcscmp(phase, L"1"), "celebration expires");
    }
    for (int ms : {600, 1900, 3100, 3800, 4500}) {
        g = App{};
        std::wstring stamp = std::to_wstring(ms);
        std::vector<std::wstring> args = {L"--ui-test", L"upgrade", out + L"\\intro-" + stamp + L".png", L"--open", stamp, L"--dark"};
        std::vector<wchar_t*> argv;
        for (auto& a : args) argv.push_back(a.data());
        Require(RunUiTest(int(argv.size()), argv.data(), 0) == 0, "opening frame");
    }
    g = App{};
}

static void Press(WPARAM k) { SendMessageW(g.hwnd, WM_KEYDOWN, k, 0); }
static std::wstring Focused() { return g.focus >= 0 && g.focus < int(g.ctls.size()) ? g.ctls[g.focus].id : L""; }
static void Paint() { InvalidateRect(g.hwnd, nullptr, FALSE); UpdateWindow(g.hwnd); }

static void Window() {
    g.payload.totalBytes = 1;
    g.paths.defaultInstallDir = L"C:\\PlutoTest\\Pluto";
    g.dir = g.paths.defaultInstallDir;
    g.tSettings.on = true;
    ui::SetLookSource(TestLook);
    ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);

    // The opening: starts with the first picture, ends by itself, and a key ends it and still does its work.
    SetPage(Page::Install);
    Paint();
    Require(g.openT0 > 0 && OpenMs() < kOpenMs, "opening starts with the first picture");
    Press(VK_TAB);
    Require(g.openT0 < 0 && Focused() == L"change", "a key ends the opening and moves the focus at once");
    g.openT0 = 0;
    Paint();
    const auto t = g.ctls[1].hit;   // Start with Windows
    const bool was = g.tAutostart.on;
    const LPARAM pt = MAKELPARAM(int((t.left + 20) * g.scale), int((t.top + t.bottom) / 2 * g.scale));
    SendMessageW(g.hwnd, WM_MOUSEMOVE, 0, pt);
    SendMessageW(g.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pt);
    SendMessageW(g.hwnd, WM_LBUTTONUP, 0, pt);
    SendMessageW(g.hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, pt);
    SendMessageW(g.hwnd, WM_LBUTTONUP, 0, pt);
    Require(g.openT0 < 0 && g.tAutostart.on == was, "a double click skips without toggling a hidden control");
    Paint();
    SendMessageW(g.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pt);
    SendMessageW(g.hwnd, WM_LBUTTONUP, 0, pt);
    Require(g.tAutostart.on != was, "visible controls work after skipping");
    for (auto act : {ui::NodeAct::Focus, ui::NodeAct::Press, ui::NodeAct::Press}) {   // from a screen reader
        const bool before = g.tAutostart.on;
        ActOn(101, act);
        Require((g.tAutostart.on != before) == (act == ui::NodeAct::Press) && Focused() == g.ctls[1].id, "a screen reader moves the focus and flips the switch");
    }
    for (UINT down : {WM_LBUTTONDBLCLK, WM_LBUTTONDOWN}) {
        const bool before = g.tAutostart.on;
        SendMessageW(g.hwnd, down, MK_LBUTTON, pt);
        SendMessageW(g.hwnd, WM_LBUTTONUP, 0, pt);
        Require(g.tAutostart.on != before, "every fast click counts after the opening");
    }
    g.openT0 = 0;
    Paint();
    Press(VK_SPACE);
    Require(g.openT0 < 0 && g.tAutostart.on != was, "Space skips without activating a control");
    g.openT0 = 0;
    Paint();
    const double t0 = NowMs();
    for (MSG m; g.openT0 >= 0 && NowMs() - t0 < kOpenMs + 1500;) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(1);
    }
    const double took = NowMs() - t0;
    Require(g.openT0 < 0 && took >= kOpenMs - 30 && took < kOpenMs + 400, "the opening ends by itself after its time");
    Require(kOpenMs >= 4000 && kOpenMs <= 5000, "opening length");
    s_anim = 2;
    g.openT0 = 0;
    Paint();
    Require(g.openT0 < 0 && OpenMs() >= kOpenMs, "no opening without animations");
    s_anim = 1;
    printf("PASS opening (%.0f ms; key, click, by itself, animations off)\n", took);

    // Focus order = top to bottom, then the buttons; Enter without the keyboard focus = the primary.
    auto order = [&] {
        std::wstring s;
        g.focus = -1;
        for (size_t i = 0; i < g.ctls.size(); ++i) { Press(VK_TAB); s += (i ? L" " : L"") + Focused(); }
        return s;
    };
    g.inst_.exePresent = g.inst_.keyPresent = true;
    g.inst_.location = g.dir;
    g.inst_.exeVersion = L"0.9.0";
    SetPage(StartPage());
    Require(g.page == Page::Update && order() == L"change settings changelog uninstall update", "focus order while updating");
    Require(g.primaryId == L"update" && g.ctls[3].kind == Kind::Remove && g.ctls[3].rect.left == kPad, "Uninstall is apart from Update");
    g.inst_.exeVersion = GLIMPSE_VERSION_WSTR;
    SetPage(StartPage());
    Require(g.page == Page::Maintain && order() == L"change settings changelog uninstall repair", "focus order when installed");

    // Start fresh: the switch by keyboard keeps the focus; the question is asked; Esc goes back.
    g.focus = -1;
    Press(VK_TAB); Press(VK_TAB); Press(VK_SPACE);
    Require(!g.tSettings.on && Focused() == L"settings", "switch with the keyboard");
    OnCommand(L"repair");
    Require(g.page == Page::Fresh && !g.busy && g.primaryId == L"reset", "start fresh asks first");
    Press(VK_ESCAPE);
    Require(g.page == Page::Maintain && !g.busy && !g.tSettings.on, "Esc takes the question back");
    g.tSettings.on = true;

    // Propose a move, then switch to uninstall. Never enter a real worker.
    const std::wstring installed = g.dir;
    g.dir = L"D:\\Test\\Pluto";
    OnCommand(L"uninstall");
    Require(g.page == Page::Confirm && g.rows.front().value == installed &&
            WorkFolder(Action::Uninstall) == installed && Focused() == L"cancel", "uninstall targets only the installed copy");
    Press(VK_RETURN);
    Require(g.page == Page::Maintain && Moving() && !g.busy && WorkFolder(Action::Repair) == g.dir, "Enter safely returns to proposed move");
    g.dir = installed;

    // A folder that can't be used is refused with a reason and the earlier one stays.
    ChooseDir(g.dir + L"\\Inner");
    Require(g.folderCheck.valid() && !g.noteWarn, "validation in progress");
    OnCommand(L"uninstall");
    Require(g.page == Page::Maintain, "no competing command during folder check");
    Require(g.folderCheck.wait_for(std::chrono::seconds(10)) == std::future_status::ready, "folder check completes");
    FinishFolderCheck();
    Require(!g.dirProblem.empty() && !Moving() && g.noteWarn, "a bad folder is refused");
    g.dirProblem.clear();

    // A failure: what happened, and Try again.
    g.action = Action::Update;
    g.busy = true;
    SetPage(Page::Progress);
    OnWorkDone(new WorkResult{false, L"It didn't work.", 0, false});
    Require(g.page == Page::Error && g.primaryId == L"retry" && !ConfettiRunning() && g.exitCode == 1, "failure offers Try again");
    auto* blocked = new WorkResult{false, L"Windows security software blocked Pluto.exe (error 225). Check Protection history in Windows Security.", 0, false};
    blocked->securityBlock = ERROR_VIRUS_INFECTED;
    OnWorkDone(blocked);
    Require(g.page == Page::Error && !g.canRetry && order() == L"close", "security block has no retry");
    // Cancel while unpacking; gone once files are being replaced.
    g.cancel = std::make_shared<std::atomic<int>>(0);
    g.busy = true;
    SetPage(Page::Progress);
    Require(order() == L"changelog stop" && g.primaryId.empty(), "Cancel while unpacking, never the default button");
    OnCommand(L"stop");
    Require(g.cancel->load() == 1 && g.busy && g.page == Page::Progress, "Cancel asks the work to stop");
    g.cancel->store(2);
    SendMessageW(g.hwnd, WM_APP_PROGRESS, 8600, (LPARAM) new std::wstring(L"Closing Pluto"));
    Require(order() == L"changelog", "no Cancel once files are replaced");
    g.busy = false;
    g.cancel.reset();
    puts("PASS focus order, start fresh, refused folder, failure, cancel");

    // 720p and others: work area in pixels, a 31-high title bar.
    struct { float dpi, w, h; } screens[] = {{1, 1280, 672}, {1.25f, 1280, 660}, {1.5f, 1366, 696}, {2, 1920, 1000}, {1, 1024, 560}};
    for (auto& s : screens) {
        const float k = FitScale(s.dpi, s.w, s.h, 16 * s.dpi, 39 * s.dpi);
        Require(kH * k + 39 * s.dpi <= s.h + 1 && kW * k + 16 * s.dpi <= s.w + 1 && k >= 0.8f, "the window fits the work area and stays readable");
    }
    Require(FitScale(1, 1280, 672, 16, 39) == 1.f, "720p at 100% isn't scaled");
    puts("PASS small screens");
    g.inst_ = {};
    g.openT0 = -1;
    ShowWindow(g.hwnd, SW_HIDE);
    g.tAutostart.on = was;
}

int wmain(int argc, wchar_t** argv) {
    // Hotkeys and windows belong only to the test desktop. Never switch the input desktop.
    HDESK desktop = CreateDesktopW(Format(L"PlutoSetupTest-%lu", GetCurrentProcessId()).c_str(),
                                   nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    Require(desktop && SetThreadDesktop(desktop), "isolate desktop");
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM");
    if (argc > 1) Pages(argv[1]);
    g.inst = GetModuleHandleW(nullptr);
    D2D1_FACTORY_OPTIONS fo{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo, reinterpret_cast<void**>(g.d2d.GetAddressOf()));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g.dw.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g.wic));
    Require(g.d2d && g.dw && g.wic, "drawing factories");
    LoadTheme();
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g.inst;
    wc.lpszClassName = L"PlutoSetupBusyTest";
    Require(RegisterClassW(&wc) != 0, "test window class");
    g.hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 600, 460, nullptr, nullptr, g.inst, nullptr);
    Require(g.hwnd != nullptr, "test window");
    SetWindowPos(g.hwnd, nullptr, 0, 0, 700, 700, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Window();
    g.busy = true;
    g.action = Action::Update;
    g.inst_.exePresent = true;
    g.inst_.exeVersion = L"0.9.0.0";
    SetPage(Page::Progress);
    std::wstring installed, target;
    NewsVersions(installed, target);
    Require(installed == L"0.9.0.0" && target == GLIMPSE_VERSION_WSTR, "while updating: the old version is installed, this one is new");
    Require(g.ctls.size() == 1 && g.ctls.front().id == L"changelog", "progress controls");
    const auto r = g.ctls.front().rect;
    LPARAM pt = MAKELPARAM(int((r.left + r.right) * g.scale / 2), int((r.top + r.bottom) * g.scale / 2));
    SendMessageW(g.hwnd, WM_MOUSEMOVE, 0, pt);
    SendMessageW(g.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pt);
    SendMessageW(g.hwnd, WM_LBUTTONUP, 0, pt);
    auto news = [] { return FindWindowW(L"PlutoChangelogWindow", nullptr); };
    Require(IsWindowVisible(news()), "open changelog with mouse");
    for (WPARAM key : {VK_RETURN, VK_SPACE}) {
        CloseChangelogWindow();
        Require(!news(), "close changelog");
        SendMessageW(g.hwnd, WM_KEYDOWN, VK_TAB, 0);
        SendMessageW(g.hwnd, WM_KEYDOWN, key, 0);
        Require(IsWindowVisible(news()), "open changelog with keyboard");
    }
    SendMessageW(g.hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    SendMessageW(g.hwnd, WM_CLOSE, 0, 0);
    Require(IsWindow(g.hwnd) && g.busy && g.page == Page::Progress, "close stays blocked during update");
    OnWorkDone(new WorkResult{true, {}, 0, false});
    Require(g.page == Page::Done && IsWindowVisible(news()) && g.celebration.empty() && !ConfettiRunning(), "background completion");
    StartCelebration(true, false);
    Require(g.celebration.empty(), "reduced motion");
    StartCelebration(true, true);
    Require(!g.celebration.empty() && !ConfettiRunning(), "update draws in Setup without a monitor overlay");
    SendMessageW(g.hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
    Require(g.celebration.empty(), "deactivation cancels celebration");
    StartCelebration(true, true);
    SendMessageW(g.hwnd, WM_SIZE, SIZE_MINIMIZED, 0);
    Require(g.celebration.empty(), "minimizing cancels celebration");
    NewsVersions(installed, target);
    Require(installed == GLIMPSE_VERSION_WSTR && target.empty(), "after the update: this version is installed");
    g.action = Action::Uninstall;
    NewsVersions(installed, target);
    Require(installed.empty() && target.empty(), "after uninstalling: nothing is marked");
    g.action = Action::Update;
    puts("PASS busy changelog (mouse, keyboard, close protection), background completion");

    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    // An installed Pluto that is running owns the default shortcut: check that it is left alone, then use K instead.
    const bool taken = !RegisterHotKey(news(), 1, mods, 'F');
    if (!taken) UnregisterHotKey(news(), 1);
    const UINT key = taken ? 'K' : 'F';
    const std::wstring base = taken ? L"Ctrl+Alt+Shift+K" : L"", local = taken ? L"Ctrl+Shift+K" : L"Ctrl+Shift+F";
    const keys::Combo chord{key, true, true, true};
    auto refresh = [&](const std::wstring& b) { binding = b; keys::SyncConfettiHotkeys(g.hwnd); };
    if (taken) {
        refresh(L"");
        Require(!keys::ConfettiRegistered({'F', true, true, true}), "leave another program's shortcut alone");
        puts("note: the default shortcut belongs to a running Pluto, tested with K");
    }
    refresh(base);
    Require(keys::ConfettiRegistered(chord), "global hotkey");
    Require(keys::IsConfettiHotkey(0x4100 + key, MAKELPARAM(mods, key)), "notification");
    Require(!keys::IsConfettiHotkey(0x4100 + key, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, key)), "old shortcut");
    refresh(local);
    Require(!keys::ConfettiRegistered(chord) && !keys::ConfettiRegistered({key, true, true, false}), "short binding stays local");
    Require(RegisterHotKey(news(), 1, mods, key) != 0, "claim released shortcut");
    refresh(base);
    Require(!keys::ConfettiRegistered(chord), "respect conflicting shortcut");
    UnregisterHotKey(news(), 1);
    refresh(L"Ctrl+Alt+Shift+J");
    Require(keys::ConfettiRegistered({'J', true, true, true}), "rebind globally");
    refresh(L"none");
    Require(!keys::ConfettiRegistered({'J', true, true, true}), "unbind");
    refresh(base);
    keys::ClearConfettiHotkeys(g.hwnd);
    Require(RegisterHotKey(news(), 1, mods, key) != 0, "exit releases shortcut");
    UnregisterHotKey(news(), 1);
    puts("PASS global shortcut, local override, conflict, rebind, unbind and exit");
    DestroyWindow(g.hwnd);
    g.icon.Reset(); g.rt.Reset(); g.wic.Reset(); g.dw.Reset(); g.d2d.Reset();   // before COM unloads what they come from
    CoUninitialize();
    return 0;
}
