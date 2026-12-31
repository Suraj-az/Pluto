// PlutoSetup.exe - the one installer / updater / uninstaller for Pluto (per user, no admin rights).
//
//   PlutoSetup.exe                   window, one state per situation:
//                                      not installed          -> Install
//                                      Glimpse installed      -> "Glimpse is now Pluto": update, settings move over
//                                      older Pluto installed  -> Update x.y.z -> this version (or Repair / Uninstall)
//                                      same version           -> already installed: Repair / Uninstall
//                                      both: Change location = move, Keep settings off = start fresh (asks first)
//                                      newer Pluto installed  -> warning, Uninstall (or Close)
//   PlutoSetup.exe /S                silent install, update or Glimpse migration (keeps settings; relaunches if it was running)
//   PlutoSetup.exe /D=<folder>       install folder for a new install (default %LOCALAPPDATA%\Programs\Pluto)
//   PlutoSetup.exe /uninstall [/S] [/removesettings]
// Exit codes: 0 ok, 1 failed, 2 cancelled, 3 a newer version is installed (silent).
//
// Test switches (environment):
//   PLUTO_SETUP_SANDBOX=<dir>          everything goes to <dir> (see setup_core.h); never touches the real install
//   PLUTO_SETUP_AUTOCLICK=a,b,...      drives the window: before each action the page is captured, then the action
//                                      runs. Actions: install update repair uninstall cancel close launch (buttons),
//                                      autostart startmenu keep settings guide (toggles), changelog (the link), dir=<folder>,
//                                      reset (start fresh: the answer to its question), stop (Cancel while unpacking)
//   PLUTO_SETUP_PNG=<prefix>           captures go to <prefix>-NN-<page>.png (PrintWindow). Without AUTOCLICK the
//                                      first page is captured and the window closes: nothing is installed.
//   PLUTO_SETUP_THEME=light|dark       instead of following Windows
//   PLUTO_SETUP_FAKE_VERSION=x.y.z     sandbox only: pretend the installed Pluto has this version (page tests)
// Test switch (command line, renders off-screen, touches nothing - no registry, no files except the PNG):
//   PlutoSetup.exe --ui-test <state> <png> [--scale 1.5] [--dark] [--tab n] [--percent n] [--size WxH] [--query text] [--installed x.y.z] [--open ms]
//     states: not-installed installed upgrade migrate newer installing repairing updating done done-update
//             uninstall-confirm uninstalling uninstalled error changelog changelog-end changelog-search
//             move upgrade-move bad-folder fresh-confirm moving done-move done-fresh
//     --open: the opening animation at that moment. --query: the install folder for the pages. The .txt report says fits=0 when
//     the content would run into the buttons.
#include "ui/strings.h"
#include "setup/setup_changelog.h"
#include "setup/setup_confetti.h"
#include "setup/setup_engine.h"
#include "setup/setup_ui.h"
#include "core/util.h"
#include "core/version.h"
#include "ui/ui.h"
#include "ui/ui_tree.h"
#include <dwmapi.h>
#include <windowsx.h>
#include <shellapi.h>
#include <atomic>
#include <cmath>
#include <random>
#include <thread>
#include <future>

using namespace glimpse;
using namespace glimpse::setup;

namespace {

// Window size in DIPs (the client area): close to square, the same for every page. Content is laid out in DIPs and scaled by the
// monitor's DPI. A centred header, settings cards, package details and a stable action bar.
constexpr float kW = 520, kH = 584, kFoot = 72, kMeta = kH - kFoot - 48;
constexpr float kPad = 28, kRow = 56, kRowPad = 16, kTextL = 52, kGap = 8, kMark = 96;
constexpr double kRevealMs = 3500, kOpenMs = 4500;   // first content, then fully visible
constexpr float kCardL = kPad, kCardR = kW - kPad;
constexpr UINT WM_APP_PROGRESS = WM_APP + 1, WM_APP_HINT = WM_APP + 2, WM_APP_DONE = WM_APP + 3;
constexpr UINT_PTR TIMER_AUTO = 1, TIMER_ANIM = 2, TIMER_FOLDER = 3;

enum class Page { Install, Migrate, Update, Maintain, Newer, Confirm, Fresh, Progress, Done, Error };
const wchar_t* PageName(Page p) {
    switch (p) {
    case Page::Install: return L"install"; case Page::Migrate: return L"migrate"; case Page::Update: return L"update";
    case Page::Maintain: return L"maintain";
    case Page::Newer: return L"newer"; case Page::Confirm: return L"confirm-uninstall"; case Page::Fresh: return L"confirm-fresh"; case Page::Progress: return L"progress";
    case Page::Done: return L"done"; default: return L"error";
    }
}

struct Opt { bool on = false; ui::Anim knob; };   // a switch's value
enum class Kind { Primary, Button, Remove, Link, Toggle, Check };   // Remove = Uninstall, set apart
struct Ctl {                                      // one interactive control; the vector is the Tab order
    std::wstring id, text;
    Kind kind = Kind::Button;
    D2D1_RECT_F rect{}, hit{};                  // drawn rect, click area (empty = rect)
    Opt* opt = nullptr;
    bool hover = false, pressed = false;
    ui::Anim hv;
};
struct RowSpec {                                  // a line of the list card
    wchar_t glyph = 0;
    std::wstring label, value;
    int tone = 0;                                 // value colour: 0 dim, 1 accent + semibold
    float top = 0, reserve = 0;                   // reserve = width taken by a control at the right
    int ctl = -1;                                 // index into ctls (a button / toggle in this row)
    bool first = false;                           // of its card
    bool isDir = false;                           // value is the install folder (fitted at draw time)
};
struct WorkResult { bool ok; std::wstring error; int wasRunning; bool migrated; std::wstring restart; bool cancelled = false, moved = false, leftovers = false; DWORD securityBlock = 0; };

struct App {
    HINSTANCE inst = nullptr;
    HWND hwnd = nullptr;
    float scale = 1;
    ComPtr<ID2D1Factory1> d2d;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1Bitmap> icon;
    Skin skin;
    bool offscreen = false;          // rendering for a PNG (no backdrop behind it: the page colour stands in)

    Paths paths;
    Installed inst_;
    OldGlimpse old;          // a Glimpse (before 1.3) install to migrate
    bool migrated = false;
    PayloadInfo payload;
    Page page = Page::Install, before = Page::Install;
    Action action = Action::Install;
    std::wstring dir;
    bool startedForUninstall = false;
    std::future<std::pair<std::wstring, std::wstring>> folderCheck;

    Opt tAutostart, tStartMenu, tKeep, tGuide, tTour;   // tTour / tGuide: the check boxes of the done page
    Opt tSettings;                           // keep settings and shortcuts when repairing, updating or moving; off = start fresh
    Action pending = Action::Repair;         // what "Start fresh" goes on with
    std::wstring dirProblem;                 // why the folder just chosen can't be used (the earlier one stays)
    bool moved = false, fresh = false, leftovers = false;   // how the work ended
    std::wstring cameFrom;                   // the old folder after a move
    std::shared_ptr<std::atomic<int>> cancel;
    float mark = kMark, top = 28;                          // where the mark starts: lower on the pages with little on them
    float bottom = 0, actions = 0;           // where the content ends and the buttons start
    bool skipClick = false;                  // the last click ended the opening: its double click does nothing either
    double openT0 = 0, openAt = -1;          // the opening animation: started (0 = not yet, < 0 = over); openAt: tests
    std::vector<Ctl> ctls;
    std::vector<RowSpec> rows;
    std::vector<D2D1_RECT_F> cards;
    D2D1_RECT_F progCard{}, errCard{}, noteRect{};
    std::wstring note;
    bool noteWarn = false;
    std::wstring primaryId, secondaryId;     // the footer's right-most and second button (test driver)
    int focus = -1;                          // index into ctls
    bool showFocus = false;                  // the 2 px ring appears once the keyboard is used
    bool tracking = false, animTimer = false;
    std::vector<float> celebration;
    double celebrationStart = 0;

    // progress
    float progTarget = 0, progShown = 0;
    ProgressHint hint;
    double hintT0 = 0, lastFrame = 0;
    std::wstring status;
    std::wstring error;
    bool busy = false, doneOk = false, keptSettings = true, canRetry = false;
    std::thread worker;
    int exitCode = 2;

