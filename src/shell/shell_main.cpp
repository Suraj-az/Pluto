// Pluto - shell module public API: start/stop, settings, preview visibility, focus hand-back.
#include "shell/shell_internal.h"
#include "core/config.h"
#include "core/util.h"

namespace glimpse::shell {

namespace detail {
std::atomic<HWND> g_notify{nullptr};
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_ctrlSpace{false};
std::atomic<bool> g_follow{true};
std::atomic<bool> g_previewVisible{false};
std::atomic<HWND> g_previewHwnd{nullptr};
} // namespace detail

namespace {
bool g_started = false;
}

bool Start(HWND notify) {
    if (g_started) return true;
    detail::g_notify = notify;
    ReloadSettings();
    bool staOk = detail::StaStart();
    bool hookOk = detail::HookStart();
    g_started = true;
    Log(L"shell: started (hook %d, sta %d, trigger %s)", hookOk, staOk, detail::g_ctrlSpace.load() ? L"ctrl+space" : L"space");
    return hookOk && staOk;
}

void Stop() {
    if (!g_started) return;
    double t0 = NowMs();
    detail::HookStop();
    detail::StaStop();
    detail::g_notify = nullptr;
    g_started = false;
    Log(L"shell: stopped in %.1f ms", NowMs() - t0);
}

void SetEnabled(bool enabled) {
    bool was = detail::g_enabled.exchange(enabled);
    // Coming back from pause: the hook may have been dropped meanwhile - install a fresh one.
    if (enabled && !was) detail::HookRequestReinstall();
}

void ReloadSettings() {
    detail::g_ctrlSpace = ToLower(CfgStr(L"trigger", L"space")) == L"ctrlspace";
    const bool follow = CfgBool(L"follow_selection", true);
    if (detail::g_follow.exchange(follow) != follow && detail::g_previewVisible.load())
        detail::StaPreviewVisibilityChanged();   // wake a sleeping poller on re-enable
    detail::SetFileManagerList(CfgStr(L"file_managers", L""));   // extra process names, e.g. "myfm.exe other.exe"
}

void SetPreviewVisible(bool visible, HWND previewHwnd) {
    if (previewHwnd) detail::g_previewHwnd = previewHwnd;
    detail::g_previewVisible = visible;
    detail::StaPreviewVisibilityChanged();
}

void ActivateExplorer(HWND explorer) {
    if (!explorer || !IsWindow(explorer) || IsIconic(explorer) || ForegroundGestureActive()) return;
    // We are the foreground process (the user just closed our window), so this is allowed. Explorer
    // restores keyboard focus to the control it had (the item view) when it is reactivated.
    // SetForegroundWindow doesn't wait for the target thread, so a hung Explorer can't block us.
    SetForegroundWindow(explorer);
}

} // namespace glimpse::shell
