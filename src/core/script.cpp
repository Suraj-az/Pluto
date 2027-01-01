// Pluto - scripted interaction for tests: --snap <file> <png> --script "step;step;...".
// Everything is delivered in-process (PostMessage / SendMessage to our own windows, including
// overlays and mpv's video window), so tests never move the user's real mouse or keyboard.
//
// Steps (coordinates are relative to the content area; "50%" = percent, "-40" = from the far edge,
// plain numbers = DIPs):
//   trim_reopen                   check hidden navigation ownership, trim and reopen the same file
//   device_reopen                 run the real cold trim, then reopen from a fresh graphics factory
//   display_dpi:<dpi>             simulate WM_DPICHANGED with the same bounds, leaving Windows alone
//   surface_state                 check the targets actually recreated by painting after a DPI change
//   waitfor:waveform               wait for completed analysis (bounded by --timeout)
//   wait:<ms>                     move:<x>,<y>        click:<x>,<y>      dblclick:<x>,<y>
//   rclick:<x>,<y>                drag:<x1>,<y1>,<x2>,<y2>               wheel:<x>,<y>,<delta>
//   hzdrag:<x1>,<y1>,<x2>,<y2>,<ms>   (left drag back and forth with 1000 mouse moves per second, like a gaming mouse;
//                                 runs while later steps wait: use wait:<ms + 300> after it)
//   rdrag: / mdrag: / sdrag:      (right button, middle button, left + Shift; same arguments as drag)
//   key:<vk>  ckey:<vk>  skey:<vk>  cskey:<vk> (Ctrl+Shift)  akey:<vk> (Alt)
//                                 (decimal, 0x hex, a name like key:f11, or a single character like key:K)
//   type:<text>                   (WM_CHAR for each character: text fields)
//   menusnap:<file.png>           (the NEXT menu is drawn into this PNG instead)
//   menu:<item text>              (applies to the NEXT menu: picks that item instead of showing it)
//   poke                          (simulate mouse activity: overlays fade in)
//   snap:<file.png>               expect:<substring of the title-bar status>
//   log:<text>                    view   (print the zoom, page, scroll or playback position)
//   action:<id>                   run a host action (keymap id, e.g. info.toggle, view.grid; "open_with_list" = Open dropdown)
//   when_ready:<action>           what an Explorer quick action asks the shown file for (PreviewHost::RunWhenReady: info, model.full_scene)
//   flyout:<item text>            pick an item of the open flyout
//   fkey:<key>                    press a key on the control with the keyboard focus; prints where the focus is then and if a list is open
//   info                          print the info panel's sections and rows (panel must be open: action:info.toggle);
//                                 advanced sections are printed too, marked "(advanced)" for tests only
#include "host.h"
#include "menu.h"
#include "ui/flyout.h"
#include "ui/overlay.h"
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <thread>

