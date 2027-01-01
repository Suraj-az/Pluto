// Pluto - the list of settings a person chooses, and its export. See prefs.h.
#include "prefs.h"
#include "config.h"
#include "ready.h"
#include "registry.h"
#include "storage.h"
#include "thumb_types.h"
#include "util.h"
#include "version.h"
#include <algorithm>

namespace glimpse {

const std::vector<Pref>& Prefs() {
    static const std::vector<Pref> list = [] {
        using P = Pref;
        constexpr const wchar_t *gen = L"General", *win = L"Preview window", *av = L"Video and audio", *perf = L"Performance",
            *store = L"Storage", *types = L"File types", *logs = L"Logs", *edit = L"Quick Edit";
        std::vector<P> v = {
            {L"autostart", P::Bool, L"1", L"", gen},
            {L"update.auto", P::Bool, L"1", L"", gen},
            {L"trigger", P::Choice, L"space", L"space ctrlspace", gen},
            {L"hold_preview", P::Bool, L"0", L"", gen},
            {L"follow_selection", P::Bool, L"1", L"", gen},
            {L"live_refresh", P::Bool, L"1", L"", gen},
            {L"thumbs", P::Bool, L"1", L"", gen},
        };
        for (auto& g : thumbs::Groups()) {
            v.push_back({g.key, P::Bool, L"1", L"", gen});
            v.push_back({std::wstring(g.key) + L".always", P::Bool, L"0", L"", gen});
        }
        v.insert(v.end(), {
            {L"theme", P::Choice, L"system", L"system light dark", gen},
            {L"style", P::Choice, L"mica", L"mica solid", gen},
            {L"accent.windows", P::Bool, L"1", L"", gen},
            {L"accent", P::Color, L"#1B5FDB", L"", gen},
            {L"animations", P::Choice, L"auto", L"auto on off", gen},
            {L"quick.favorites", P::List, L"", L"", gen},

            {L"on_top", P::Bool, L"1", L"", win},
            {L"window.pos", P::Choice, L"center", L"center remember", win},
            {L"keep_size", P::Bool, L"0", L"", win},
            {L"fullscreen_video", P::Bool, L"0", L"", win},
            {L"title_details", P::Bool, L"1", L"", win},
            {L"info_panel", P::Bool, L"0", L"", win},

            {L"autoplay", P::Bool, L"1", L"", av},
            {L"volume", P::Number, L"80", L"0 100", av},
            {L"remember_volume", P::Bool, L"1", L"", av},
            {L"loop_short", P::Bool, L"1", L"", av},
            {L"waveform.audio", P::Bool, L"1", L"", av},
            {L"waveform.video", P::Bool, L"1", L"", av},
            {L"spectrogram", P::Bool, L"0", L"", av},
            {L"hwdec", P::Bool, L"1", L"", av},

            {L"priority", P::Choice, L"high", L"high abovenormal normal", perf},
            {L"software_render", P::Bool, L"0", L"", perf},
            {L"trim_delay", P::Number, L"15", L"5 600", perf},
            {L"ready", P::Choice, L"auto", L"auto always save", perf},
            {L"ready.minutes", P::Number, L"10", L"1 1440", perf},
            {L"model.quality", P::Choice, L"auto", L"auto high fast", perf},

            {L"cache.limit_mb", P::Number, L"2048", L"256 100000", store},
        });
        for (auto* c : {L"Video", L"Audio", L"Images", L"Design files", L"3D models", L"Projects", L"PDF", L"Books", L"Text & code", L"Markdown & CSV", L"Archives",
                        L"Fonts", L"Folders & shortcuts", L"Programs & certificates", L"Office"})
            v.push_back({CategoryKey(c), P::Bool, CategoryDefault(c) ? L"1" : L"0", L"", types});
        v.insert(v.end(), {
            {L"office.handlers", P::Bool, L"0", L"", types},
            {L"log", P::Bool, L"1", L"", logs},
            {L"log_level", P::Number, L"1", L"0 2", logs},

            {L"edit.confirm_overwrite", P::Bool, L"1", L"", edit},
            {L"edit.av.quality", P::Number, L"70", L"0 100", edit},
            {L"edit.av.gpu", P::Bool, L"1", L"", edit},
            {L"edit.av.snap", P::Bool, L"1", L"", edit},
            {L"edit.av.safe_area", P::Bool, L"1", L"", edit},
            {L"edit.av.vo_countin", P::Bool, L"1", L"", edit},
            {L"edit.av.silence_db", P::Number, L"-50", L"-60 -30", edit},
        });
        return v;
    }();
    return list;
}

const std::vector<LeftOut>& PrefsLeftOut() {
    static const std::vector<LeftOut> list = {
        {L"window.x", L"where the window last was on this PC"}, {L"window.y", L"where the window last was on this PC"},
        {L"window.w", L"a size for this PC's screen; the choice is keep_size"}, {L"window.h", L"a size for this PC's screen; the choice is keep_size"},
        {L"edit.window", L"where the editor window last was on this PC"},
        {L"json.tree", L"a choice in the menu of a JSON preview"},
        {L"books.remember", L"a choice for this PC, in the preview's More menu"},
        {L"mute", L"how the player was last left, not a setting"},
        {L"volume.last", L"last playback level on this device"},
        {L"blender_path", L"a path on this PC"},
        {L"file_managers", L"programs on this PC; only set by hand"},
        {L"edit.separate_process", L"troubleshooting; only set by hand"},
        {L"edit.av.gif_width", L"only set by hand"}, {L"edit.av.gif_fps", L"only set by hand"},
        {L"sequence.ram_mb", L"for this PC's memory; only set by hand"},
        {L"worker.keep_loaded", L"before 2.1; read into ready"}, {L"worker.idle_minutes", L"before 2.1; read into ready.minutes"},
        {L"blend_cache_mb", L"before 3.0; read into cache.limit_mb"},
        {L"onboarded", L"history"}, {L"welcome_shown", L"history"}, {L"crash.seen", L"history"},
        {L"update.last", L"history"}, {L"update.available", L"history"}, {L"update.notified", L"history"}, {L"update.pending", L"history"},
        {L"preview.protection", L"legacy device-local isolation policy"},
        {L"info.advanced", L"details are always included when Info opens"},
        {L"deps.autocheck", L"retired update setting"}, {L"deps.every", L"retired update setting"}, {L"deps.notify", L"retired update setting"},
        {L"deps.last", L"history"}, {L"deps.available", L"history"}, {L"deps.notified", L"history"},
    };
    return list;
}

namespace {
std::vector<std::wstring> Words(const std::wstring& s) {
    std::vector<std::wstring> v;
    for (size_t i = 0; i < s.size();) {
        size_t e = std::min(s.find(L' ', i), s.size());
        if (e > i) v.push_back(s.substr(i, e - i));
        i = e + 1;
    }
    return v;
}
std::wstring OneLine(std::wstring s) {
    for (auto& c : s) if (c < 32) c = L' ';
    return s;
}
} // namespace

std::wstring PrefValue(const Pref& p) {
    // Settings that replaced older ones have their own way of reading them.
    if (p.key == L"ready") { const Ready r = ReadyMode(); return r == Ready::Always ? L"always" : r == Ready::Save ? L"save" : L"auto"; }
    if (p.key == L"ready.minutes") return std::to_wstring(ReadyMinutes());
    if (p.key == L"cache.limit_mb") return std::to_wstring(storage::Limit() >> 20);
    const std::wstring s = OneLine(CfgStr(p.key.c_str(), p.def.c_str()));
    switch (p.kind) {
    case Pref::Bool: return CfgBool(p.key.c_str(), p.def == L"1") ? L"1" : L"0";
    case Pref::Number: {
        const auto range = Words(p.values);
        return std::to_wstring(std::clamp(CfgInt(p.key.c_str(), _wtoi(p.def.c_str())), _wtoi(range[0].c_str()), _wtoi(range[1].c_str())));
    }
    case Pref::Choice: {
        const std::wstring low = ToLower(s);
        for (auto& w : Words(p.values)) if (w == low) return w;
        return p.def;
    }
    case Pref::Color: {
        const std::wstring hex = !s.empty() && s[0] == L'#' ? s.substr(1) : s;
        return hex.size() == 6 && hex.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos ? L"#" + hex : p.def;
    }
    case Pref::List: return s;
    }
    return p.def;
}

std::wstring PrefsText() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    std::wstring s = Format(L"# Pluto settings, exported %04u-%02u-%02u from Pluto %s\r\n", t.wYear, t.wMonth, t.wDay,
                            GLIMPSE_VERSION_WSTR);
    s += L"# Shortcuts are exported separately: Settings > Shortcuts > Export.\r\n\r\n[Pluto settings]\r\n";
    s += Format(L"format=%d\r\n", kPrefsFormat);
    const wchar_t* page = L"";
    for (auto& p : Prefs()) {
        if (wcscmp(page, p.page)) s += std::wstring(L"\r\n# ") + (page = p.page) + L"\r\n";
        s += p.key + L"=" + PrefValue(p) + L"\r\n";
    }
    return s;
}

bool ExportPrefs(const std::wstring& path, std::wstring& err) {
    auto failed = [&](DWORD e) {
        wchar_t* m = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (wchar_t*)&m, 0, nullptr);
        err = L"The settings weren't exported to " + path + L". " + (m ? std::wstring(m) : Format(L"Windows error %lu", e));
        while (!err.empty() && err.back() <= L' ') err.pop_back();
        LocalFree(m);
        return false;
    };
    const std::string bytes = "\xEF\xBB\xBF" + WideToUtf8(PrefsText());
    const std::wstring part = path + Format(L".%lu-%llx.part", GetCurrentProcessId(), GetTickCount64());
    HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return failed(GetLastError());
    DWORD n = 0, e = 0;
    if (!WriteFile(h, bytes.data(), (DWORD)bytes.size(), &n, nullptr) || !FlushFileBuffers(h)) e = GetLastError();
    else if (n != bytes.size()) e = ERROR_DISK_FULL;
    CloseHandle(h);
    if (!e && !MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) e = GetLastError();
    if (!e) return true;
    DeleteFileW(part.c_str());
    return failed(e);
}

} // namespace glimpse