    // test driver
    std::vector<std::wstring> autoActions;
    size_t autoIdx = 0;
    std::wstring pngPrefix;
    int snapN = 0;
    double pageShownAt = 0;
    bool snapped = false, snappedProgress = false;
} g;

const Theme& T() { return g.skin.th; }

// ---------------------------------------------------------------- log
HANDLE g_log = INVALID_HANDLE_VALUE;
void LogLine(const std::wstring& s) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t ts[32]; swprintf_s(ts, L"%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    std::string u = WideToUtf8(ts + s) + "\r\n";
    DWORD n; WriteFile(g_log, u.data(), DWORD(u.size()), &n, nullptr);
}
void OpenLog() {
    std::wstring path;
    if (g.paths.sandbox) { CreateDirs(g.paths.sandboxRoot); path = g.paths.sandboxRoot + L"\\setup.log"; }
    else { wchar_t t[MAX_PATH + 1]; GetTempPathW(_countof(t), t); path = std::wstring(t) + L"PlutoSetup.log"; }
    g_log = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    LogLine(L"---- PlutoSetup " GLIMPSE_VERSION_WSTR L" " + std::wstring(GetCommandLineW()) + (g.paths.sandbox ? L" [sandbox " + g.paths.sandboxRoot + L"]" : L""));
}

// ---------------------------------------------------------------- theme
// The setup follows Windows (light / dark), also while it is open. PLUTO_SETUP_THEME=light|dark overrides it for tests.
bool UseDark() {
    std::wstring o = ToLower(EnvVar(L"PLUTO_SETUP_THEME"));
    if (o == L"dark") return true;
    if (o == L"light") return false;
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}
void LoadTheme() {
    int was = g.skin.th.backdrop;
    g.skin = MakeSkin(g.dw.Get(), UseDark());
    if ((was != 0) != (g.skin.th.backdrop != 0)) { g.rt.Reset(); g.icon.Reset(); }   // alpha mode of the target changes
}
void ApplyFrameTheme() {
    // Solid: caption in the page colour, the window reads as one surface (Windows 11's own apps). Subtle: Mica behind both.
    if (!ui::ApplyWindowLook(g.hwnd, T()) && T().backdrop) {
        g.skin = Skin{ui::MakeTheme(T().dark, g.dw.Get(), false), g.skin.ok, g.skin.err, g.skin.warn};
        g.rt.Reset(); g.icon.Reset();
        ui::ApplyWindowLook(g.hwnd, T());
    }
}

// ---------------------------------------------------------------- strings
std::wstring SizeText(uint64_t b) {
    wchar_t s[32];
    swprintf_s(s, L"%.0f MB", double(b) / (1024.0 * 1024.0));
    return s;
}
std::wstring InstalledVer() { std::wstring v = g.inst_.Version(); return v.empty() ? L"unknown" : v; }

// Pluto is installed and another folder is chosen.
bool Moving() { return g.inst_.Present() && !SamePath(g.dir, g.inst_.location); }
bool CanStop() { return g.busy && g.action != Action::Uninstall && g.cancel && g.cancel->load() == 0; }

// The centred lines under the mark. With `to`, the version line shows "from -> to".
struct Head { std::wstring title, status, desc, from, to; };
Head Header() {
    const std::wstring ver = GLIMPSE_VERSION_WSTR, iv = InstalledVer();
    const bool newer = g.inst_.Present() && CompareVersions(g.inst_.Version(), ver) < 0;
    switch (g.page) {
    case Page::Install: return {L"Pluto", L"Version " + ver, L"Preview files with Space in File Explorer."};
    case Page::Migrate: return {L"Glimpse is now Pluto", L"", L"Same app, new name. Your settings move over.", g.old.version, ver};
    case Page::Update: return {L"Pluto", L"", g.tSettings.on ? L"Update keeps your settings and shortcuts." : L"Update resets settings and shortcuts.", iv, ver};
    case Page::Maintain: return {L"Pluto", Moving() ? L"Move your installation" : L"Manage your installation",
                                Moving() ? L"Pluto will reopen from the new folder." : L"Repair replaces the app files in the folder below."};
    case Page::Fresh: return {L"Start fresh?", L"Pluto goes back to its default settings.", L"Your own files and projects aren't touched."};
    case Page::Newer: return {L"Pluto", L"Version " + iv + L" is installed", L"It is newer than this setup (" + ver + L")."};
    case Page::Confirm: return {L"Uninstall Pluto?", L"Version " + iv, L"Pluto is closed and removed from this PC."};
    case Page::Progress: {
        Head h{Moving() ? L"Moving Pluto" : g.action == Action::Install ? L"Installing Pluto" : g.action == Action::Update ? L"Updating Pluto"
             : g.action == Action::Repair ? L"Repairing Pluto" : L"Uninstalling Pluto", L"Version " + (g.action == Action::Uninstall ? iv : ver), L"Keep Setup open until it finishes."};
        if (newer && g.action == Action::Update) { h.from = iv; h.to = ver; }
        return h;
    }
    case Page::Done: {
        std::wstring title = g.moved ? L"Pluto was moved" : g.action == Action::Install ? L"Pluto is ready" : g.action == Action::Update ? L"Pluto was updated"
                           : g.action == Action::Repair ? (g.fresh ? L"Pluto starts fresh" : L"Pluto is repaired") : L"Pluto was uninstalled";
        if (g.action == Action::Uninstall)
            return {title, L"Version " + iv + L" was removed",
                    g.keptSettings ? L"Your settings were kept for a later reinstall." : L"Pluto and its settings were removed from this PC."};
        std::wstring desc = g.fresh ? L"It starts with its default settings." : g.moved ? L"Your settings and shortcuts came along." : g.migrated ? L"Glimpse was replaced. Your settings came along."
                          : g.action == Action::Update ? L"Your settings were kept."
                          : g.action == Action::Repair ? L"The program files were reinstalled."
                          : L"Select a file in File Explorer and press Space.";
        return {title, L"Version " + ver + L" is installed", desc};
    }
    default: return {L"Setup couldn't finish", g.canRetry ? L"Check the details before retrying." : L"Setup stopped. See the details below.", L""};
    }
}

// Middle ellipsis so both the drive and the folder name stay visible.
std::wstring FitPath(ui::Painter& p, const std::wstring& s, float maxW, float size, bool strong) {
    auto weight = strong ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    maxW -= 6;   // rounding and overhang at fractional DPI
    if (s.size() <= 160 && p.MeasureText(s, size, weight) <= maxW) return s;
    // Keep the drive and the end of the path. Avoid a DirectWrite layout per
    // character on each frame for long folder names.
    size_t lo = 0, hi = std::min<size_t>(s.size(), 160);
    std::wstring best = L"…";
    while (lo < hi) {
        size_t n = (lo + hi + 1) / 2;
        size_t head = std::min(n, std::max<size_t>(3, n > 24 ? n - 24 : n / 3));
        size_t tail = s.size() - (n - head);
        if (head && IS_HIGH_SURROGATE(s[head - 1])) --head;
        if (tail < s.size() && IS_LOW_SURROGATE(s[tail])) ++tail;
        auto t = s.substr(0, head) + L"…" + s.substr(tail);
        if (p.MeasureText(t, size, weight) <= maxW) { best = std::move(t); lo = n; }
        else hi = n - 1;
    }
    return best;
}

// DirectWrite measure of a wrapped paragraph / a single line.
float MeasureHeight(const std::wstring& text, float size, float width) {
    ComPtr<IDWriteTextFormat> f;
    ComPtr<IDWriteTextLayout> l;
    if (!g.dw || FAILED(g.dw->CreateTextFormat(T().uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f)) ||
        FAILED(g.dw->CreateTextLayout(text.c_str(), UINT32(text.size()), f.Get(), width, 1000.f, &l)))
        return size * 1.5f;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return std::ceil(m.height);
}
float ButtonWidth(const std::wstring& text, float minW = 96) {
    float w = 0;
    ComPtr<IDWriteTextFormat> f;
    ComPtr<IDWriteTextLayout> l;
    if (g.dw && SUCCEEDED(g.dw->CreateTextFormat(T().uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                                 DWRITE_FONT_STRETCH_NORMAL, 14.f, L"", &f)) &&
        SUCCEEDED(g.dw->CreateTextLayout(text.c_str(), UINT32(text.size()), f.Get(), 1000.f, 100.f, &l))) {
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
        w = m.widthIncludingTrailingWhitespace;
    }
    return std::max(minW, std::ceil(w) + 32);
}

// ---------------------------------------------------------------- layout
int AddCtl(const std::wstring& id, Kind k, const D2D1_RECT_F& r, const std::wstring& text = L"", Opt* o = nullptr) {
    Ctl c;
    c.id = id; c.kind = k; c.rect = r; c.text = text; c.opt = o;
    g.ctls.push_back(std::move(c));
    return int(g.ctls.size()) - 1;
}

bool NewsLink() { return g.page != Page::Confirm && g.page != Page::Fresh && g.page != Page::Error && !((g.page == Page::Done || g.page == Page::Progress) && g.action == Action::Uninstall); }

void Build() {
    g.ctls.clear(); g.rows.clear(); g.cards.clear(); g.note.clear(); g.noteWarn = false;
    g.progCard = g.errCard = g.noteRect = D2D1_RECT_F{};
    g.primaryId = g.secondaryId = L"";
    const std::wstring ver = GLIMPSE_VERSION_WSTR, iv = InstalledVer();
    float y = g.top + g.mark + 112;
    auto begin = [&] { g.cards.push_back(R(kCardL, y, kCardR, y)); };
    auto row = [&](wchar_t gl, std::wstring label, std::wstring value, int tone = 0, bool isDir = false) {
        RowSpec r;
        r.glyph = gl; r.label = std::move(label); r.value = std::move(value); r.tone = tone; r.isDir = isDir;
        r.top = y; r.first = y == g.cards.back().top;
        y += kRow;
        g.rows.push_back(std::move(r));
    };
    auto endCard = [&] { g.cards.back().bottom = y; y += kGap; };
    auto rowButton = [&](const wchar_t* id, const std::wstring& text) {
        RowSpec& r = g.rows.back();
        float w = ButtonWidth(text, 88), cy = r.top + kRow / 2;
        r.ctl = AddCtl(id, Kind::Button, R(kCardR - kRowPad - w, cy - kBtnH / 2, kCardR - kRowPad, cy + kBtnH / 2), text);
        r.reserve = w + 16;
    };
    auto rowToggle = [&](const wchar_t* id, Opt& o) {
        RowSpec& r = g.rows.back();
        float cy = r.top + kRow / 2;
        r.ctl = AddCtl(id, Kind::Toggle, R(kCardR - kRowPad - 40, cy - 10, kCardR - kRowPad, cy + 10), L"", &o);
        g.ctls[r.ctl].hit = R(kCardL, r.top, kCardR, r.top + kRow);
        r.reserve = 40 + 8 + 36;
    };
    auto rowCheck = [&](const wchar_t* id, Opt& o) {
        RowSpec& r = g.rows.back();
        float cy = r.top + kRow / 2;
        r.ctl = AddCtl(id, Kind::Check, R(kCardR - kRowPad - 20, cy - 10, kCardR - kRowPad, cy + 10), L"", &o);
        g.ctls[r.ctl].hit = R(kCardL, r.top, kCardR, r.top + kRow);
        r.reserve = 20 + 12;
    };
    auto noteText = [&](const std::wstring& t, bool warn = false) {
        if (t.empty()) return;
        g.note = t;
        g.noteWarn = warn && !g.folderCheck.valid();
        float h = MeasureHeight(t, 12.f, kCardR - kCardL - 16);
        g.noteRect = R(kCardL + 8, y, kCardR - 8, y + h);
        y += h + 4;
    };
    // Where Pluto is or goes. Another folder than the installed one is a move, and says so.
    auto location = [&](const wchar_t* label) {
        begin();
        row(ui::Icon::Folder, Moving() ? L"Move to" : label, L"", Moving() ? 1 : 0, true);
        rowButton(L"change", L"Change…");
        if (Moving()) row(ui::Icon::Folder, L"Installed now in", g.inst_.location, 0, true);
        endCard();
    };
    auto installed = [&] {
        begin();
        row(kIconTag, L"Installed version", iv);
        row(kIconSettings, L"Keep settings and shortcuts", g.tSettings.on ? L"Turn off to start fresh" : L"Starts fresh. Setup asks once more");
        rowToggle(L"settings", g.tSettings);
        endCard();
    };
    std::vector<std::pair<std::wstring, std::wstring>> foot;   // buttons left -> right; the last one is the primary
    switch (g.page) {
    case Page::Install:
        location(L"Installation location");
        begin();
        row(kIconPower, L"Start with Windows", L"Pluto waits quietly near the clock");
        rowToggle(L"autostart", g.tAutostart);
        row(kIconStart, L"Add to Start menu", L"Find Pluto, its settings and the guide in Start");
        rowToggle(L"startmenu", g.tStartMenu);
        endCard();
        noteText(g.dirProblem, true);
        foot = {{L"cancel", msg::Get(msg::Id::SetupCancel)}, {L"install", msg::Get(msg::Id::SetupInstall)}};
        break;
    case Page::Migrate:
        location(L"New location");
        begin();
        row(kIconTag, L"Installed version", L"Glimpse " + (g.old.version.empty() ? L"(unknown)" : g.old.version));
        endCard();
        if (!g.dirProblem.empty()) noteText(g.dirProblem, true);
        else noteText(L"Glimpse is closed and removed. Its Start menu and startup shortcuts are made again for Pluto.");
        foot = {{L"cancel", msg::Get(msg::Id::SetupCancel)}, {L"update", msg::Get(msg::Id::SetupUpgrade)}};
        break;
    case Page::Update:
        location(L"Installation location");
        installed();
        if (!g.dirProblem.empty()) noteText(g.dirProblem, true);
        else if (g.old.Present()) noteText(L"The old Glimpse installation is removed as part of the update.");
        else if (g.inst_.ScriptInstall()) noteText(L"The script-based installation from version 1.0 is replaced by this one.");
        foot = {{L"uninstall", msg::Get(msg::Id::SetupUninstall)}, {L"update", Moving() ? msg::Get(msg::Id::SetupUpdateMove) : msg::Get(msg::Id::SetupUpdate)}};
        break;
    case Page::Maintain:
        location(L"Installation location");
        installed();
        if (!g.dirProblem.empty()) noteText(g.dirProblem, true);
        else if (g.old.Present()) noteText(L"The old Glimpse installation is removed too.");
        foot = {{L"uninstall", msg::Get(msg::Id::SetupUninstall)}, {L"repair", Moving() ? msg::Get(msg::Id::SetupMove) : msg::Get(msg::Id::SetupRepair)}};
        break;
    case Page::Fresh:   // the separate question: exactly what is lost, and what isn't
        begin();
        row(kIconSettings, L"All settings", L"Look, preview, players, file types, Explorer thumbnails, storage limit");
        row(0xE765, L"Keyboard shortcuts", L"Keys you changed and favourite quick actions");
        row(kIconPower, L"Start with Windows", L"On again, with a shortcut in the Start menu");
        endCard();
        noteText(L"Kept: your files, editing drafts, recovery files, recordings and caches. A copy of the old settings is saved as " +
                 std::wstring(kResetBackup) + L" in Pluto's data folder.");
        foot = {{L"cancel", msg::Get(msg::Id::SetupCancel)}, {L"reset", msg::Get(msg::Id::SetupFresh)}};
        break;
    case Page::Newer:
        begin();
        row(ui::Icon::Folder, L"Installation location", L"", 0, true);
        endCard();
        begin();
        row(kIconTag, L"Installed version", iv);
        endCard();
        noteText(L"To go back to " + ver + L", uninstall Pluto " + iv + L" first.");
        foot = {{L"uninstall", msg::Get(msg::Id::SetupUninstall)}, {L"close", msg::Get(msg::Id::SetupClose)}};
        break;
    case Page::Confirm:
        begin();
        row(ui::Icon::Folder, L"Installation location", g.inst_.location, 0, true);
        row(kIconSettings, L"Keep my settings", L"Used again if you install Pluto later");
        rowToggle(L"keep", g.tKeep);
        endCard();
        foot = {{L"cancel", msg::Get(msg::Id::SetupCancel)}, {L"uninstall", msg::Get(msg::Id::SetupUninstall)}};
        break;
    case Page::Progress:
        g.progCard = R(kCardL, y, kCardR, y + 84);
        y += 84 + kGap;
        if (CanStop()) foot = {{L"stop", msg::Get(msg::Id::SetupCancel)}};
        break;
    case Page::Done:
        begin();
        if (g.action == Action::Uninstall) {
            row(ui::Icon::Folder, L"Removed from", L"", 0, true);
            row(kIconSettings, L"Your settings", g.keptSettings ? L"Kept for a later reinstall" : L"Removed");
            endCard();
            foot = {{L"close", msg::Get(msg::Id::SetupClose)}};
        } else {
            row(ui::Icon::Folder, L"Installation location", L"", 0, true);
            endCard();
            if (g.action != Action::Repair || g.fresh) {   // after an install or an update: what to open when Pluto starts
                begin();
                row(ui::Icon::Play, L"Start the welcome tour", L"See how it works in under a minute"); rowCheck(L"tour", g.tTour);
                row(ui::Icon::Info, L"Open the guide", L"Shortcuts, supported files and tips"); rowCheck(L"guide", g.tGuide);
                endCard();
            }
            if (g.leftovers) noteText(L"Windows still uses some old files in " + g.cameFrom + L". They can be deleted after a restart.");
            foot = {{L"close", msg::Get(msg::Id::SetupClose)}, {L"launch", msg::Get(msg::Id::SetupLaunch)}};
        }
        break;
    case Page::Error: {
        float h = MeasureHeight(g.error, 14.f, kCardR - kCardL - kTextL - kRowPad);
        float ch = std::max(64.f, h + 32);
        g.errCard = R(kCardL, y, kCardR, y + ch);
        y += ch + kGap;
        if (g.canRetry) foot = {{L"close", msg::Get(msg::Id::SetupClose)}, {L"retry", msg::Get(msg::Id::SetupRetry)}};
        else foot = {{L"close", msg::Get(msg::Id::SetupClose)}};
        break;
    }
    }
    // Reserve one quiet information line above a stable action bar. Never let
    // changing the folder move a destructive action under the pointer.
    g.bottom = y;
    if (NewsLink()) {
        float w = ButtonWidth(L"View full changelog", 0) - 16;
        AddCtl(L"changelog", Kind::Link, R(kCardR - w, kMeta, kCardR, kMeta + kBtnH), L"View full changelog");
    }
    g.actions = kH - kFoot + 16;
    const float gap = 12, half = (kCardR - kCardL - gap) / 2;
    std::vector<D2D1_RECT_F> rects;
    for (size_t i = 0; i < foot.size(); ++i) {
        float x = foot.size() == 1 ? (kW - half) / 2 : kCardL + (half + gap) * float(i);
        rects.push_back(R(x, g.actions, x + half, g.actions + 40));
    }
    for (size_t i = 0; i < foot.size(); ++i) {
        const bool last = i + 1 == foot.size();
        AddCtl(foot[i].first, last && foot[i].first != L"stop" ? Kind::Primary : foot[i].first == L"uninstall" ? Kind::Remove : Kind::Button, rects[i], foot[i].second);
    }
    if (!foot.empty() && foot.back().first != L"stop") g.primaryId = foot.back().first;
    if (foot.size() > 1) g.secondaryId = foot[foot.size() - 2].first;
    g.focus = -1;
    for (size_t i = 0; i < g.ctls.size(); ++i) if (g.ctls[i].kind == Kind::Primary) g.focus = int(i);
}

void EndOpening();
void OnCommand(const std::wstring& id);

// What a screen reader gets: every text on the page and the controls, in reading order.
void Describe(std::vector<ui::Node>& out) {
    auto add = [&](int id, ui::NodeRole role, const std::wstring& name, const D2D1_RECT_F& r) -> ui::Node& {
        out.push_back({});
        ui::Node& n = out.back();
        n.id = id; n.role = role; n.name = name; n.rect = ui::NodeRect(r, g.scale);
        return n;
    };
    const Head hd = Header();
    const float hy = g.top + g.mark;
    add(1, ui::NodeRole::Text, hd.title, R(kPad, hy + 6, kW - kPad, hy + 46)).heading = 1;
    const std::wstring line = hd.to.empty() ? hd.status : hd.from.empty() ? L"Version " + hd.to : L"Version " + hd.from + L" to " + hd.to;
    if (!line.empty()) add(2, ui::NodeRole::Text, line, R(kPad, hy + 46, kW - kPad, hy + 68));
    if (!hd.desc.empty()) add(3, ui::NodeRole::Text, hd.desc, R(kPad, hy + 68, kW - kPad, hy + 90));
    if (g.page == Page::Progress) {
        ui::Node& n = add(4, ui::NodeRole::Progress, g.status, g.progCard);
        n.high = 100;
        n.now = std::round(g.progShown * 100);
        n.value = std::to_wstring(int(n.now)) + L"%";
    }
    if (g.page == Page::Error) add(5, ui::NodeRole::Text, g.error, g.errCard);
    for (size_t i = 0; i < g.rows.size(); ++i) {
        const RowSpec& r = g.rows[i];
        const std::wstring v = r.isDir && r.value.empty() ? g.dir : r.value;
        add(10 + int(i), ui::NodeRole::Text, v.empty() ? r.label : r.label + L": " + v, R(kCardL, r.top, kCardR, r.top + kRow));
    }
    if (!g.note.empty()) add(6, ui::NodeRole::Text, g.note, g.noteRect);
    for (size_t i = 0; i < g.ctls.size(); ++i) {
        const Ctl& c = g.ctls[i];
        std::wstring name = c.text, about;
        for (auto& r : g.rows) if (r.ctl == int(i)) { if (name.empty()) name = r.label; else about = r.label; }
        ui::Node& n = add(100 + int(i), c.opt ? ui::NodeRole::Toggle : c.kind == Kind::Link ? ui::NodeRole::Link : ui::NodeRole::Button, name,
                          c.hit.right > c.hit.left ? c.hit : c.rect);
        n.on = c.opt && c.opt->on;
        n.focused = int(i) == g.focus;
        n.help = about;
    }
}
void ActOn(int id, ui::NodeAct act) {
    if (id < 100 || id - 100 >= int(g.ctls.size())) return;
    if (g.openT0 >= 0) EndOpening();
    g.focus = id - 100;
    g.showFocus = true;
    if (act == ui::NodeAct::Press) { const std::wstring what = g.ctls[size_t(id - 100)].id; OnCommand(what); }   // may rebuild the controls or close
    if (g.hwnd && IsWindow(g.hwnd)) InvalidateRect(g.hwnd, nullptr, FALSE);
}

void Layout() {
    // Centre the whole group. Spend spare space above and below the cards.
    // Four-row moves and validation messages can borrow space from the mark.
    g.top = 24;
    g.mark = kMark;
    Build();
    if (g.bottom > kMeta) g.mark = std::max(52.f, kMark - (g.bottom - kMeta));
    g.top = std::clamp((kMeta - g.bottom + g.top + kMark - g.mark) * .5f, 12.f, 108.f);
    Build();
}

void SetPage(Page p) {
    g.celebration.clear();
    g.page = p;
    Layout();
    g.showFocus = false;
    if (p == Page::Confirm || p == Page::Fresh) {
        // Destructive choices require a deliberate click or explicit keyboard focus.
        for (int i = 0; i < int(g.ctls.size()); ++i)
            if (g.ctls[i].id == L"cancel") { g.focus = i; g.showFocus = true; }
    }
    g.pageShownAt = NowMs();
    g.snapped = false;
    if (g.hwnd) {
        InvalidateRect(g.hwnd, nullptr, FALSE);
        const Head hd = Header();
        ui::Announce(g.hwnd, hd.title + (p == Page::Error ? L". " + g.error : hd.desc.empty() ? L"" : L". " + hd.desc));
    }
}

// ---------------------------------------------------------------- rendering
bool EnsureTarget() {
    if (g.rt) return true;
    RECT rc; GetClientRect(g.hwnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, T().backdrop ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.f * g.scale, 96.f * g.scale);
    D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(g.hwnd, D2D1::SizeU(rc.right, rc.bottom),
        D2D1_PRESENT_OPTIONS_IMMEDIATELY);   // see AppWindow::EnsureTarget (tray_window.cpp)
    if (FAILED(g.d2d->CreateHwndRenderTarget(props, hp, &g.rt))) return false;
    g.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    g.icon = MakeIconBitmap(g.rt.Get(), g.wic.Get(), g.inst, int(std::lround(kMark * g.scale)));
    return true;
}

void Badge(ui::Painter& p, const D2D1_RECT_F& ic, const D2D1_COLOR_F& fill, wchar_t glyph, float size) {
    D2D1_POINT_2F c = D2D1::Point2F(ic.right - 6, ic.bottom - 6);
    p.FillRound(R(c.x - 13, c.y - 13, c.x + 13, c.y + 13), 13, T().bg);
    p.FillRound(R(c.x - 10, c.y - 10, c.x + 10, c.y + 10), 10, fill);
    D2D1_COLOR_F ink = T().textOnAccent;
    if (glyph == L'!') p.Text(L"!", R(c.x - 10, c.y - 10, c.x + 10, c.y + 10), size, ink, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    else p.Glyph(glyph, R(c.x - 10, c.y - 10, c.x + 10, c.y + 10), size, ink);
}

// ---------------------------------------------------------------- the opening
// The squares separate at centre, then the mark settles into the header as the page fades in.
// A skip must never also fire a hidden Install, Repair or Uninstall action.
double OpenMs() { return g.openAt >= 0 ? g.openAt : g.openT0 > 0 ? NowMs() - g.openT0 : kOpenMs; }
void EndOpening() { if (g.openT0 >= 0) { g.openT0 = -1; if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE); } }
float Part(double t, double a, double b) { return float(std::clamp((t - a) / (b - a), 0.0, 1.0)); }
float InOut(float k) { return k < .5f ? 4 * k * k * k : 1 - std::pow(-2 * k + 2, 3.f) / 2; }
void DrawOpening(ID2D1RenderTarget* rt, ui::Painter& p, const D2D1_RECT_F& home, double t) {
    const float in = ui::EaseOut(Part(t, 0, 850)), apart = InOut(Part(t, 480, 2250)), go = InOut(Part(t, 2150, 4010));
    const float big = 144 * (0.86f + 0.14f * in), s = big + (home.right - home.left - big) * go;
    const float cx = kW / 2, from = kH / 2, cy = from + ((home.top + home.bottom) / 2 - from) * go;
    const float l = cx - s / 2, o = cy - s / 2, m = s * 0.035f;
    const ui::LogoColors c = ui::LogoColorsNow();
    D2D1_GRADIENT_STOP st[2] = {{0, Rgb(c.top, in)}, {1, Rgb(c.bottom, in)}};
    ComPtr<ID2D1GradientStopCollection> stops;
    ComPtr<ID2D1LinearGradientBrush> br;
    if (FAILED(rt->CreateGradientStopCollection(st, 2, &stops)) ||
        FAILED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(l, o), D2D1::Point2F(l + s, o + s)), stops.Get(), &br))) return;
    rt->FillRoundedRectangle(D2D1::RoundedRect(R(l + m, o + m, l + s - m, o + s - m), s * .23f, s * .23f), br.Get());
    // ui::RenderLogo's geometry: the back square at .215, the front one at .375; together they start at .295.
    const float w = s * .41f, b = s * (.295f - .08f * apart), f = s * (.295f + .08f * apart), r = s * .105f;
    p.FillRound(R(l + b, o + b, l + b + w, o + b + w), r, Rgb(0xFFFFFF, .47f * in));
    p.FillRound(R(l + f + s * .012f, o + f + s * .02f, l + f + w + s * .012f, o + f + w + s * .02f), r, Rgb(0x140A3C, .157f * in * apart));
    p.FillRound(R(l + f, o + f, l + f + w, o + f + w), r, Rgb(0xFFFFFF, in));
    const float d = s * .07f * apart, dc = f + w / 2;
    if (d > .2f) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(l + dc, o + dc), d, d), br.Get());
}