namespace glimpse {

namespace {
std::vector<std::wstring> Split(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    std::wstringstream ss(s);
    std::wstring item;
    while (std::getline(ss, item, sep)) out.push_back(item);
    return out;
}

UINT ParseVk(const std::wstring& s) {
    if (s.size() == 1 && iswalnum(s[0])) return (UINT)towupper(s[0]);
    if (s.rfind(L"0x", 0) == 0) return (UINT)wcstoul(s.c_str() + 2, nullptr, 16);
    static const std::pair<const wchar_t*, UINT> names[] = {
        {L"space", VK_SPACE}, {L"esc", VK_ESCAPE}, {L"enter", VK_RETURN}, {L"left", VK_LEFT}, {L"right", VK_RIGHT},
        {L"up", VK_UP}, {L"down", VK_DOWN}, {L"home", VK_HOME}, {L"end", VK_END}, {L"pgup", VK_PRIOR},
        {L"pgdn", VK_NEXT}, {L"plus", VK_OEM_PLUS}, {L"minus", VK_OEM_MINUS}, {L"comma", VK_OEM_COMMA},
        {L"period", VK_OEM_PERIOD}, {L"tab", VK_TAB}, {L"back", VK_BACK}, {L"del", VK_DELETE}, {L"f3", VK_F3},
        {L"apps", VK_APPS}, {L"f10", VK_F10}, {L"f11", VK_F11}, {L"backspace", VK_BACK}, {L"delete", VK_DELETE},
    };
    for (auto& n : names) if (_wcsicmp(s.c_str(), n.first) == 0) return n.second;
    if (s.size() > 1 && towupper(s[0]) == L'F' && _wtoi(s.c_str() + 1) > 0) return VK_F1 + (UINT)_wtoi(s.c_str() + 1) - 1;
    return (UINT)_wtoi(s.c_str());
}
} // namespace

POINT PreviewHost::ScriptPoint(const std::wstring& spec, bool& ok) {
    // spec "x,y" relative to the content area, returns SCREEN pixels.
    auto parts = Split(spec, L',');
    ok = parts.size() >= 2;
    RECT c = ContentScreenRect();
    auto axis = [&](const std::wstring& v, LONG lo, LONG hi) -> LONG {
        if (v.empty()) return lo;
        double n = _wtof(v.c_str());
        if (v.back() == L'%') return lo + LONG((hi - lo) * n / 100.0);
        if (v[0] == L'-') return hi + LONG(n * scale_);
        return lo + LONG(n * scale_);
    };
    if (!ok) return POINT{c.left, c.top};
    return POINT{axis(parts[0], c.left, c.right), axis(parts[1], c.top, c.bottom)};
}

HWND PreviewHost::ScriptHitTest(POINT screen, POINT& client) {
    // Overlays first (they float above the content).
    for (auto& w : overlays_) {
        if (auto o = w.lock(); o && o->Visible()) {
            RECT r; GetWindowRect(o->Hwnd(), &r);
            if (PtInRect(&r, screen)) { client = {screen.x - r.left, screen.y - r.top}; return o->Hwnd(); }
        }
    }
    // Deepest visible child of the preview window under the point.
    HWND cur = hwnd_;
    for (;;) {
        POINT cp = screen;
        ScreenToClient(cur, &cp);
        HWND child = ChildWindowFromPointEx(cur, cp, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!child || child == cur) break;
        cur = child;
    }
    // Respect windows that make themselves mouse-transparent (e.g. mpv's window subclassed by media).
    while (cur != hwnd_) {
        LRESULT ht = SendMessageW(cur, WM_NCHITTEST, 0, MAKELPARAM(screen.x, screen.y));
        if (ht != HTTRANSPARENT) break;
        cur = GetParent(cur);
    }
    client = screen;
    ScreenToClient(cur, &client);
    return cur;
}

int PreviewHost::ScriptStep(const std::wstring& stepIn) {
    auto say = [&](const std::wstring& s) { if (scriptOut) scriptOut(s); Log(L"script: %s", s.c_str()); };
    std::wstring step = stepIn;
    while (!step.empty() && iswspace(step.front())) step.erase(step.begin());
    while (!step.empty() && iswspace(step.back())) step.pop_back();
    if (step.empty()) return 0;
    size_t colon = step.find(L':');
    std::wstring op = ToLower(colon == std::wstring::npos ? step : step.substr(0, colon));
    std::wstring arg = colon == std::wstring::npos ? L"" : step.substr(colon + 1);

    auto mouse = [&](POINT sp, UINT down, UINT up, WPARAM mk, bool dbl) {
        POINT cp;
        HWND t = ScriptHitTest(sp, cp);
        LPARAM lp = MAKELPARAM(cp.x, cp.y);
        // A scripted pointer is not the real one: leave tracking would end the hover at once (the real cursor is elsewhere).
        if (t == canvas_) canvasTracking_ = true;
        PokeOverlays();
        SendMessageW(t, WM_MOUSEMOVE, 0, lp);
        if (down) {
            SendMessageW(t, down, mk, lp);
            SendMessageW(t, up, 0, lp);
            if (dbl) {
                SendMessageW(t, down == WM_LBUTTONDOWN ? WM_LBUTTONDBLCLK : down, mk, lp);
                SendMessageW(t, up, 0, lp);
            }
        }
        wchar_t cls[64] = {};
        GetClassNameW(t, cls, 64);
        return std::wstring(cls);
    };

    if (testMode_ && op == L"trim_reopen") {
        const auto path = CurrentPath();
        const auto inUse = selectionInUse;
        if (path.empty() || !seq_ || !seq_->files || seq_->files->size() < 3 || inUse) {
            say(L"trim_reopen: FAIL expected a local sequence");
            return 0;
        }
        items_ = *seq_->files;
        index_ = seq_->index;
        Hide();
        selectionInUse = [] { return true; };
        IdleTrim();
        const bool kept = items_.size() >= 3 && seq_ && CurrentPath() == path;
        selectionInUse = inUse;
        IdleTrim();
        const bool released = items_.size() == 1 && !seq_ && CurrentPath() == path;
        say(kept && released ? L"trim_reopen: retained then released" : L"trim_reopen: FAIL");
        Show({path}, 0, explorer_, false);
        return 700;
    }
    if (testMode_ && op == L"device_reopen") {
        const auto path = CurrentPath();
        if (path.empty() || !CurrentReady() || !titleSurf_.rt || !canvasSurf_.rt || selectionInUse) {
            say(L"device_reopen: FAIL expected a painted local preview");
            return 0;
        }
        Hide();
        // Keep the old identity alive until the comparison. An allocator
        // could otherwise give the replacement the very same address.
        auto previous = d2d_;
        IdleTrim(true);
        const bool retired = !titleSurf_.rt && !canvasSurf_.rt && !infoSurf_.rt && !phBmp_;
        const bool replaced = previous && d2d_ && previous.Get() != d2d_.Get();
        previous.Reset();
        say(retired && replaced ? L"device_reopen: fresh factory" :
            retired && softwareRender_ ? L"device_reopen: software targets retired" : L"device_reopen: FAIL");
        Show({path}, 0, explorer_, false);
        return 700;
    }
    if (testMode_ && op == L"display_dpi") {
        const int dpi = _wtoi(arg.c_str());
        RECT rect{};
        if (dpi < 96 || dpi > 480 || !GetWindowRect(hwnd_, &rect)) {
            say(L"display_dpi: FAIL");
            return 0;
        }
        // A snapped window can retain its physical dimensions across a
        // monitor change. Do not manufacture a WM_SIZE to hide that case.
        SendMessageW(hwnd_, WM_DPICHANGED, MAKELONG(dpi, dpi), reinterpret_cast<LPARAM>(&rect));
        return 100;
    }
    if (testMode_ && op == L"surface_state") {
        auto valid = [this](HWND h, const D2DSurface& s) {
            RECT r{};
            if (!s.rt || !GetClientRect(h, &r)) return false;
            float x = 0, y = 0;
            s.rt->GetDpi(&x, &y);
            auto sz = s.rt->GetPixelSize();
            return LONG(sz.width) == r.right && LONG(sz.height) == r.bottom &&
                   std::abs(x - 96.f * scale_) < .1f && std::abs(y - 96.f * scale_) < .1f;
        };
        RECT r{};
        GetClientRect(title_, &r);
        say(Format(L"surfaces dpi=%d title_px=%ld title=%d canvas=%d info=%d", int(96.f * scale_ + .5f),
                   r.bottom, valid(title_, titleSurf_), valid(canvas_, canvasSurf_),
                   infoOpen_ && info_ ? int(valid(info_, infoSurf_)) : -1));
        return 0;
    }
    if (op == L"size") { // exercise the same user-sized flag as an interactive resize
        int width = 0, height = 0;
        if (swscanf_s(arg.c_str(), L"%d,%d", &width, &height) == 2 && width >= 360 && height >= 240) {
            RECT rect{}; GetWindowRect(hwnd_, &rect);
            SendMessageW(hwnd_, WM_ENTERSIZEMOVE, 0, 0);
            SendMessageW(hwnd_, WM_SIZING, WMSZ_RIGHT, reinterpret_cast<LPARAM>(&rect));
            SetWindowPos(hwnd_, nullptr, 0, 0, LONG(width * scale_), LONG(height * scale_),
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            SendMessageW(hwnd_, WM_EXITSIZEMOVE, 0, 0);
        }
        return 80;
    }
    if (op == L"window") {   // window | window:maximize | window:restore | window:reopen | window:title_dblclick
        if (arg == L"maximize") ShowWindow(hwnd_, SW_SHOWMAXIMIZED);
        else if (arg == L"restore") ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        else if (arg == L"reopen") { auto items = items_; int i = index_; Hide(); Show(items, i, explorer_, false); return 700; }
        else if (arg == L"title_dblclick") SendMessageW(hwnd_, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(20, 10));
        RECT r{}, c = ContentScreenRect(), t{};
        GetWindowRect(hwnd_, &r); GetWindowRect(title_, &t);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        say(Format(L"window %.0fx%.0f full=%d max=%d monitor=%d inside=%d title=%d gap=%ld keep=%d", (r.right - r.left) / scale_, (r.bottom - r.top) / scale_,
            fullscreen_, IsZoomed(hwnd_) != FALSE, EqualRect(&r, &mi.rcMonitor) != FALSE,
            r.left >= mi.rcWork.left && r.top >= mi.rcWork.top && r.right <= mi.rcWork.right && r.bottom <= mi.rcWork.bottom,
            IsWindowVisible(title_) != FALSE && t.bottom - t.top > 0, c.top - t.bottom, keepSize_));
        return 60;
    }
    if (op == L"title_layout") {
        RECT bounds{}; GetClientRect(title_, &bounds);
        int hitCount = 0, visible = 0;
        for (int i = 1; i < kTitleButtons; ++i) {
            const RECT& r = btnRect_[i];
            if (IsRectEmpty(&r)) continue;
            ++visible;
            POINT center{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
            if (PtInRect(&bounds, center) && TitleButtonAt(center) == i) ++hitCount;
        }
        say(Format(L"title width=%ld ready=%d hits=%d/%d close=%d more=%d edit=%d sequence=%d",
            bounds.right, CurrentReady(), hitCount, visible, !IsRectEmpty(&btnRect_[3]), !IsRectEmpty(&btnRect_[4]),
            !IsRectEmpty(&btnRect_[5]), !IsRectEmpty(&btnRect_[6])));
        return 0;
    }
    if (op == L"title_drag") {
        if (IsRectEmpty(&nameRect_)) { say(L"title drag: no filename"); return 0; }
        POINT c{(nameRect_.left + nameRect_.right) / 2, (nameRect_.top + nameRect_.bottom) / 2}, sc = c;
        ClientToScreen(title_, &sc);
        LPARAM point = MAKELPARAM(sc.x, sc.y);
        bool caption = SendMessageW(title_, WM_NCHITTEST, 0, point) == HTTRANSPARENT &&
                       SendMessageW(hwnd_, WM_NCHITTEST, 0, point) == HTCAPTION;
        // A delayed title input message must neither take nor release another control's capture.
        SetCapture(canvas_);
        SendMessageW(title_, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(c.x, c.y));
        SendMessageW(title_, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(c.x + GetSystemMetrics(SM_CXDRAG) + 4, c.y));
        SendMessageW(title_, WM_LBUTTONUP, 0, MAKELPARAM(c.x, c.y));
        bool preserved = GetCapture() == canvas_;
        SendMessageW(hwnd_, WM_CANCELMODE, 0, 0);
        say(Format(L"title caption=%d existing capture preserved=%d cancel released=%d",
                   caption, preserved, GetCapture() == nullptr));
        return 0;
    }
    if (op == L"slow_metadata") { testSlowMetadataName_ = arg; return 0; }
    if (op == L"nav") { Navigate(_wtoi(arg.c_str()), true); return 20; }
    if (op == L"selection_status") {
        DWORD handles = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles);
        say(Format(L"selection=%s resolved=%s ready=%d handles=%lu", CurrentPath().c_str(),
                   file_.name.c_str(), CurrentReady() ? 1 : 0, handles));
        return 0;
    }
    if (op == L"waitfor") return cur_ && cur_->ScriptCondition(arg) ? 0 : -1;
    if (op == L"wait") return std::max(0, _wtoi(arg.c_str()));
    if (op == L"view") {   // what live refresh would put back: zoom, page, scroll or playback position (Previewer::SaveView)
        std::wstring v;
        if (CurrentReady()) for (double d : cur_->SaveView()) v += Format(L" %.4f", d);
        say(L"view" + v + (live_.old || live_.reloading ? L" (reloading)" : L""));
        return 0;
    }
    if (op == L"log") { say(L"log: " + arg); return 0; }
    if (op == L"poke") { PokeOverlays(); return 0; }
    if (op == L"menu") { SetMenuTestChoice(arg); say(L"menu choice armed: " + arg); return 0; }
    if (op == L"find_action") { SearchQuickActions(&arg); return 0; }
    if (op == L"when_ready") {   // what a quick action from Explorer asks the preview for ("info", "model.full_scene")
        RunWhenReady(arg);
        say(L"when_ready " + arg + L", info panel " + (infoOpen_ ? L"open" : L"closed"));
        return 300;
    }
    if (op == L"action") {   // a host action by its keymap id (plus "open_with_list" = the Open button's dropdown)
        bool ran = RunAction(arg.c_str(), false);
        say(Format(L"action %s -> %s, status \"%s\"", arg.c_str(), ran ? L"ran" : L"not handled", status_.c_str()));
        return 60;
    }
    if (op == L"info") {   // dump the info panel's sections (BuildInfo of the current previewer + the File section)
        if (!infoOpen_) { say(L"info: panel closed"); return 0; }
        RebuildInfo();
        for (auto& s : info_s_) {
            say(L"info [" + s.title + L"]" + (s.advanced ? L" (advanced)" : L""));
            for (auto& r : s.rows)
                say(L"info   " + r.key + L" = " + r.value + (r.mono ? L"  (mono)" : L"") + (r.link.empty() ? L"" : L"  -> " + r.link));
        }
        return 0;
    }
    if (op == L"fkey") {   // a key for the control that has the keyboard focus, as in a real message loop
        HWND f = GetFocus();
        wchar_t name[64]{};
        HWND to = f;
        if (f) SendMessageW(f, WM_KEYDOWN, ParseVk(arg), 1);
        if (to && IsWindow(to)) SendMessageW(to, WM_KEYUP, ParseVk(arg), 0xC0000001);   // Space presses a button on release
        if (f) { if ((f = GetFocus()) != nullptr) GetWindowTextW(f, name, 64); }
        say(Format(L"fkey %s -> focus \"%s\" list=%d", arg.c_str(), name, ui::Flyout::IsOpen()));
        return 60;
    }
    if (op == L"flyout") {
        bool ok = ui::Flyout::PickForTest(arg);
        say(Format(L"flyout pick \"%s\": %s", arg.c_str(), ok ? L"ok" : L"NOT FOUND"));
        return 60;
    }
    if (op == L"snap") {
        bool ok = CaptureToPng(arg);
        say(Format(L"snap %s -> %s", ok ? L"ok" : L"FAILED", arg.c_str()));
        return 0;
    }
    if (op == L"expect") {
        bool ok = status_.find(arg) != std::wstring::npos;
        say(Format(L"expect \"%s\": %s (status: \"%s\")", arg.c_str(), ok ? L"PASS" : L"FAIL", status_.c_str()));
        return 0;
    }
    if (op == L"type") {
        for (wchar_t c : arg) SendMessageW(hwnd_, WM_CHAR, c, 1);
        say(Format(L"type \"%s\" -> status \"%s\"", arg.c_str(), status_.c_str()));
        return 30;
    }
    if (op == L"key" || op == L"ckey" || op == L"skey" || op == L"akey" || op == L"cskey") {
        UINT vk = ParseVk(arg);
        BYTE ks[256];
        GetKeyboardState(ks);
        BYTE saved[256];
        memcpy(saved, ks, 256);
        bool alt = op == L"akey";
        // Exactly the modifiers the step names: keys the user happens to hold on this PC must not leak into the test.
        for (int m : {VK_CONTROL, VK_LCONTROL, VK_RCONTROL, VK_SHIFT, VK_LSHIFT, VK_RSHIFT, VK_MENU, VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN})
            ks[m] = 0;
        if (op == L"ckey" || op == L"cskey") ks[VK_CONTROL] = ks[VK_LCONTROL] = 0x80;
        if (op == L"skey" || op == L"cskey") ks[VK_SHIFT] = ks[VK_LSHIFT] = 0x80;
        if (alt) ks[VK_MENU] = ks[VK_LMENU] = 0x80;
        SetKeyboardState(ks);
        SendMessageW(hwnd_, alt ? WM_SYSKEYDOWN : WM_KEYDOWN, vk, alt ? 0x20000001 : 1);
        SendMessageW(hwnd_, alt ? WM_SYSKEYUP : WM_KEYUP, vk, alt ? 0xE0000001 : 0xC0000001);
        SetKeyboardState(saved);
        say(Format(L"%s %u -> status \"%s\"", op.c_str(), vk, status_.c_str()));
        return 30;
    }
    bool ok = false;
    if (op == L"move" || op == L"click" || op == L"dblclick" || op == L"rclick") {
        POINT sp = ScriptPoint(arg, ok);
        if (!ok) { say(L"bad point: " + step); return 0; }
        std::wstring cls;
        if (op == L"move") cls = mouse(sp, 0, 0, 0, false);
        else if (op == L"click") cls = mouse(sp, WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON, false);
        else if (op == L"dblclick") cls = mouse(sp, WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON, true);
        else cls = mouse(sp, WM_RBUTTONDOWN, WM_RBUTTONUP, MK_RBUTTON, false);
        std::wstring extra;
        if (op == L"rclick") extra = L" menu: [" + LastMenuItemsForTest() + L"]";
        say(Format(L"%s %s on %s -> status \"%s\"%s", op.c_str(), arg.c_str(), cls.c_str(), status_.c_str(), extra.c_str()));
        return 60;
    }
    if (op == L"drag" || op == L"rdrag" || op == L"mdrag" || op == L"sdrag") {
        // drag = left button, rdrag = right, mdrag = middle, sdrag = left with Shift held.
        auto parts = Split(arg, L',');
        if (parts.size() < 4) { say(L"bad drag: " + step); return 0; }
        bool ok1, ok2;
        POINT a = ScriptPoint(parts[0] + L"," + parts[1], ok1), b = ScriptPoint(parts[2] + L"," + parts[3], ok2);
        UINT down = WM_LBUTTONDOWN, up = WM_LBUTTONUP;
        WPARAM mk = MK_LBUTTON;
        if (op == L"rdrag") { down = WM_RBUTTONDOWN; up = WM_RBUTTONUP; mk = MK_RBUTTON; }
        if (op == L"mdrag") { down = WM_MBUTTONDOWN; up = WM_MBUTTONUP; mk = MK_MBUTTON; }
        BYTE ks[256], saved[256];
        GetKeyboardState(ks);
        memcpy(saved, ks, 256);
        if (op == L"sdrag") { mk |= MK_SHIFT; ks[VK_SHIFT] = ks[VK_LSHIFT] = 0x80; SetKeyboardState(ks); }
        POINT cp;
        HWND t = ScriptHitTest(a, cp);
        RECT wr; GetWindowRect(t, &wr);
        PokeOverlays();
        SendMessageW(t, WM_MOUSEMOVE, mk & MK_SHIFT, MAKELPARAM(a.x - wr.left, a.y - wr.top));
        SendMessageW(t, down, mk, MAKELPARAM(a.x - wr.left, a.y - wr.top));
        for (int i = 1; i <= 8; ++i) {
            int x = a.x + (b.x - a.x) * i / 8 - wr.left, y = a.y + (b.y - a.y) * i / 8 - wr.top;
            SendMessageW(t, WM_MOUSEMOVE, mk, MAKELPARAM(x, y));
        }
        SendMessageW(t, up, mk & MK_SHIFT, MAKELPARAM(b.x - wr.left, b.y - wr.top));
        if (op == L"sdrag") SetKeyboardState(saved);
        say(Format(L"%s %s -> status \"%s\"", op.c_str(), arg.c_str(), status_.c_str()));
        return 60;
    }
    if (op == L"menusnap") { SetMenuTestSnapshot(arg); return 0; }
    if (op == L"hzdrag") {
        auto parts = Split(arg, L',');
        if (parts.size() < 5) { say(L"bad hzdrag: " + step); return 0; }
        bool ok1, ok2;
        POINT a = ScriptPoint(parts[0] + L"," + parts[1], ok1), b = ScriptPoint(parts[2] + L"," + parts[3], ok2), cp;
        int ms = std::clamp(_wtoi(parts[4].c_str()), 50, 20000);
        HWND t = ScriptHitTest(a, cp);
        RECT wr; GetWindowRect(t, &wr);
        std::thread([t, a, b, wr, ms] {
            auto at = [&](double k) { return MAKELPARAM(int(a.x + (b.x - a.x) * k) - wr.left, int(a.y + (b.y - a.y) * k) - wr.top); };
            PostMessageW(t, WM_LBUTTONDOWN, MK_LBUTTON, at(0));
            LARGE_INTEGER f, t0, n;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            for (long long i = 1; i <= ms; ++i) {   // one move per millisecond, spinning (Sleep is too coarse)
                do { YieldProcessor(); QueryPerformanceCounter(&n); } while ((n.QuadPart - t0.QuadPart) * 1000 < i * f.QuadPart);
                double ph = std::fmod(i / 600.0, 2.0);
                PostMessageW(t, WM_MOUSEMOVE, MK_LBUTTON, at(ph < 1 ? ph : 2 - ph));
            }
            PostMessageW(t, WM_LBUTTONUP, 0, at(0));
        }).detach();
        say(L"hzdrag started");
        return 0;
    }
    if (op == L"wheel") {
        auto parts = Split(arg, L',');
        if (parts.size() < 3) { say(L"bad wheel: " + step); return 0; }
        POINT sp = ScriptPoint(parts[0] + L"," + parts[1], ok);
        int delta = _wtoi(parts[2].c_str());
        POINT cp;
        HWND t = ScriptHitTest(sp, cp);
        PokeOverlays();
        // Wheel messages carry screen coordinates.
        SendMessageW(t, WM_MOUSEWHEEL, MAKEWPARAM(0, (short)delta), MAKELPARAM(sp.x, sp.y));
        say(Format(L"wheel %s -> status \"%s\"", arg.c_str(), status_.c_str()));
        return 60;
    }
    say(L"unknown step: " + step);
    return 0;
}

} // namespace glimpse
