// Pluto - when Pluto looks for a new version of itself. See tray_update.h.
#include "tray/tray_update.h"
#include "tray/tray_window.h"
#include "tray/tray_components.h"
#include "core/app_update.h"
#include "core/config.h"
#include "core/util.h"
#include "core/version.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace glimpse::tray::update {
namespace {

std::mutex g_mx;                   // everything up to g_cancel
State g_state;
bool g_loaded = false;             // update.available was read
std::function<void()> g_changed;
std::atomic<bool> g_cancel{false}, g_test{false};

// The version an earlier check found, as long as it is still newer than this one.
void Load() {
    if (g_loaded) return;
    g_loaded = true;
    const std::wstring s = CfgStr(L"update.available", L"");
    const size_t bar = s.find(L'|');
    if (bar == std::wstring::npos || appupdate::Compare(s.substr(0, bar), GLIMPSE_VERSION_WSTR) <= 0) return;
    g_state.version = s.substr(0, bar);
    g_state.size = _wcstoui64(s.c_str() + bar + 1, nullptr, 10);
}

void Change(const std::function<void(State&)>& f) {
    std::function<void()> changed;
    {
        std::lock_guard lock(g_mx);
        Load();
        f(g_state);
        changed = g_changed;
    }
    if (changed) changed();
}

// One job at a time: false when something runs already.
bool Begin(Step step) {
    bool ok = false;
    Change([&](State& s) {
        if (s.step != Step::Idle) return;
        s.step = step;
        s.error.clear();
        s.updating = step != Step::Checking;
        s.done = 0;
        ok = true;
    });
    if (ok) g_cancel = false;
    return ok;
}

bool LastTime(SYSTEMTIME& t) {
    const std::wstring s = CfgStr(L"update.last", L"");
    unsigned y, mo, d, h, mi;
    if (swscanf_s(s.c_str(), L"%u-%u-%u %u:%u", &y, &mo, &d, &h, &mi) != 5) return false;
    t = {};
    t.wYear = WORD(y); t.wMonth = WORD(mo); t.wDay = WORD(d); t.wHour = WORD(h); t.wMinute = WORD(mi);
    FILETIME ft;
    return SystemTimeToFileTime(&t, &ft) != 0;
}
bool Due() {
    SYSTEMTIME last, now;
    if (!LastTime(last)) return true;
    GetLocalTime(&now);
    ULARGE_INTEGER a, b;
    FILETIME fa, fb;
    if (!SystemTimeToFileTime(&last, &fa) || !SystemTimeToFileTime(&now, &fb)) return true;
    a.LowPart = fa.dwLowDateTime; a.HighPart = fa.dwHighDateTime;
    b.LowPart = fb.dwLowDateTime; b.HighPart = fb.dwHighDateTime;
    return b.QuadPart < a.QuadPart || b.QuadPart - a.QuadPart >= 24ull * 3600 * 10000000;
}

// Asks for the newest release and writes down the answer.
bool Ask(appupdate::Release& r, std::wstring& err, bool* deferDns = nullptr) {
    if (!appupdate::Lookup(r, [] { return g_cancel.load(); }, err, deferDns)) return false;
    SYSTEMTIME t;
    GetLocalTime(&t);
    CfgSet(L"update.last", Format(L"%04u-%02u-%02u %02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute));
    const bool newer = appupdate::Compare(r.version, GLIMPSE_VERSION_WSTR) > 0;
    CfgSet(L"update.available", newer ? r.version + L"|" + std::to_wstring(r.size) : L"");
    Log(L"update: newest release %s%s", r.version.c_str(), newer ? L" - an update" : L"");
    if (!newer) r = {};
    return true;
}

enum class CheckKind { Manual, Scheduled, Retry };

void RunCheck(CheckKind kind) {
    const bool automatic = kind != CheckKind::Manual;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    appupdate::Release r;
    std::wstring err;
    bool deferred = false;
    const bool ok = Ask(r, err, kind == CheckKind::Scheduled ? &deferred : nullptr);
    Change([&](State& s) {
        s.step = Step::Idle;
        if (ok) { s.version = r.version; s.size = r.size; }
        else if (!automatic) s.error = err;      // an automatic check tries again later, without a word
    });
    if (deferred) PostMessageW(detail::OwnerWindow(), kMsgRetryDns, 0, 0);
    if (ok && automatic && !r.version.empty() && CfgStr(L"update.notified", L"") != r.version)
        PostMessageW(detail::OwnerWindow(), kMsgFound, 0, 0);
}

void RunInstall() {
    auto end = [](const std::wstring& error) {
        Change([&](State& s) { s.step = Step::Idle; s.done = 0; s.error = error; });
    };
    appupdate::Release r;
    std::wstring err;
    if (!Ask(r, err)) return end(g_cancel ? L"" : err);
    Change([&](State& s) { s.version = r.version; s.size = r.size; });
    if (r.version.empty()) return end(L"");      // it was taken back meanwhile
    appupdate::Package package;
    ULONGLONG told = 0;
    const bool got = package.Download(r, [&](uint64_t done) {
        if (ULONGLONG now = GetTickCount64(); now - told >= 100) {
            told = now;
            Change([&](State& s) { s.done = done; });
        }
    }, [] { return g_cancel.load(); }, err);
    if (!got) return end(err);
    Change([](State& s) { s.step = Step::Installing; });
    CfgSet(L"update.pending", r.version);
    ConfigFlush();
    HANDLE setup = package.Start(err);
    if (!setup) { CfgSet(L"update.pending", L""); return end(err); }
    Log(L"update: %s is being installed", r.version.c_str());
    // Normally the setup ends this process now and starts the new version. Still here when it is done: nothing changed.
    WaitForSingleObject(setup, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(setup, &code);
    CloseHandle(setup);
    LogError(L"update: the setup ended with %lu and Pluto still runs", code);
    CfgSet(L"update.pending", L"");
    end(L"The update didn’t finish and nothing was changed. Save or close any Quick Edit window, then try again.");
}

} // namespace

State Now() {
    std::lock_guard lock(g_mx);
    Load();
    return g_state;
}
bool Supported() { return g_test || appupdate::Available(); }
bool CanInstall() {
    static const bool installed = components::InstalledCopy();
    return g_test || installed;
}

std::wstring LastCheck() {
    SYSTEMTIME t, now;
    if (!LastTime(t)) return {};
    wchar_t time[64] = L"", date[80] = L"";
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, time, _countof(time));
    GetLocalTime(&now);
    if (t.wYear == now.wYear && t.wMonth == now.wMonth && t.wDay == now.wDay) return std::wstring(L"Last checked today at ") + time;
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"d MMMM yyyy", date, _countof(date), nullptr);
    return std::wstring(L"Last checked on ") + date + L" at " + time;
}

void Listen(std::function<void()> changed) {
    std::lock_guard lock(g_mx);
    g_changed = std::move(changed);
}

void Check() {
    if (detail::AppWindowTestMode()) { detail::TestLog(L"update: check"); return; }
    if (Begin(Step::Checking)) std::thread(RunCheck, CheckKind::Manual).detach();
}
void Install() {
    if (detail::AppWindowTestMode()) { detail::TestLog(L"update: install"); return; }
    if (CanInstall() && Begin(Step::Downloading)) std::thread(RunInstall).detach();
}
void Cancel() {
    if (detail::AppWindowTestMode()) { detail::TestLog(L"update: cancel"); return; }
    g_cancel = true;
}

void Start() {
    const std::wstring pending = CfgStr(L"update.pending", L"");
    if (pending.empty()) return;
    CfgSet(L"update.pending", L"");
    if (pending == GLIMPSE_VERSION_WSTR)
        detail::ShowTrayNotice(L"Pluto was updated", L"Version " GLIMPSE_VERSION_WSTR L" is installed. Click to see what’s new.", detail::kSetNew);
    else {
        LogError(L"update: %s was not installed", pending.c_str());
        detail::ShowTrayNotice(L"Pluto wasn’t updated", L"Version " GLIMPSE_VERSION_WSTR L" is still installed. You can try again in Settings.", detail::kSetAbout);
    }
}

void Tick(bool retry) {
    if (detail::AppWindowTestMode() || !CanInstall()) return;
    if (Now().step != Step::Idle) return;
    if (!retry) std::thread(appupdate::CleanDownloads).detach();
    if (Supported() && CfgBool(L"update.auto", true) && Due() && Begin(Step::Checking))
        std::thread(RunCheck, retry ? CheckKind::Retry : CheckKind::Scheduled).detach();
}

void Announce() {
    const State s = Now();
    if (s.version.empty()) return;
    CfgSet(L"update.notified", s.version);
    detail::ShowTrayNotice(L"Pluto " + s.version + L" is available", L"Click to see what’s new and update.", detail::kSetAbout);
}

void SetForTest(const State& s) {
    g_test = true;
    Change([&](State& now) { now = s; });
}

} // namespace glimpse::tray::update