// A monitor-sized composition window can turn opaque on some display paths.
// Setup owns only its client area. Reuse its render target and frame timer instead.
bool CanCelebrate() {
    return g.hwnd && GetForegroundWindow() == g.hwnd && IsWindowVisible(g.hwnd) && !IsIconic(g.hwnd);
}

void StartCelebration(bool foreground, bool motion) {
    g.celebration.clear();
    if (!foreground || !motion || g.page != Page::Done ||
        (g.action != Action::Install && g.action != Action::Update)) return;
    g.celebrationStart = NowMs();
    g.celebration = ConfettiMake(GetTickCount(), kW, kH - kFoot, 90);
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// Draws the whole window into rt (DIP coordinates). Returns true while something is still animating.
bool RenderMain(ID2D1RenderTarget* rt, ID2D1Bitmap* icon, float testBurst = -1.f) {
    const Skin& S = g.skin;
    const Theme& th = S.th;
    double now = NowMs();
    double dt = g.lastFrame > 0 ? now - g.lastFrame : 16;
    g.lastFrame = now;
    bool animating = false;
    rt->Clear(g.offscreen ? th.bg : th.page);
    if (!g.celebration.empty()) {
        const float elapsed = testBurst >= 0 ? testBurst : float((now - g.celebrationStart) / 1000.0);
        if (elapsed >= kConfettiDur || (testBurst < 0 && !CanCelebrate())) {
            g.celebration.clear();
        } else {
            // Keep the actions clear and paint all text above the pieces.
            rt->PushAxisAlignedClip(R(0, 0, kW, kH - kFoot), D2D1_ANTIALIAS_MODE_ALIASED);
            ConfettiDraw(rt, g.celebration, elapsed);
            rt->PopAxisAlignedClip();
            animating = true;
        }
    }
    ui::Painter p(rt, th, g.dw.Get());

    // ---- the mark, then everything else (which fades in while the mark goes to its place)
    const D2D1_RECT_F ic = R((kW - g.mark) / 2, g.top, (kW + g.mark) / 2, g.top + g.mark);
    const double open = OpenMs();
    if (open < kRevealMs) {
        DrawOpening(rt, p, ic, open);
        const float hint = ui::EaseOut(Part(open, 480, 950)) * (1 - Part(open, 2850, kRevealMs));
        p.Text(L"Click or press Space to skip", R(kPad, kH - 48, kW - kPad, kH - 24), ui::Tok::Caption,
               ui::WithAlpha(th.textDim, th.textDim.a * hint), 1);
        return true;
    }
    ComPtr<ID2D1Layer> layer;
    if (open < kOpenMs) {
        animating = true;
        if (SUCCEEDED(rt->CreateLayer(nullptr, &layer)))
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                                                ui::EaseOut(Part(open, kRevealMs, kOpenMs))), layer.Get());
    } else {
        if (g.openT0 > 0) g.openT0 = -1;
        if (icon) rt->DrawBitmap(icon, ic, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    if (g.page == Page::Done && g.doneOk) Badge(p, ic, S.ok, kIconCheck, 12.f);
    else if (g.page == Page::Error) Badge(p, ic, S.err, ui::Icon::Close, 9.f);
    else if (g.page == Page::Newer) Badge(p, ic, S.warn, L'!', 12.f);
    const Head hd = Header();
    const float hy = g.top + g.mark;
    p.Text(hd.title, R(kPad, hy + 6, kW - kPad, hy + 46), ui::Tok::Title, th.text, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (hd.to.empty()) p.Text(hd.status, R(kPad, hy + 46, kW - kPad, hy + 68), ui::Tok::Body, th.text, 1);
    else {   // 1.6.0 -> 1.7.0
        const float wf = hd.from.empty() ? 0 : p.MeasureText(hd.from, ui::Tok::Body) + 2, arrow = wf > 0 ? 28.f : 0.f;
        const float wt = p.MeasureText(hd.to, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 2;
        float x = (kW - wf - arrow - wt) / 2;
        if (wf > 0) {
            p.Text(hd.from, R(x, hy + 46, x + wf, hy + 68), ui::Tok::Body, th.textDim);
            p.Glyph(0xE72A, R(x + wf, hy + 46, x + wf + arrow, hy + 68), 12.f, th.textDim);
        }
        p.Text(hd.to, R(x + wf + arrow, hy + 46, x + wf + arrow + wt, hy + 68), ui::Tok::Body, th.accent, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }
    if (!hd.desc.empty()) p.Text(hd.desc, R(kPad, hy + 68, kW - kPad, hy + 90), ui::Tok::Body, th.textDim, 1);

    // ---- cards
    if (!g.rows.empty()) {
        for (auto& c : g.cards) DrawCard(p, S, c);
        for (size_t i = 0; i < g.rows.size(); ++i) {
            const RowSpec& r = g.rows[i];
            if (!r.first) DrawHair(p, R(kCardL + 1, r.top, kCardR - 1, r.top + 1), th.border);
            p.Glyph(r.glyph, R(kCardL + kRowPad, r.top, kCardL + kRowPad + 24, r.top + kRow), ui::Tok::IconLg, th.text);
            float l = kCardL + kTextL, rr = kCardR - kRowPad - r.reserve;
            std::wstring v = r.isDir ? FitPath(p, r.value.empty() ? g.dir : r.value, rr - l, ui::Tok::Caption, r.tone != 0) : r.value;
            p.Text(r.label, R(l, r.top + 9, rr, r.top + 29), ui::Tok::Body, th.text);
            p.Text(v, R(l, r.top + 29, rr, r.top + 47), ui::Tok::Caption, r.tone ? th.accent : th.textDim, 0, r.tone ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
        }
    }
    if (!g.note.empty()) p.Text(g.note, g.noteRect, 12.f, g.noteWarn ? S.err : th.textDim, 1, DWRITE_FONT_WEIGHT_NORMAL, true);

    // ---- progress: real fraction from the worker, plus a time-based estimate inside one long file
    if (g.page == Page::Progress) {
        const bool smooth = ui::AnimationsEnabled();
        float want = g.progTarget;
        if (smooth && g.hint.estMs > 0 && g.progTarget < g.hint.to) {
            float k = float(std::min(0.95, (now - g.hintT0) / g.hint.estMs));
            if (k < .95f) animating = true;
            want = std::max(want, g.hint.from + (g.hint.to - g.hint.from) * k);
        }
        want = std::max(want, g.progShown);
        g.progShown += (want - g.progShown) * (smooth ? float(std::min(1.0, dt / 140.0)) : 1.f);
        if (std::fabs(want - g.progShown) > 0.001f) animating = true;
        const D2D1_RECT_F& c = g.progCard;
        DrawCard(p, S, c);
        p.Text(g.status, R(c.left + 16, c.top + 14, c.right - 80, c.top + 38), 14.f, th.text);
        wchar_t pct[16]; swprintf_s(pct, L"%d%%", int(g.progShown * 100 + 0.5f));
        p.Text(pct, R(c.right - 80, c.top + 14, c.right - 16, c.top + 38), 14.f, th.textDim, 2);
        DrawProgress(p, S, R(c.left + 16, c.top + 48, c.right - 16, c.top + 64), g.progShown);
    }

    // ---- error
    if (g.page == Page::Error) {
        DrawCard(p, S, g.errCard);
        float ecy = (g.errCard.top + g.errCard.bottom) / 2;   // leading icons are centred on their card (DESIGN.md "Icons")
        p.Glyph(kIconError, R(kCardL + kRowPad, ecy - 12, kCardL + kRowPad + 24, ecy + 12), ui::Tok::IconLg, S.err);
        p.Text(g.error, R(kCardL + kTextL, g.errCard.top + 16, kCardR - kRowPad, g.errCard.bottom - 8), 14.f, th.text, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
    }

    if (!g.primaryId.empty() || CanStop()) {
        p.FillRound(R(0, kH - kFoot, kW, kH), 0, th.layer);
        p.Divider(0, kW, kH - kFoot);
    }
    // ---- controls
    for (size_t i = 0; i < g.ctls.size(); ++i) {
        Ctl& c = g.ctls[i];
        bool foc = g.showFocus && int(i) == g.focus;
        float h = c.hv.Value();
        animating |= c.hv.Running();
        switch (c.kind) {
        case Kind::Primary: case Kind::Button: case Kind::Link: {   // the design system's own button and link
            ui::Button b;
            b.rect = c.rect; b.hover = c.hover; b.pressed = c.pressed; b.focused = foc; b.hoverAnim.Jump(h);
            b.enabled = !g.folderCheck.valid() || c.id == L"cancel" || c.kind == Kind::Link;
            if (c.kind == Kind::Link) p.Link(b, c.text, 14.f);
            else p.TextButton(b, c.text, c.kind != Kind::Primary ? ui::BtnKind::Secondary : g.page == Page::Confirm || g.page == Page::Fresh ? ui::BtnKind::Danger : ui::BtnKind::Primary);
            break;
        }
        case Kind::Check: {
            ui::Checkbox cb;
            cb.rect = c.rect; cb.checked = c.opt->on; cb.hover = c.hover; cb.pressed = c.pressed; cb.focused = foc;
            p.Checkbox(cb);
            break;
        }
        case Kind::Remove: {   // quiet until it is pointed at
            ui::Button b;
            b.rect = c.rect; b.hover = c.hover; b.pressed = c.pressed; b.focused = foc; b.hoverAnim.Jump(h);
            b.enabled = !g.folderCheck.valid();
            p.TextButton(b, c.text, ui::BtnKind::Secondary);
            break;
        }
        case Kind::Toggle: {
            animating |= c.opt->knob.Running();
            p.Text(c.opt->on ? L"On" : L"Off", R(c.rect.left - 44, c.rect.top - 6, c.rect.left - 12, c.rect.bottom + 6), ui::Tok::Body, th.text, 2);
            ui::Toggle tg;
            tg.rect = c.rect; tg.on = c.opt->on; tg.hover = c.hover; tg.pressed = c.pressed; tg.focused = foc; tg.knob = c.opt->knob;
            p.Toggle(tg);
            break;
        }
        }
    }

    // ---- the last line
    std::wstring foot = L"Version " GLIMPSE_VERSION_WSTR;
    if (g.payload.ok && g.page != Page::Done) foot += L" \u00b7 " + SizeText(g.payload.diskBytes);
    if (g.paths.sandbox) foot += L" \u00b7 sandbox";
    p.Text(foot, R(kPad, kMeta, NewsLink() ? kCardR - 156 : kCardR, kMeta + kBtnH), ui::Tok::Caption, th.textDim, NewsLink() ? 0 : 1);
    if (layer) rt->PopLayer();
    if (open < kOpenMs) DrawOpening(rt, p, ic, open);   // on top: it is home by the time the text can be read
    return animating;
}

bool Render() {
    if (!EnsureTarget()) return false;
    if (g.openT0 == 0) g.openT0 = ui::AnimationsEnabled() ? NowMs() : -1;   // starts with the first picture
    g.rt->BeginDraw();
    bool animating = RenderMain(g.rt.Get(), g.icon.Get());
    HRESULT hr = g.rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { g.rt.Reset(); g.icon.Reset(); animating = true; }
    return animating;
}

// ---------------------------------------------------------------- PNG capture (tests)
bool SnapPng(const std::wstring& file) {
    RECT r; GetWindowRect(g.hwnd, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    // PrintWindow draws the whole window rect, which includes DWM's invisible resize margins; crop to
    // the visible frame afterwards.
    RECT vis = r;
    DwmGetWindowAttribute(g.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &vis, sizeof vis);
    int cx = std::max(0, int(vis.left - r.left)), cy = std::max(0, int(vis.top - r.top));
    int cw = std::min(w - cx, int(vis.right - vis.left)), ch = std::min(h - cy, int(vis.bottom - vis.top));
    if (cw <= 0 || ch <= 0) { cx = cy = 0; cw = w; ch = h; }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, dib);
    BOOL ok = PrintWindow(g.hwnd, mem, 2 /*PW_RENDERFULLCONTENT*/);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!ok) { DeleteObject(dib); return false; }
    ComPtr<IWICBitmap> bmp;
    BYTE* origin = (BYTE*)bits + (size_t(cy) * w + cx) * 4;
    HRESULT hr = g.wic->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppBGR, w * 4, UINT(size_t(w) * 4 * (ch - 1) + size_t(cw) * 4), origin, &bmp);
    DeleteObject(dib);
    return SUCCEEDED(hr) && WritePng(g.wic.Get(), bmp.Get(), file);
}

void Snap(const wchar_t* what) {
    if (g.pngPrefix.empty()) return;
    // Paint synchronously first so the capture shows the current state (on the page colour: PrintWindow has no backdrop).
    g.offscreen = true;
    Render();
    g.offscreen = false;
    InvalidateRect(g.hwnd, nullptr, FALSE);
    wchar_t n[16]; swprintf_s(n, L"-%02d-", ++g.snapN);
    std::wstring file = g.pngPrefix + n + what + L".png";
    bool ok = SnapPng(file);
    LogLine(std::wstring(L"snap ") + (ok ? L"" : L"FAILED ") + file);
}

// ---------------------------------------------------------------- actions
// A pending move is only a proposal. Never uninstall from the proposed
// destination, even if it contains a different copy by the time we get here.
std::wstring WorkFolder(Action a) {
    return a == Action::Uninstall && g.inst_.Present() ? g.inst_.location : g.dir;
}

void StartWork(Action a) {
    g.dir = WorkFolder(a);
    bool fromMigrate = a == Action::Install && g.old.Present();
    g.action = a;
    g.busy = true;
    g.progTarget = g.progShown = 0;
    g.hint = {};
    g.status = L"Preparing…";
    g.snappedProgress = false;
    g.cancel = a == Action::Uninstall ? nullptr : std::make_shared<std::atomic<int>>(0);
    g.fresh = a != Action::Uninstall && g.inst_.Present() && !g.tSettings.on;
    SetPage(Page::Progress);
    InstallOptions o;
    o.from = g.inst_.Present() ? g.inst_.location : L"";
    o.fresh = g.fresh;
    o.cancel = g.cancel;
    o.action = a;
    o.dir = g.dir;
    o.autostart = g.tAutostart.on;
    o.startMenu = a == Action::Update ? false : (a == Action::Repair ? true : g.tStartMenu.on);
    if (fromMigrate) {
        // Glimpse -> Pluto: keep what the user had with Glimpse.
        o.autostart = g.old.Autostart();
        o.startMenu = g.old.startMenu || !g.old.exePresent;
    }
    bool keep = g.tKeep.on;
    g.keptSettings = keep;
    HWND hwnd = g.hwnd;
    Paths paths = g.paths;
    if (g.worker.joinable()) g.worker.join();
    g.worker = std::thread([=] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto progress = [hwnd](float f, const std::wstring& s) {
            PostMessageW(hwnd, WM_APP_PROGRESS, WPARAM(f * 10000), (LPARAM) new std::wstring(s));
        };
        auto hint = [hwnd](const ProgressHint& h) { PostMessageW(hwnd, WM_APP_HINT, 0, (LPARAM) new ProgressHint(h)); };
        auto* res = new WorkResult{false, L"", 0, false};
        if (a == Action::Uninstall) {
            UninstallResult u = Uninstall(paths, o.dir, keep, progress, LogLine);
            res->ok = u.ok; res->error = u.error;
        } else {
            InstallResult r = RunInstall(paths, o, progress, hint, LogLine);
            res->ok = r.ok; res->error = r.error; res->wasRunning = r.wasRunning; res->migrated = r.migrated;
            res->securityBlock = r.securityBlock;
            res->restart = r.restart; res->cancelled = r.cancelled; res->moved = r.moved; res->leftovers = r.leftovers;
        }
        LogLine(res->ok ? L"result: ok" : res->cancelled ? L"result: cancelled" : L"result: FAILED " + res->error);
        CoUninitialize();
        PostMessageW(hwnd, WM_APP_DONE, 0, (LPARAM)res);
    });
}

// Checking a slow or offline volume must not stall painting or the close button.
// A proposal never replaces the last accepted directory until validation succeeds.
void ChooseDir(const std::wstring& raw) {
    if (g.folderCheck.valid()) return;
    const auto now = g.inst_.Present() ? g.inst_.location : std::wstring{};
    try {
        g.folderCheck = std::async(std::launch::async, [raw, now, paths = g.paths, bytes = g.payload.totalBytes] {
            std::wstring d = !now.empty() && SamePath(raw, now) ? now : InstallDestination(raw, true);
            const auto co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const wchar_t* problem = DestinationProblem(paths, now, d, bytes);
            if (SUCCEEDED(co)) CoUninitialize();
            return std::make_pair(std::move(d), std::wstring(problem ? problem : L""));
        });
        g.dirProblem = L"Checking the selected folder…";
        SetTimer(g.hwnd, TIMER_FOLDER, 40, nullptr);
    } catch (...) {
        g.dirProblem = L"Setup couldn't check this folder. Please try again.";
    }
    SetPage(g.page);
}

void FinishFolderCheck() {
    if (!g.folderCheck.valid() || g.folderCheck.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    KillTimer(g.hwnd, TIMER_FOLDER);
    try {
        auto [d, error] = g.folderCheck.get();
        g.dirProblem = std::move(error);
        LogLine(L"install folder: " + d + (g.dirProblem.empty() ? L"" : L" refused: " + g.dirProblem));
        if (g.dirProblem.empty()) g.dir = std::move(d);
    } catch (...) {
        g.dirProblem = L"Setup couldn't check this folder. Please try again.";
    }
    SetPage(g.page);
}

void PickFolder() {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"Choose where to install Pluto");
    ComPtr<IShellItem> start;
    std::wstring parent = ParentDir(g.dir);
    if (DirExists(parent) && SUCCEEDED(SHCreateItemFromParsingName(parent.c_str(), nullptr, IID_PPV_ARGS(&start)))) dlg->SetFolder(start.Get());
    if (dlg->Show(g.hwnd) != S_OK) return;
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return;
    std::wstring d = path;
    CoTaskMemFree(path);
    ChooseDir(d);
}

// Updating, repairing or moving an installed Pluto. Resetting its settings is asked separately.
void StartOnInstalled(Action a) {
    if (g.tSettings.on) { StartWork(a); return; }
    g.pending = a;
    g.before = g.page;
    SetPage(Page::Fresh);
}


// The page for what is on this PC.
Page StartPage() {
    if (!g.inst_.Present()) return g.old.Present() ? Page::Migrate : Page::Install;
    const int cmp = CompareVersions(g.inst_.Version(), GLIMPSE_VERSION_WSTR);
    return cmp < 0 ? Page::Update : cmp == 0 ? Page::Maintain : Page::Newer;
}
// After a failure: the same again, unless something changed meanwhile - then the page that fits it.
void TryAgain() {
    const std::wstring was = g.inst_.Present() ? g.inst_.location : L"";
    {
        SetupFileLock lock;
        if (lock) RecoverMove(g.paths, LogLine);
    }
    g.inst_ = ReadInstalled(g.paths);
    g.old = FindGlimpse(g.paths);
    const std::wstring now = g.inst_.Present() ? g.inst_.location : L"";
    const bool fits = g.action == Action::Install ? now.empty() : !now.empty() && SamePath(was, now);
    if (fits) { StartWork(g.action); return; }
    if (!now.empty()) g.dir = now;
    SetPage(StartPage());
}

// The changelog's badges: what is on this PC now, and what this setup is about to put there.
void NewsVersions(std::wstring& installed, std::wstring& target) {
    installed.clear();
    target.clear();
    if (g.page == Page::Done && g.doneOk) {
        if (g.action != Action::Uninstall) installed = GLIMPSE_VERSION_WSTR;
        return;
    }
    if (g.inst_.Present()) installed = g.inst_.Version();
    else if (g.old.Present()) installed = g.old.version;
    const bool removing = g.page == Page::Confirm || (g.page == Page::Progress && g.action == Action::Uninstall);
    if (!removing && CompareVersions(installed, GLIMPSE_VERSION_WSTR) < 0) target = GLIMPSE_VERSION_WSTR;
}

ChangelogEnv ChangelogEnvNow() {
    ChangelogEnv e;
    e.inst = g.inst;
    e.d2d = g.d2d.Get();
    e.dw = g.dw.Get();
    e.wic = g.wic.Get();
    e.skin = g.skin;
    NewsVersions(e.installed, e.target);
    return e;
}

void FlipOpt(Opt& o) { o.on = !o.on; o.knob.Set(o.on ? 1.f : 0.f); }

// Done page, Launch Pluto or Close: starts the installed Pluto with what the check boxes ask for, then closes the setup.
// --welcome-tour / --no-welcome-tour tell Pluto whether to show its welcome tour (it would show it by itself on the
// first start). With the tour and the guide, the guide is sent to the running instance once it is up.
// PLUTO_WELCOME=1 (inherited by the new process) tells that resident to show its one-time "runs in the background"
// notice a few seconds later, i.e. after this window is gone.
void LaunchChosenAndClose() {
    bool opts = g.action == Action::Install || g.action == Action::Update || g.fresh;
    bool s = opts && g.tTour.on, gd = opts && g.tGuide.on;
    ShowWindow(g.hwnd, SW_HIDE);
    if (!g.paths.sandbox && opts) SetEnvironmentVariableW(L"PLUTO_WELCOME", L"1");
    std::wstring args = !opts ? L"--background" : s ? L"--welcome-tour" : gd ? L"--no-welcome-tour --guide" : L"--no-welcome-tour";
    LaunchPluto(g.paths, g.dir, args, LogLine);
    if (s && gd) {
        if (!g.paths.sandbox)
            for (int i = 0; i < 120; ++i) {   // wait (<= 6 s) until the resident owns its single-instance mutex
                if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\PlutoResident")) { CloseHandle(m); break; }
                Sleep(50);
            }
        LaunchPluto(g.paths, g.dir, L"--guide", LogLine);
    }
    DestroyWindow(g.hwnd);
}

void OnCommand(const std::wstring& id) {
    if (g.folderCheck.valid() && id != L"close" && id != L"cancel" && id != L"changelog") return;
    // The progress page exposes one read-only command while the worker owns the install.
    if (g.busy && id == L"stop") {
        int running = 0;
        if (g.cancel && g.cancel->compare_exchange_strong(running, 1)) { LogLine(L"ui: stop"); g.status = L"Cancelling…"; Layout(); InvalidateRect(g.hwnd, nullptr, FALSE); }
        return;
    }
    if (g.busy && (id != L"changelog" || !NewsLink())) return;
    LogLine(L"ui: " + id + L" on " + PageName(g.page));
    if (id == L"install") StartWork(Action::Install);
    else if (id == L"update" && g.page == Page::Migrate) StartWork(Action::Install);
    else if (id == L"update") StartOnInstalled(Action::Update);
    else if (id == L"repair") StartOnInstalled(Action::Repair);
    else if (id == L"reset" && g.page == Page::Fresh) StartWork(g.pending);
    else if (id == L"retry" && g.page == Page::Error && g.canRetry) TryAgain();
    else if (id == L"uninstall") {
        if (g.page == Page::Confirm) StartWork(Action::Uninstall);
        else { g.before = g.page; SetPage(Page::Confirm); }
    } else if (id == L"cancel") {
        if (g.page == Page::Fresh || (g.page == Page::Confirm && !g.startedForUninstall)) SetPage(g.before);
        else { g.exitCode = 2; DestroyWindow(g.hwnd); }
    } else if (id == L"close" && g.page == Page::Done && g.doneOk && g.action != Action::Uninstall) LaunchChosenAndClose();
    else if (id == L"close") {
        if (g.page != Page::Done && g.page != Page::Error) g.exitCode = g.page == Page::Newer ? 3 : 2;
        DestroyWindow(g.hwnd);
    } else if (id == L"launch") {
        if (g.page == Page::Done && g.doneOk && g.action != Action::Uninstall) { LaunchChosenAndClose(); return; }
        DestroyWindow(g.hwnd);
    } else if (id == L"change") PickFolder();
    else if (id == L"changelog") ShowChangelogWindow(ChangelogEnvNow(), g.hwnd);
    else if (id == L"autostart") FlipOpt(g.tAutostart);
    else if (id == L"startmenu") FlipOpt(g.tStartMenu);
    else if (id == L"keep") FlipOpt(g.tKeep);
    else if (id == L"settings") { FlipOpt(g.tSettings); const int f = g.focus; const bool s = g.showFocus; Layout(); g.focus = f; g.showFocus = s; }
    else if (id == L"tour") FlipOpt(g.tTour);
    else if (id == L"guide") FlipOpt(g.tGuide);
    else if (id.rfind(L"dir=", 0) == 0) {   // test hook: same result as picking that folder with Change...
        ChooseDir(id.substr(4));
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

void OnWorkDone(WorkResult* r) {
    if (g.worker.joinable()) g.worker.join();
    g.busy = false;
    g.doneOk = r->ok;
    g.migrated = r->migrated;
    g.moved = r->moved;
    g.leftovers = r->leftovers;
    g.cameFrom = g.inst_.location;
    // It was closed for this and nothing came of it: Pluto goes on where it was.
    if (!r->ok && !r->securityBlock && !r->restart.empty()) LaunchPluto(g.paths, r->restart, L"--no-welcome-tour", LogLine);
    if (r->cancelled) {
        delete r;
        SetPage(StartPage());
        return;
    }
    g.progTarget = g.progShown = 1;
    if (r->ok) {
        g.exitCode = 0;
        // Done page: "Start the welcome tour" starts checked for a new install only - someone updating (or moving over from
        // Glimpse) already knows Pluto. "Open the guide" starts unchecked.
        g.tTour.on = (g.action == Action::Install && !g.migrated) || g.fresh;
        g.tGuide.on = false;
        SetPage(Page::Done);
        std::wstring installed, target;
        NewsVersions(installed, target);
        SetChangelogVersions(installed, target);   // the changelog may be open since the progress page
        StartCelebration(CanCelebrate(), ui::AnimationsEnabled() && ConfettiAllowed());
    } else {
        g.exitCode = 1;
        g.error = r->error.empty() ? L"Something went wrong." : r->error;
        g.canRetry = !r->securityBlock;
        SetPage(Page::Error);
    }
    delete r;
}

// ---------------------------------------------------------------- test driver
void AutoTick() {
    double now = NowMs();
    if (g.busy) {
        if (!g.snappedProgress && now - g.pageShownAt > 250) { Snap(L"progress"); g.snappedProgress = true; }
        return;
    }
    if (now - g.pageShownAt < 600) return;   // let fades settle
    if (!g.snapped) { Snap(PageName(g.page)); g.snapped = true; return; }
    if (g.autoIdx >= g.autoActions.size()) { LogLine(L"autoclick: done"); DestroyWindow(g.hwnd); return; }
    std::wstring a = g.autoActions[g.autoIdx++];
    g.pageShownAt = now;
    g.snapped = false;
    LogLine(L"autoclick: " + a);
    bool avail = a.rfind(L"dir=", 0) == 0;
    for (const Ctl& c : g.ctls) if (c.id == a && a != L"change") avail = true;
    if (avail) OnCommand(a);
    else LogLine(L"autoclick: '" + a + L"' is not available on page " + PageName(g.page));
}

// ---------------------------------------------------------------- window
D2D1_POINT_2F DipPoint(LPARAM l) { return D2D1::Point2F(GET_X_LPARAM(l) / g.scale, GET_Y_LPARAM(l) / g.scale); }

void Mouse(UINT m, D2D1_POINT_2F pt) {
    for (size_t i = 0; i < g.ctls.size(); ++i) {
        Ctl& c = g.ctls[i];
        bool in = ui::InRect(c.hit.right > c.hit.left ? c.hit : c.rect, pt);
        switch (m) {
        case WM_MOUSEMOVE: case WM_MOUSELEAVE:
            if (in != c.hover) { c.hover = in; c.hv.Set(in ? 1.f : 0.f); }
            if (m == WM_MOUSELEAVE) c.pressed = false;
            break;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
            if (in) { c.pressed = true; g.focus = int(i); g.showFocus = false; }
            break;
        case WM_LBUTTONUP: {
            bool click = c.pressed && in;
            c.pressed = false;
            if (click) { std::wstring id = c.id; OnCommand(id); InvalidateRect(g.hwnd, nullptr, FALSE); return; }   // OnCommand may rebuild ctls
            break;
        }
        }
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

void MoveFocus(int dir) {
    int n = int(g.ctls.size());
    if (!n) return;
    g.focus = g.focus < 0 ? (dir > 0 ? 0 : n - 1) : (g.focus + dir + n) % n;
    g.showFocus = true;
}

// Small screens: when the window would not fit the work area (e.g. 150% on a 1366 x 768 laptop) the content is scaled down a little
// instead of being cut off. All in pixels; frameW / frameH = title bar and borders.
float FitScale(float dscale, float workW, float workH, float frameW, float frameH) {
    return dscale * std::clamp(std::min({1.f, (workH - frameH) / (kH * dscale), (workW - frameW) / (kW * dscale)}), 0.55f, 1.f);
}

void SizeWindow(HWND h, UINT dpi, const RECT* suggested) {
    float dscale = dpi / 96.f;
    if (suggested) {
        SetWindowPos(h, nullptr, suggested->left, suggested->top, suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    LONG style = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    RECT rc{0, 0, LONG(std::lround(kW * dscale)), LONG(std::lround(kH * dscale))};
    AdjustWindowRectExForDpi(&rc, style, FALSE, ex, dpi);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    float frameH = float(rc.bottom - rc.top) - kH * dscale, frameW = float(rc.right - rc.left) - kW * dscale;
    g.scale = FitScale(dscale, float(mi.rcWork.right - mi.rcWork.left), float(mi.rcWork.bottom - mi.rcWork.top), frameW, frameH);
    rc = {0, 0, LONG(std::lround(kW * g.scale)), LONG(std::lround(kH * g.scale))};
    AdjustWindowRectExForDpi(&rc, style, FALSE, ex, dpi);
    SetWindowPos(h, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
    g.rt.Reset();
    g.icon.Reset();
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        // Animations are driven by the frame timer, not by invalidating from WM_PAINT: a WM_PAINT that is always
        // pending starves WM_TIMER (the test driver) and would spin the CPU. The timer only runs while something moves.
        bool anim = Render();
        ui::DescriptionChanged(h);
        if (anim && !g.animTimer) { ui::SetFrameTimer(h, TIMER_ANIM); g.animTimer = true; }   // once per display frame
        else if (!anim && g.animTimer) { ui::KillFrameTimer(h, TIMER_ANIM); g.animTimer = false; }
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && !g.celebration.empty()) {
            g.celebration.clear();
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) g.celebration.clear();
        if (g.rt) g.rt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
        return 0;
    case WM_DPICHANGED:
        SizeWindow(h, HIWORD(w), reinterpret_cast<RECT*>(l));
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETTINGCHANGE: case WM_DWMCOLORIZATIONCOLORCHANGED: case WM_SYSCOLORCHANGE: case WM_POWERBROADCAST:
        if (!g.celebration.empty() && (!ui::AnimationsEnabled() || !ConfettiAllowed())) {
            g.celebration.clear();
            InvalidateRect(h, nullptr, FALSE);
        }
        // Dark mode, accent colour, transparency effects, high contrast, energy saver: the look follows Windows live.
        if (ui::IsLookChange(m, w, l)) {
            LoadTheme();
            ApplyFrameTheme();
            if (g.rt) g.icon = MakeIconBitmap(g.rt.Get(), g.wic.Get(), g.inst, int(std::lround(kMark * g.scale)));   // accent logo
            SetChangelogSkin(g.skin);
            InvalidateRect(h, nullptr, FALSE);
        }
        return m == WM_POWERBROADCAST ? TRUE : 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            for (const Ctl& c : g.ctls)
                if (c.kind == Kind::Link && c.hover) { SetCursor(LoadCursor(nullptr, IDC_HAND)); return TRUE; }
        }
        break;
    case WM_MOUSEMOVE:
        if (g.openT0 >= 0) return 0;
        if (!g.tracking) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            g.tracking = true;
        }
        Mouse(m, DipPoint(l));
        return 0;
    case WM_MOUSELEAVE:
        g.tracking = false;
        Mouse(m, D2D1::Point2F(-1, -1));
        return 0;
    case WM_LBUTTONDBLCLK:  // the second half of a skip cannot click through; any other fast second click counts
        if (g.skipClick) { g.skipClick = false; return 0; }
        [[fallthrough]];
    case WM_LBUTTONDOWN:
        g.skipClick = g.openT0 >= 0;
        if (g.skipClick) { EndOpening(); return 0; }
        SetCapture(h);
        Mouse(m, DipPoint(l));
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == h) ReleaseCapture();
        Mouse(m, DipPoint(l));
        return 0;
    case WM_KEYDOWN:
        if (g.openT0 >= 0) {
            EndOpening();
            if (w == VK_RETURN || w == VK_SPACE) return 0;
        }
        if ((w == VK_RETURN || w == VK_SPACE) && (l & (1LL << 30))) return 0;
        if (w == VK_TAB) { MoveFocus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1); InvalidateRect(h, nullptr, FALSE); }
        else if (w == VK_RETURN || w == VK_SPACE) {
            if (g.showFocus && g.focus >= 0 && g.focus < int(g.ctls.size())) { std::wstring id = g.ctls[g.focus].id; OnCommand(id); }
            else if (w == VK_RETURN && (g.page == Page::Confirm || g.page == Page::Fresh)) OnCommand(L"cancel");
            else if (w == VK_RETURN && !g.primaryId.empty()) OnCommand(g.primaryId);
        } else if (w == VK_ESCAPE) {
            if (g.page == Page::Confirm || g.page == Page::Fresh) OnCommand(L"cancel");
            else OnCommand(L"close");
        }
        return 0;
    case WM_APP_PROGRESS: {
        std::unique_ptr<std::wstring> s(reinterpret_cast<std::wstring*>(l));
        g.progTarget = std::max(g.progTarget, float(w) / 10000.f);
        if (!s->empty() && !(g.cancel && g.cancel->load() == 1)) g.status = *s;
        if (g.page == Page::Progress && !CanStop())   // the point of no return: the Cancel button goes
            for (const Ctl& c : g.ctls) if (c.id == L"stop") { Layout(); break; }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_APP_HINT: {
        std::unique_ptr<ProgressHint> hp(reinterpret_cast<ProgressHint*>(l));
        g.hint = *hp;
        g.hintT0 = NowMs();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_APP_DONE:
        OnWorkDone(reinterpret_cast<WorkResult*>(l));
        return 0;
    case WM_TIMER:
        if (w == TIMER_AUTO && !g.folderCheck.valid()) AutoTick();
        else if (w == TIMER_FOLDER) FinishFolderCheck();
        else if (w == TIMER_ANIM) InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_CLOSE:
        if (g.busy) return 0;   // can't stop half-way: the worker keeps the old version safe until the swap
        if (g.page != Page::Done && g.page != Page::Error) g.exitCode = g.page == Page::Newer ? 3 : 2;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        ui::KillFrameTimer(h, TIMER_ANIM);
        KillTimer(h, TIMER_FOLDER);
        CloseChangelogWindow();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- startup
struct Cmd {
    bool silent = false, uninstall = false, removeSettings = false;
    std::wstring dir;
};
Cmd ParseCmd() {
    Cmd c;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = ToLower(argv[i]);
        if (a == L"/s" || a == L"/silent" || a == L"--silent" || a == L"/quiet") c.silent = true;
        else if (a == L"/uninstall" || a == L"--uninstall") c.uninstall = true;
        else if (a == L"/removesettings") c.removeSettings = true;
        else if (a.rfind(L"/d=", 0) == 0) c.dir = InstallDestination(std::wstring(argv[i]).substr(3),false);
    }
    LocalFree(argv);
    return c;
}

int RunSilent(const Cmd& c) {
    if (c.uninstall) {
        if (!g.inst_.Present()) { LogLine(L"silent uninstall: Pluto is not installed"); return 0; }
        UninstallResult u = Uninstall(g.paths, g.inst_.location, !c.removeSettings, nullptr, LogLine);
        LogLine(u.ok ? L"result: ok" : L"result: FAILED " + u.error);
        return u.ok ? 0 : 1;
    }
    InstallOptions o;
    if (g.inst_.Present()) {
        int cmp = CompareVersions(g.inst_.Version(), GLIMPSE_VERSION_WSTR);
        if (cmp > 0) { LogLine(L"silent: newer version " + g.inst_.Version() + L" installed, nothing to do"); return 3; }
        o.action = cmp < 0 ? Action::Update : Action::Repair;
        o.dir = g.inst_.location;
        o.startMenu = o.action == Action::Repair;
    } else {
        o.action = Action::Install;
        o.dir = !c.dir.empty() ? c.dir : g.inst_.location.empty() ? g.paths.defaultInstallDir : g.inst_.location;
        if (g.old.Present()) { o.autostart = g.old.Autostart(); o.startMenu = g.old.startMenu || !g.old.exePresent; }
    }
    InstallResult r = RunInstall(g.paths, o, nullptr, nullptr, LogLine);
    if (!r.ok && !r.securityBlock && !r.restart.empty()) LaunchPluto(g.paths, r.restart, L"--no-welcome-tour", LogLine);
    LogLine(r.ok ? L"result: ok" : L"result: FAILED " + r.error);
    // It was running before: bring it back - an update, so no welcome tour (it would show once after updating from 2.1).
    if (r.ok && r.wasRunning) LaunchPluto(g.paths, o.dir, L"--no-welcome-tour", LogLine);
    return r.ok ? 0 : 1;
}


// ---------------------------------------------------------------- --ui-test: renders one state off-screen to a PNG
// Inert in normal use: nothing is read from the registry or written (except the PNG and a .txt report), no window is created.
int RunUiTest(int argc, wchar_t** argv, int at) {
    if (at + 2 >= argc) return 1;
    std::wstring state = ToLower(argv[at + 1]), png = argv[at + 2];
    float scale = 1;
    bool dark = false;
    int tab = 0, percent = 42, W = 0, H = 0;
    float confetti = -1.f;
    std::wstring query, installed;
    for (int i = at + 3; i < argc; ++i) {
        std::wstring a = ToLower(argv[i]);
        if (a == L"--scale" && i + 1 < argc) scale = float(_wtof(argv[++i]));
        else if (a == L"--dark") dark = true;
        else if (a == L"--tab" && i + 1 < argc) tab = _wtoi(argv[++i]);
        else if (a == L"--percent" && i + 1 < argc) percent = _wtoi(argv[++i]);
        else if (a == L"--confetti" && i + 1 < argc) confetti = std::clamp(float(_wtof(argv[++i])), 0.f, 1.f);
        else if (a == L"--query" && i + 1 < argc) query = argv[++i];
        else if (a == L"--open" && i + 1 < argc) g.openAt = _wtof(argv[++i]);
        else if (a == L"--installed" && i + 1 < argc) installed = argv[++i];   // changelog: the version already on this PC
        else if (a == L"--size" && i + 1 < argc) { std::wstring s = argv[++i]; size_t x = s.find(L'x'); if (x != std::wstring::npos) { W = _wtoi(s.c_str()); H = _wtoi(s.c_str() + x + 1); } }
    }
    scale = std::clamp(scale, 0.5f, 4.f);
    D2D1_FACTORY_OPTIONS fo{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo, reinterpret_cast<void**>(g.d2d.GetAddressOf()));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g.dw.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g.wic));
    if (!g.d2d || !g.dw || !g.wic) return 1;
    g.skin = MakeSkin(g.dw.Get(), dark);
    g.scale = scale;
    g.offscreen = true;

    auto writeReport = [&](const std::wstring& t) {
        std::string u = WideToUtf8(t) + "\r\n";
        HANDLE f = CreateFileW((png + L".txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD n; WriteFile(f, u.data(), DWORD(u.size()), &n, nullptr); CloseHandle(f); }
    };
    if (state.rfind(L"changelog", 0) == 0) {
        if (!installed.empty()) { g.inst_.exePresent = g.inst_.keyPresent = true; g.inst_.exeVersion = installed; }
        ChangelogEnv env = ChangelogEnvNow();
        env.inst = GetModuleHandleW(nullptr);
        if (state == L"changelog-search" && query.empty()) query = L"3D";
        std::wstring rep;
        bool ok = RenderChangelogPng(env, W ? W : 900, H ? H : 700, scale, query, state == L"changelog-end" ? 1 : 0, png, rep);
        writeReport(rep);
        return ok ? 0 : 1;
    }

    g.inst = GetModuleHandleW(nullptr);
    g.paths = GetPaths();
    g.payload = InspectPayload();
    g.dir = query.empty() ? g.paths.defaultInstallDir : query;
    g.tAutostart.on = g.tStartMenu.on = g.tKeep.on = g.tSettings.on = true;
    for (Opt* o : {&g.tAutostart, &g.tStartMenu, &g.tKeep, &g.tSettings}) o->knob.Jump(1);
    auto fake = [&](const wchar_t* v) { g.inst_.exePresent = g.inst_.keyPresent = true; g.inst_.exeVersion = v; g.inst_.location = g.dir; };
    auto progress = [&](Action a, const wchar_t* st) {
        g.action = a; g.busy = true; g.status = st; g.cancel = std::make_shared<std::atomic<int>>(percent < 85 ? 0 : 2); g.progTarget = g.progShown = std::clamp(percent, 0, 100) / 100.f;
    };
    if (state == L"confetti") {   // a whole screen at one moment: --confetti 0..1 of the duration, --size in DIPs; --percent > 0 runs the live window
        if (!W) { W = 1536; H = 864; }
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        if (!MakeWicTarget(g.d2d.Get(), g.wic.Get(), int(W * scale), int(H * scale), 96.f * scale, bmp, rt)) return 1;
        rt->BeginDraw();
        rt->Clear(g.skin.th.canvas);
        ConfettiDraw(rt.Get(), ConfettiMake(7, float(W), float(H)), std::max(0.f, confetti) * kConfettiDur);
        rt->EndDraw();
        int frames = confetti < 0 ? ConfettiTest(1500) : 0;
        writeReport(L"frames=" + std::to_wstring(frames));
        return WritePng(g.wic.Get(), bmp.Get(), png) ? 0 : 1;
    }
    Page p = Page::Install;
    if (state == L"not-installed") p = Page::Install;
    else if (state == L"installed") { fake(GLIMPSE_VERSION_WSTR); p = Page::Maintain; }
    else if (state == L"upgrade") { fake(L"0.9.0"); p = Page::Update; }
    else if (state == L"migrate") { g.old.version = L"1.2.0"; p = Page::Migrate; }
    else if (state == L"newer") { fake(L"1.8.0"); p = Page::Newer; }
    else if (state == L"installing") { progress(Action::Install, L"Copying program files…"); p = Page::Progress; }
    else if (state == L"repairing") { fake(GLIMPSE_VERSION_WSTR); progress(Action::Repair, L"Replacing program files…"); p = Page::Progress; }
    else if (state == L"updating") { fake(L"0.9.0"); progress(Action::Update, L"Unpacking Pluto.exe…"); p = Page::Progress; }
    else if (state == L"uninstalling") { fake(GLIMPSE_VERSION_WSTR); progress(Action::Uninstall, L"Removing program files…"); p = Page::Progress; }
    else if (state == L"done" || state == L"done-update") {
        g.action = state == L"done" ? Action::Install : Action::Update; g.doneOk = true;
        g.tTour.on = g.action == Action::Install; g.tGuide.on = false;
        p = Page::Done;
    }
    else if (state == L"move" || state == L"upgrade-move" || state == L"moving" || state == L"done-move") {
        const bool up = state == L"upgrade-move";
        if (!query.empty()) g.dir = query + L" (old)";
        fake(up ? L"0.9.0" : GLIMPSE_VERSION_WSTR);
        g.dir = query.empty() ? L"D:\\Apps\\Pluto" : query;
        p = up ? Page::Update : Page::Maintain;
        if (state == L"moving") { progress(Action::Repair, L"Unpacking ffmpeg.exe…"); p = Page::Progress; }
        if (state == L"done-move") { g.action = Action::Repair; g.doneOk = g.moved = g.leftovers = true; g.cameFrom = g.inst_.location; p = Page::Done; }
    }
    else if (state == L"bad-folder") { fake(GLIMPSE_VERSION_WSTR); g.dirProblem = L"This folder already has files in it. Choose an empty folder or another location."; p = Page::Maintain; }
    else if (state == L"fresh-confirm") { fake(GLIMPSE_VERSION_WSTR); p = Page::Fresh; }
    else if (state == L"done-fresh") { fake(GLIMPSE_VERSION_WSTR); g.action = Action::Repair; g.doneOk = g.fresh = g.tTour.on = true; p = Page::Done; }
    else if (state == L"uninstall-confirm") { fake(GLIMPSE_VERSION_WSTR); p = Page::Confirm; }
    else if (state == L"uninstalled") { fake(GLIMPSE_VERSION_WSTR); g.action = Action::Uninstall; g.doneOk = true; g.keptSettings = true; p = Page::Done; }
    else if (state == L"error") {
        g.error = L"Pluto.exe is in use and could not be replaced. Close Pluto (its icon is near the clock) and try again.";
        g.canRetry = true;
        p = Page::Error;
    } else return 1;
    g.page = p;
    Layout();
    for (int i = 0; i < tab; ++i) MoveFocus(1);

    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!MakeWicTarget(g.d2d.Get(), g.wic.Get(), int(std::lround(kW * scale)), int(std::lround(kH * scale)), 96.f * scale, bmp, rt)) return 1;
    ComPtr<ID2D1Bitmap> icon = MakeIconBitmap(rt.Get(), g.wic.Get(), g.inst, int(std::lround(kMark * scale)));
    if (p == Page::Done && confetti >= 0) g.celebration = ConfettiMake(7, kW, kH - kFoot, 90);
    rt->BeginDraw();
    RenderMain(rt.Get(), icon.Get(), confetti * kConfettiDur);
    if (FAILED(rt->EndDraw())) return 1;
    bool ok = WritePng(g.wic.Get(), bmp.Get(), png);
    std::vector<ui::Node> nodes;
    std::vector<std::wstring> wrong;
    Describe(nodes);
    const auto lines = ui::NodeLines(nodes, {LONG(kW * g.scale), LONG(kH * g.scale)}, wrong);
    std::wstring said = L" said=" + std::to_wstring(lines.size()) + L" wrong=" + std::to_wstring(wrong.size());
    for (auto& line : wrong) said += L"\r\nwrong " + line;
    for (auto& line : lines) said += L"\r\n  " + line;
    writeReport(std::wstring(L"state=") + PageName(p) + L" ctls=" + std::to_wstring(g.ctls.size()) + L" fits=" + (g.bottom <= g.actions ? L"1" : L"0") +
                L" spare=" + std::to_wstring(int(g.actions - g.bottom)) + said);
    return ok ? 0 : 1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    g.inst = inst;
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; argv && i < argc; ++i)
            if (!_wcsicmp(argv[i], L"--ui-test")) { int rc = RunUiTest(argc, argv, i); LocalFree(argv); return rc; }
        if (argv) LocalFree(argv);
    }
    g.paths = GetPaths();
    OpenLog();
    Cmd cmd = ParseCmd();
    {   // a move that a crash or a power cut interrupted: finish or undo it before looking at what is installed
        SetupFileLock lock;
        if (lock) { RecoverMove(g.paths, LogLine); CleanLeftovers(g.paths); }
    }
    g.inst_ = ReadInstalled(g.paths);
    if (g.paths.sandbox && g.inst_.Present()) {   // page tests: any installed version without a matching exe
        std::wstring fake = EnvVar(L"PLUTO_SETUP_FAKE_VERSION");
        if (!fake.empty()) g.inst_.exeVersion = fake;
    }
    g.old = FindGlimpse(g.paths);
    g.payload = InspectPayload();
    LogLine(L"installed: " + std::wstring(g.inst_.Present() ? L"yes" : L"no") + L" version=" + g.inst_.Version() +
            L" key=" + (g.inst_.keyPresent ? L"yes" : L"no") + L" display=" + g.inst_.displayVersion + L" location=" + g.inst_.location);
    if (g.old.Present())
        LogLine(L"glimpse: version=" + g.old.version + L" dir=" + g.old.dir + L" exe=" + (g.old.exePresent ? L"yes" : L"no") +
                L" key=" + (g.old.keyPresent ? L"yes" : L"no") + L" ini=" + g.old.ini);
    if (!g.payload.ok) LogLine(L"payload: " + g.payload.error);

    if (cmd.silent) {
        int code = g.payload.ok || cmd.uninstall ? RunSilent(cmd) : 1;
        LogLine(L"exit " + std::to_wstring(code));
        return code;
    }

    // ---- window mode
    D2D1_FACTORY_OPTIONS fo{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo, reinterpret_cast<void**>(g.d2d.GetAddressOf()));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g.dw.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g.wic));
    if (!g.d2d || !g.dw || !g.wic) return 1;
    LoadTheme();

    g.tAutostart.on = true; g.tAutostart.knob.Jump(1);
    g.tStartMenu.on = true; g.tStartMenu.knob.Jump(1);
    g.tSettings.on = true; g.tSettings.knob.Jump(1);
    g.tKeep.on = !cmd.removeSettings; g.tKeep.knob.Jump(g.tKeep.on ? 1.f : 0.f);
    g.dir = g.inst_.location.empty() ? g.paths.defaultInstallDir : g.inst_.location;
    if (!cmd.dir.empty() && !g.inst_.Present()) g.dir = cmd.dir;

    Page first;
    if (!g.payload.ok && !cmd.uninstall) { first = Page::Error; g.error = g.payload.error; }
    else if (cmd.uninstall) {
        if (!g.inst_.Present()) { first = Page::Error; g.error = L"Pluto isn't installed for this user."; }
        else { first = Page::Confirm; g.startedForUninstall = true; }
    } else first = StartPage();

    std::wstring autoList = EnvVar(L"PLUTO_SETUP_AUTOCLICK");
    g.pngPrefix = EnvVar(L"PLUTO_SETUP_PNG");
    bool testDrive = !autoList.empty() || !g.pngPrefix.empty();
    for (size_t s = 0; s <= autoList.size();) {
        size_t e = autoList.find(L',', s);
        if (e == std::wstring::npos) e = autoList.size();
        std::wstring a = autoList.substr(s, e - s);
        while (!a.empty() && a.front() == L' ') a.erase(a.begin());
        while (!a.empty() && a.back() == L' ') a.pop_back();
        if (!a.empty()) g.autoActions.push_back(a);
        s = e + 1;
    }

    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"PlutoSetupWindow";
    RegisterClassExW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Pluto Setup", style, CW_USEDEFAULT, CW_USEDEFAULT, 600, 460, nullptr, nullptr, inst, nullptr);
    if (!g.hwnd) return 1;
    ui::DescribeWindow(g.hwnd, {L"Pluto Setup", ui::TreeKind::Window, Describe, [](int id, ui::NodeAct act, double, const std::wstring&) { ActOn(id, act); }});
    ApplyFrameTheme();
    SizeWindow(g.hwnd, GetDpiForWindow(g.hwnd), nullptr);
    // Centre on the work area of the monitor with the cursor.
    POINT cur; GetCursorPos(&cur);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT wr; GetWindowRect(g.hwnd, &wr);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    SetWindowPos(g.hwnd, nullptr, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2, 0, 0, SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
    SizeWindow(g.hwnd, GetDpiForWindow(g.hwnd), nullptr);
    SetPage(first);
    if (testDrive) EndOpening();   // automated page driver, no interactive intro
    ShowWindow(g.hwnd, testDrive ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
    UpdateWindow(g.hwnd);
    if (testDrive) SetTimer(g.hwnd, TIMER_AUTO, 100, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g.worker.joinable()) g.worker.join();
    LogLine(L"exit " + std::to_wstring(g.exitCode));
    return g.exitCode;
}
