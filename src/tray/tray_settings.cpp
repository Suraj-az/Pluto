// Pluto - Settings window (tray > Settings...). Every change is applied live: CfgSet* updates the cache
// and queues pluto.ini persistence, then main is told to reload (kCmdSettingsChanged) via NotifySettingsChanged.
//
// Keys written here that core/modules may not read yet (defaults in brackets):
//   fullscreen_video [0]  title_details [1]  remember_volume [1]  loop_short [1]  trim_delay [15] (seconds)
//   on_top [1]  ready [auto]  ready.minutes [10]  cache.limit_mb [2048]
//   log [1]  log_level [1]
#include "ui/strings.h"
#include "tray/tray_window.h"
#include "ui/dialog.h"
#include "tray_support.h"
#include "core/ready.h"
#include "core/storage.h"
#include <map>
#include "core/changelog.h"
#include "core/thumbs.h"
#include "core/thumb_reg.h"
#include "core/thumb_why.h"
#include <thread>
#include "core/config.h"
#include "core/hardware.h"
#ifdef GLIMPSE_WITH_MODEL
#include "model/model_quality.h"
#endif
#include "tray_components.h"
#include "tray_update.h"
#include "core/links.h"
#include <atomic>
#include <memory>
#include "core/keymap.h"
#include "core/prefs.h"
#include "core/registry.h"
#include "core/util.h"
#include "core/version.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <climits>
#include <thread>

namespace glimpse::tray {

namespace {

enum Page { P_General = detail::kSetGeneral, P_Preview = detail::kSetPreview, P_Keys = detail::kSetShortcuts, P_Video = detail::kSetVideo,
            P_New = detail::kSetNew, P_Store = detail::kSetStorage, P_Perf = detail::kSetPerf, P_Types = detail::kSetTypes, P_Deps = detail::kSetDeps, P_Logs = detail::kSetLogs,
            P_About = detail::kSetAbout };

// ---------------------------------------------------------------- helpers for Dependencies / Logs
std::wstring NowText() {
    SYSTEMTIME st; GetLocalTime(&st);
    return Format(L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
}

void Changed() { detail::NotifySettingsChanged(); }
// Theme / style / accent changed: main reloads (preview window), every Settings / Guide window and Quick Edit re-theme now.
void LookChanged() { Changed(); AppWindow::ReThemeAll(); }
void SetBool(const wchar_t* key, bool on) { CfgSetInt(key, on ? 1 : 0); Changed(); }
std::wstring Lower(const wchar_t* key, const wchar_t* def) { return ToLower(CfgStr(key, def)); }

bool Confirm(HWND owner, const wchar_t* title, const wchar_t* text, const wchar_t* action) {
    ui::DialogOptions d;
    if (detail::AppWindowTestMode()) {   // PLUTO_TEST_DIALOG: draw it into this PNG
        detail::TestLog(std::wstring(L"confirm (auto-yes): ") + title);
        wchar_t png[1024] = L"";
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DIALOG", png, 1024)) return true;
        d.snapPath = png;
    }
    d.owner = owner;
    d.title = title;
    d.body = text;
    d.buttons = {action, L"Cancel"};
    d.primary = 0;
    d.cancel = 1;
    d.icon = ui::DialogIcon::Warning;
    return ui::ShowDialog(d) == 0;
}

// Standard file dialogs for the shortcuts backup and the settings export. Test mode: the variable names the file, no dialog.
bool PickFile(HWND owner, bool save, std::wstring& path, const wchar_t* title, const wchar_t* name, const COMDLG_FILTERSPEC& type,
              const wchar_t* ext, const wchar_t* testVar) {
    if (detail::AppWindowTestMode()) {
        wchar_t buf[MAX_PATH * 2] = {};
        GetEnvironmentVariableW(testVar, buf, MAX_PATH * 2);
        path = buf;
        return !path.empty();
    }
    Microsoft::WRL::ComPtr<IFileDialog> fd;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return false;
    COMDLG_FILTERSPEC spec[] = {type, {L"All files", L"*.*"}};
    fd->SetFileTypes(2, spec);
    fd->SetTitle(title);
    if (save) { fd->SetFileName(name); fd->SetDefaultExtension(ext); }
    DWORD o = 0;
    fd->GetOptions(&o);
    fd->SetOptions(o | FOS_FORCEFILESYSTEM | (save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST));
    if (FAILED(fd->Show(owner))) return false;
    Microsoft::WRL::ComPtr<IShellItem> it;
    PWSTR p = nullptr;
    if (FAILED(fd->GetResult(&it)) || FAILED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
    path = p;
    CoTaskMemFree(p);
    return true;
}
bool PickShortcutsFile(HWND owner, bool save, std::wstring& path) {
    return PickFile(owner, save, path, save ? L"Export shortcuts" : L"Import shortcuts", L"Pluto shortcuts.txt",
                    {L"Shortcuts (*.txt;*.ini;*.json)", L"*.txt;*.ini;*.json"}, L"txt", L"PLUTO_TEST_SHORTCUTS");
}

class SettingsWin final : public AppWindow {
protected:
    const wchar_t* ClassName() const override { return L"PlutoSettings"; }
    const wchar_t* WindowTitle() const override { return L"Pluto Settings"; }
    SIZE DefaultSizeDip() const override { return SIZE{1000, 720}; }

    std::vector<NavItem> BuildNav() override {
        return {{0xE713, msg::Get(msg::Id::SettingsGeneral)}, {0xE7F4, msg::Get(msg::Id::SettingsPreview)}, {0xE765, msg::Get(msg::Id::SettingsShortcuts)}, {0xE714, msg::Get(msg::Id::SettingsMedia)},
                {0xEC4A, msg::Get(msg::Id::SettingsPerformance)}, {0xEDA2, msg::Get(msg::Id::SettingsStorage)}, {0xE8A5, msg::Get(msg::Id::SettingsFiles)}, {0xEA86, msg::Get(msg::Id::SettingsDependencies)}, {0xE9F9, msg::Get(msg::Id::SettingsDiagnostics)},
                {0xE81C, msg::Get(msg::Id::SettingsChangelog)}, {0xE946, msg::Get(msg::Id::SettingsAbout), false, !update::Now().version.empty()}};
    }

    void BuildPage(int page, PageBuilder& b) override {
        if (!listening_) {
            listening_=true;
            update::Listen([this,post=UiPoster()] { post([this] { UpdateChanged(); }); });
        }
        if (DWORD error = ConfigSaveError()) {
            b.Button(0xE7BA, L"Settings have not been saved", Format(L"Windows error %lu. Check that pluto.ini is writable.",error),
                     L"Retry", [] { ConfigRetry(); });
        }
        if (page!=P_Deps) depsReady_=false;
        if (page!=P_Store) { sized_=false; storageResult_.clear(); }
        if (page!=P_Perf && showHardware_) {
            showHardware_=false;
            hardware_={};
        }
        if (page != P_Logs && (reading_ || logsReady_ || preparing_)) {
            CloseReport(); reading_=logsReady_=false; area_=0; logInfo_={};
        }
        switch (page) {
        case P_General: General(b); break;
        case P_Preview: Preview(b); break;
        case P_Keys: Shortcuts(b); break;
        case P_Video: Video(b); break;
        case P_Perf: Perf(b); break;
        case P_Store: Storage(b); break;
        case P_New: History(b); break;
        case P_Types: Types(b); break;
        case P_Deps: Deps(b); break;
        case P_Logs: Logs(b); break;
        default: About(b); break;
        }
    }

    void OnDestroyed() override;
public:
    bool CaptureConfetti(UINT vk) {
        return GetForegroundWindow() == Hwnd() && !capId_.empty() && OnCaptureKey(vk, true, true, true, true);
    }
protected:
    void OnPageLeave() override { EndCapture(); filter_.clear(); exportMsg_.clear(); }
    bool OnCaptureKey(UINT vk, bool ctrl, bool shift, bool alt, bool down) override;

private:
    // ---- Shortcuts page state
    std::wstring filter_;
    bool changedOnly_ = false;
    std::wstring capId_;            // action being captured ("" = none)
    int capSlot_ = -1;              // binding index being replaced; -1 = add a new one
    std::wstring live_;             // modifiers held so far ("Ctrl+Shift+...")
    std::wstring confId_;           // action with a pending conflict
    int confSlot_ = -1;
    keys::Combo confCombo_{};
    std::vector<std::wstring> confWith_;
    std::wstring exportMsg_;            // General: result of the last settings export
    bool exportOk_ = false;
    std::wstring backupMsg_;            // result of the last export / import
    keys::Snapshot undoSnap_;           // bindings before the last import
    bool canUndoImport_ = false;

    void EndCapture() { capId_.clear(); capSlot_ = -1; live_.clear(); confId_.clear(); confWith_.clear(); }
    void StartCapture(const std::wstring& id, int slot) {
        EndCapture();
        capId_ = id; capSlot_ = slot;
        PostRebuild();
    }
    static bool Matches(const keys::Action& a, const std::wstring& f) {
        if (f.empty()) return true;
        std::wstring hay = ToLower(std::wstring(a.label) + L" " + a.area + L" " + keys::Text(a.id) + L" " + a.id);
        return hay.find(ToLower(f)) != std::wstring::npos;
    }
    static std::wstring Label(const std::wstring& id) {
        const keys::Action* a = keys::Find(id);
        return a ? a->label : id;
    }
    void Apply(const std::wstring& id, int slot, const keys::Combo& c) {
        std::vector<keys::Combo> v = keys::Get(id);
        if (slot >= 0 && slot < (int)v.size()) v[slot] = c; else v.push_back(c);
        std::vector<keys::Combo> out;   // drop duplicates, keep order
        for (auto& x : v) if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
        keys::Set(id, out);
        Changed();
    }
    static void RemoveCombo(const std::wstring& id, const keys::Combo& c) {
        std::vector<keys::Combo> v = keys::Get(id), out;
        for (auto& x : v) if (!keys::Match(x, c) && !keys::Match(c, x)) out.push_back(x);
        if (out.size() != v.size()) keys::Set(id, out);
    }
    void Commit(const keys::Combo& c) {
        std::wstring id = capId_;
        int slot = capSlot_;
        auto conf = keys::Conflicts(id, c);
        EndCapture();
        if (!conf.empty()) {
            confId_ = id; confSlot_ = slot; confCombo_ = c; confWith_ = conf;
        } else {
            Apply(id, slot, c);
        }
        Rebuild();
    }
    void Replace() {
        for (auto& o : confWith_) RemoveCombo(o, confCombo_);
        std::wstring id = confId_;
        int slot = confSlot_;
        keys::Combo c = confCombo_;
        EndCapture();
        Apply(id, slot, c);
        PostRebuild();
    }

    void Backup(PageBuilder& b) {
        b.Section(L"Backup");
        b.Para(L"Save all shortcuts to a small text file, or load them from one (also from pluto.ini or a .json file).", true);
        std::vector<std::pair<std::wstring, std::function<void()>>> btns;
        btns.push_back({L"Export…", [this] {
            std::wstring path, err;
            if (!PickShortcutsFile(Hwnd(), true, path)) return;
            backupMsg_ = keys::ExportToFile(path, err) ? L"Exported all shortcuts to " + path : err;
            detail::TestLog(L"shortcuts export: " + backupMsg_);
            PostRebuild();
        }});
        btns.push_back({L"Import…", [this] {
            std::wstring path;
            if (!PickShortcutsFile(Hwnd(), false, path)) return;
            keys::Snapshot before = keys::TakeSnapshot();
            keys::ImportResult r = keys::ImportFromFile(path);
            backupMsg_ = r.Summary();
            if (r.ok && r.imported > 0) { undoSnap_ = std::move(before); canUndoImport_ = true; Changed(); }
            detail::TestLog(L"shortcuts import: " + backupMsg_);
            EndCapture();
            PostRebuild();
        }});
        if (canUndoImport_)
            btns.push_back({L"Undo import", [this] {
                keys::RestoreSnapshot(undoSnap_);
                canUndoImport_ = false;
                backupMsg_ = L"Import undone. Your previous shortcuts are back.";
                detail::TestLog(L"shortcuts import undone");
                Changed();
                EndCapture();
                PostRebuild();
            }});
        b.Buttons(std::move(btns));
        if (!backupMsg_.empty()) b.Info(0xE946, backupMsg_, L"");
    }

    void Shortcuts(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsShortcuts));
        b.Para(L"Click a shortcut to change it, then press the new key combination. Esc cancels. Use × or Backspace to remove a binding. "
               L"The key that opens previews from File Explorer is set in General.", true);
        b.Search(L"Search shortcuts", filter_, [this](const std::wstring& t) { filter_ = t; PostRebuild(); });
        b.Toggle(0xE71C, L"Changed shortcuts only", L"Show bindings that differ from their defaults",
                 changedOnly_, [this](bool on) { EndCapture(); changedOnly_ = on; PostRebuild(); });
        if (filter_.empty() && !changedOnly_) Backup(b);
        int shown = 0;
        for (auto& area : keys::Areas()) {
            bool header = false;
            for (auto& a : keys::Actions()) {
                if (area != a.area || !Matches(a, filter_)) continue;
                if (changedOnly_ && keys::IsDefault(a.id) && capId_ != a.id && confId_ != a.id) continue;
                if (!header) { b.Section(area); header = true; }
                ++shown;
                std::wstring id = a.id;
                std::vector<keys::Combo> combos = keys::Get(id);
                std::vector<std::wstring> chips;
                for (auto& c : combos) chips.push_back(keys::Text(c));
                bool cap = capId_ == id, conf = confId_ == id;
                std::vector<std::wstring> buttons;
                std::wstring desc;
                if (conf) {
                    std::wstring with;
                    for (auto& o : confWith_) with += (with.empty() ? L"" : L", ") + Label(o);
                    desc = keys::Text(confCombo_) + L" is also used by: " + with;
                    buttons = {L"Replace", L"Cancel"};
                } else if (cap) {
                    desc = capSlot_ >= 0 ? L"Press the new shortcut. Esc cancels, Backspace removes this one."
                                         : L"Press the shortcut to add. Esc cancels.";
                } else if (!keys::IsDefault(id)) {
                    buttons = {L"Reset"};
                    std::wstring d;
                    for (auto& c : keys::Defaults(id)) d += (d.empty() ? L"" : L" / ") + keys::Text(c);
                    desc = L"Default: " + (d.empty() ? std::wstring(L"none") : d);
                }
                bool unavailable = false;
                if (id == L"fun.confetti" && !cap && !conf && !combos.empty()) {
                    desc = L"Ctrl+Alt+Shift shortcuts work across apps. Other shortcuts work in previews.";
                    for (const auto& key : combos) {
                        if (key.ctrl && key.alt && key.shift && !keys::ConfettiRegistered(key)) {
                            desc = L"Windows couldn't register " + keys::Text(key) + L". Choose another shortcut.";
                            unavailable = true;
                            break;
                        }
                    }
                }
                if (!cap && !conf) {
                    auto append = [&](const std::wstring& hint) {
                        if (!hint.empty()) desc += (desc.empty() ? L"" : L"\n") + hint;
                    };
                    append(keys::Context(id));
                    if (!keys::IsDefault(id)) for (const auto& combo : combos) {
                        auto conflicts = keys::Conflicts(id, combo);
                        if (conflicts.empty()) continue;
                        append(keys::Text(combo) + L" also runs " + Label(conflicts.front()) + L". Choose a different binding.");
                        unavailable = true;
                        break;
                    }
                }
                Block& row = b.Shortcut(a.label, desc, chips, buttons, !cap && !conf && combos.size() < 4,
                    [this, id, conf](int part, int index) {
                        switch (part) {
                        case Block::PartRow: if (capId_ != id && !conf) StartCapture(id, keys::Get(id).empty() ? -1 : 0); break;
                        case Block::PartChip: StartCapture(id, index); break;
                        case Block::PartAdd: StartCapture(id, -1); break;
                        case Block::PartChipX: {
                            auto v = keys::Get(id);
                            if (index < (int)v.size()) { v.erase(v.begin() + index); keys::Set(id, v); Changed(); }
                            EndCapture();
                            PostRebuild();
                            break;
                        }
                        case Block::PartLabel:
                            if (conf) { if (index == 0) Replace(); else { EndCapture(); PostRebuild(); } }
                            else { keys::Reset(id); Changed(); EndCapture(); PostRebuild(); }
                            break;
                        }
                    });
                row.capturing = cap;
                row.captureText = live_.empty() ? std::wstring(L"Press a shortcut…") : live_;
                row.warn = conf || unavailable;
                row.accent = conf;
            }
        }
        if (!shown && changedOnly_ && filter_.empty()) b.Para(L"All shortcuts use their defaults.", true);
        else if (!shown) b.Para(L"No shortcuts match “" + filter_ + L"”.", true);
        b.Section(L"Defaults");
        b.Button(0xE777, L"Reset all shortcuts", L"Every shortcut goes back to its default", L"Reset all", [this] {
            if (!Confirm(Hwnd(), L"Reset all shortcuts?", L"Every keyboard shortcut goes back to its default.", L"Reset all")) return;
            keys::ResetAll();
            Changed();
            EndCapture();
            PostRebuild();
        });
    }

    void General(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsGeneral));
        bool dev = detail::IsDevBuild(detail::ExePath());
        b.Toggle(0xE7E8, L"Start with Windows",
                 dev ? L"Start Pluto in the background when you sign in (applies to the installed copy only)"
                     : L"Start Pluto in the background when you sign in",
                 CfgBool(L"autostart", true), [](bool on) {
                     CfgSetInt(L"autostart", on ? 1 : 0);
                     detail::SyncAutostart(on);
                     Changed();
                 });
        b.Dropdown(0xE765, L"Preview key", L"The key that opens a preview of the selected file in File Explorer",
                   {L"Space", L"Ctrl+Space"}, Lower(L"trigger", L"space") == L"ctrlspace" ? 1 : 0, [](int i) {
                       CfgSet(L"trigger", i == 1 ? L"ctrlspace" : L"space");
                       Changed();
                   });
        b.Toggle(0xE8B3, L"Follow Explorer selection", L"Update the preview when you select another file in Explorer. You can also change this in the preview menu",
                 CfgBool(L"follow_selection", true), [](bool on) { SetBool(L"follow_selection", on); });
        b.Toggle(0xE72C, L"Update when the file changes", L"Show the new content when the previewed file is saved again. Zoom, page and playback position stay",
                 CfgBool(L"live_refresh", true), [](bool on) { SetBool(L"live_refresh", on); });
        b.Toggle(0xE765, L"Hold to preview", L"Hold the preview key for half a second and release to close. A tap still toggles the preview.",
                 CfgBool(L"hold_preview", false), [](bool on) { SetBool(L"hold_preview", on); });
        Appearance(b);
        Thumbnails(b, dev);
        b.Section(L"Your settings");
        b.Button(0xE74E, L"Export settings", L"Save your choices in all of Settings to a file. Shortcuts are exported separately", L"Export…", [this] {
            std::wstring path, err;
            if (!PickFile(Hwnd(), true, path, L"Export settings", L"Pluto settings.ini", {L"Pluto settings (*.ini)", L"*.ini"}, L"ini",
                          L"PLUTO_TEST_SETTINGS_FILE")) return;
            exportOk_ = ExportPrefs(path, err);
            exportMsg_ = exportOk_ ? L"Exported your settings to " + path : err;
            detail::TestLog(L"settings export: " + exportMsg_);
            PostRebuild();
        });
        if (!exportMsg_.empty()) b.Info(exportOk_ ? 0xE73E : 0xE7BA, exportMsg_, L"");
        b.Link(0xE765, L"Export shortcuts", L"In Settings > Shortcuts, under Backup", [this] { Select(P_Keys); });
        b.Section(L"Help");
        b.Link(0xE82D, L"Guide", L"Shortcuts, every supported file type, tips and troubleshooting", [] { OpenGuide(); });
    }

    // Settings > General > File Explorer thumbnails. Keys: thumbs, <group>, <group>.always (core/thumbs.h GroupMode). Numbers and names
    // come from the same plan the registration uses (core/thumb_reg.h).
    static void SetGroup(const wchar_t* key, thumbs::Mode m) {
        CfgSetInt(key, m != thumbs::Mode::Off);
        CfgSetInt((std::wstring(key) + L".always").c_str(), m == thumbs::Mode::Always);
    }
    static void ApplyThumbs(const wchar_t* chosen) {
        if (!detail::AppWindowTestMode()) std::thread([c = std::wstring(chosen)] { thumbs::SyncRegistration(c.c_str()); }).detach();
        Changed();
    }
    // Before other providers are replaced: which ones, in which groups. key nullptr = all groups.
    bool ConfirmReplace(const wchar_t* key) {
        auto plan = thumbs::Plan([&](const wchar_t* g) { return !key || !wcscmp(g, key) ? thumbs::Mode::Always : thumbs::Mode::Off; });
        std::wstring body;
        int kept = 0;
        for (auto& g : thumbs::Groups()) {
            std::map<std::wstring, int> by;
            for (auto& e : plan) {
                if (wcscmp(e.group, g.key)) continue;
                if (e.why == thumbs::Why::Replaced) ++by[thumbs::ProviderName(e.foreign)];
                kept += e.why == thumbs::Why::DefaultApp;
            }
            if (by.empty()) continue;
            body += std::wstring(g.label) + L": ";
            for (auto& [name, n] : by) body += Format(L"%s%d from %s", name == by.begin()->first ? L"" : L", ", n, name.c_str());
            body += L"\n";
        }
        if (body.empty()) return true;   // nothing to replace
        body = L"Pluto will draw these file types instead:\n\n" + body;
        if (kept) body += Format(L"\n%d file type%s with the default app, which brings its own pictures.", kept, kept == 1 ? L" stays" : L"s stay");
        body += L"\nYour default apps don't change, and turning this off brings the previous pictures back. Thumbnails Windows has already saved "
                L"stay until the file changes.";
        return Confirm(Hwnd(), L"Use Pluto for these thumbnails?", body.c_str(), L"Use Pluto");
    }
    // The answer comes from a worker thread: it draws the file once in another process.
    bool checking_ = false;
    void CheckThumbnail() {
        std::wstring path;
        if (checking_ || !PickFile(Hwnd(), false, path, L"Check a file", L"", {L"All files", L"*.*"}, L"", L"PLUTO_TEST_CHECK")) return;
        checking_ = true;
        PostRebuild();
        std::thread([this, path, post = UiPoster()] {
            ComInit com(COINIT_MULTITHREADED);
            const thumbs::WhyReport why = thumbs::WhyNoPicture(path);
            post([this, path, why] {
                checking_ = false;
                PostRebuild();
                ui::DialogOptions d;
                wchar_t png[1024] = L"";
                if (detail::AppWindowTestMode()) {
                    detail::TestLog(L"check a file: " + why.title + L" | " + why.body);
                    if (!GetEnvironmentVariableW(L"PLUTO_TEST_DIALOG", png, 1024)) return;
                    d.snapPath = png;
                }
                d.owner = Hwnd();
                d.title = why.title;
                d.body = why.body;
                d.fileName = path.substr(path.find_last_of(L'\\') + 1);
                d.buttons = {L"Close", L"Copy details"};
                d.primary = d.cancel = 0;
                d.icon = ui::DialogIcon::Info;
                if (ui::ShowDialog(d) == 1) CopyToClipboard(why.details);
            });
        }).detach();
    }
    bool showThumbnailGroups_ = false;
    void Thumbnails(PageBuilder& b, bool dev) {
        using thumbs::Mode;
        using thumbs::Why;
        b.Section(L"File Explorer thumbnails");
        const bool on = CfgBool(L"thumbs", true);
        std::wstring about = L"Show preview pictures in File Explorer. Choose how Pluto works with other thumbnail providers.";
        if (const std::wstring blocked = thumbs::PolicyBlocks(); !blocked.empty()) about = blocked;
        else if (thumbs::RegNum(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"IconsOnly"))
            about = L"File Explorer is set to always show icons. Turn that off in its Options to see pictures";
        if (dev) about += L" (applies to the installed copy only)";
        b.Toggle(0xE91B, L"Thumbnails for more file types", about, on, [this](bool v) {
            CfgSetInt(L"thumbs", v);
            ApplyThumbs(L"");
            PostRebuild();
        });
        b.Button(0xE9CE, L"Check a file", L"Find out why File Explorer shows an icon instead of a picture. Nothing is changed", checking_ ? L"Checking\u2026" : L"Choose file\u2026",
                 [this] { CheckThumbnail(); });
        if (!on) return;
        int always = 0, fill = 0, off = 0;
        for (auto& g : thumbs::Groups()) {
            const Mode mode = thumbs::GroupMode(g.key);
            if (mode == Mode::Always) ++always;
            else if (mode == Mode::Off) ++off;
            else ++fill;
        }
        const bool all = !fill && !off;
        std::wstring summary = !always && !off ? L"Pluto fills gaps. Existing thumbnail providers stay in place."
                             : all ? L"Pluto is preferred for every supported group."
                             : Format(L"Fill missing: %d   ·   Always use Pluto: %d   ·   Off: %d", fill, always, off);
        // The closed summary needs only local preferences. Defer the provider inventory.
        b.Button(0xE8B9, L"Thumbnail preferences", summary, showThumbnailGroups_ ? L"Hide groups" : L"Show groups", [this] {
            showThumbnailGroups_ = !showThumbnailGroups_;
            PostRebuild();
        });
        if (!showThumbnailGroups_) return;
        b.Toggle(0xE8B9, L"Use Pluto for all supported types",
                 L"Turn on to prefer Pluto over other providers for every group. Turn off to fill gaps in enabled groups.", all, [this](bool v) {
                     if (!v || ConfirmReplace(nullptr)) {
                         for (auto& g : thumbs::Groups()) if (v || thumbs::GroupMode(g.key) != Mode::Off) SetGroup(g.key, v ? Mode::Always : Mode::Fill);
                         ApplyThumbs(L"");
                     }
                     PostRebuild();
                 });
        const auto plan = thumbs::Plan(thumbs::GroupMode);
        for (auto& g : thumbs::Groups()) {
            const Mode m = thumbs::GroupMode(g.key);
            int total = 0, mine = 0, taken = 0;
            std::map<std::wstring, int> others;
            for (auto& e : plan) {
                if (wcscmp(e.group, g.key)) continue;
                ++total;
                mine += e.on;
                taken += e.why == Why::TakenBack;
                if (!e.on && !e.foreign.empty()) ++others[thumbs::ProviderName(e.foreign)];
            }
            std::wstring desc = g.about;
            if (m != Mode::Off) {
                std::wstring who;
                for (auto& [name, n] : others) who += (who.empty() ? L"" : L", ") + Format(L"%s %d", name.c_str(), n);
                desc += mine == total ? L". Pluto draws them all" : Format(L". Pluto draws %d of %d", mine, total);
                if (!who.empty()) desc += L" (" + who + L")";
                if (taken) desc += Format(L". %d changed by another program; choose again to take %s back", taken, taken == 1 ? L"it" : L"them");
            }
            b.Dropdown(0xE8B9, g.label, desc, {L"Fill missing", L"Always use Pluto", L"Off"}, m == Mode::Always ? 1 : m == Mode::Off ? 2 : 0, [this, key = g.key](int i) {
                if (i != 1 || ConfirmReplace(key)) {
                    SetGroup(key, i == 1 ? Mode::Always : i == 2 ? Mode::Off : Mode::Fill);
                    ApplyThumbs(key);
                }
                PostRebuild();
            });
        }
    }

    // Settings > General > Appearance: theme, transparency, accent colour, animations. Keys: theme, style, accent.windows,
    // accent, animations (core/config.h). Everything applies at once in every open window.
    void Appearance(PageBuilder& b) {
        b.Section(L"Appearance");
        std::wstring t = Lower(L"theme", L"system");
        b.Dropdown(0xE790, L"Theme", L"Colours of the preview, Settings, Guide and Quick Edit windows",
                   {L"Match Windows", L"Light", L"Dark"}, t == L"light" ? 1 : t == L"dark" ? 2 : 0, [](int i) {
                       CfgSet(L"theme", i == 1 ? L"light" : i == 2 ? L"dark" : L"system");
                       LookChanged();
                   });
        // DESIGN.md "Materials": On = Windows' own Mica on Pluto's windows and Acrylic on its menus, solid by itself where Windows
        // says so; Off = always solid. style=solid is Off, anything else On (2.3's "mica", the older "glass").
        bool on = Lower(L"style", L"mica") != L"solid";
        std::wstring why = ui::MaterialReason();
        std::wstring sd = L"Windows and menus let a little of the desktop through. Pictures, pages and players always stay solid";
        if (on && !why.empty()) sd = L"Not visible right now: " + why;
        b.Toggle(0xE771, L"Transparency effects", sd, on, [this](bool v) {
            CfgSet(L"style", v ? L"mica" : L"solid");
            LookChanged();
            PostRebuild();   // the description may change
        });
        bool win = CfgBool(L"accent.windows", true);
        b.Toggle(0xE7E6, L"Use the Windows accent colour", L"The colour of buttons, selection, sliders and progress follows Windows",
                 win, [this](bool on) {
                     CfgSetInt(L"accent.windows", on ? 1 : 0);
                     LookChanged();
                     PostRebuild();   // shows / hides the colours
                 });
        if (!win) {
            UINT32 cur = 0x1B5FDB;
            ui::ParseHexColor(CfgStr(L"accent", L"#1B5FDB"), &cur);
            bool dark = GetTheme().dark;
            std::vector<std::wstring> names;
            std::vector<UINT32> cols;
            int sel = -1;
            const auto& sw = ui::AccentSwatches();
            for (size_t i = 0; i < sw.size(); ++i) {
                names.push_back(sw[i].name);
                cols.push_back(dark ? sw[i].dark : sw[i].light);
                if (sw[i].light == cur) sel = (int)i;
            }
            b.Swatches(0, L"Accent colour", L"Pick a colour, or type your own below", names, cols, sel, [this](int i) {
                const auto& s = ui::AccentSwatches();
                if (i < 0 || i >= (int)s.size()) return;
                CfgSet(L"accent", ui::HexColor(s[i].light));
                LookChanged();
                PostRebuild();
            });
            b.Field(L"Custom colour, like #3A86FF", sel < 0 ? ui::HexColor(cur) : std::wstring(), [this](const std::wstring& text) {
                UINT32 rgb = 0;
                if (!ui::ParseHexColor(text, &rgb) || text.size() < 4) return;   // apply only complete colours
                CfgSet(L"accent", ui::HexColor(rgb));
                LookChanged();
                if (Block* s = FindBlock(L"Accent colour")) {   // no rebuild: the field keeps the focus while typing
                    s->sel = -1;
                    for (size_t k = 0; k < ui::AccentSwatches().size(); ++k) if (ui::AccentSwatches()[k].light == rgb) s->sel = (int)k;
                }
            });
        }
        std::wstring an = Lower(L"animations", L"auto");
        b.Dropdown(ui::Icon::Speed, L"Animations", L"Short fades and slides in menus, dialogs, pages and panels",
                   {L"Match Windows", L"On", L"Off"}, an == L"on" ? 1 : an == L"off" ? 2 : 0, [](int i) {
                       CfgSet(L"animations", i == 1 ? L"on" : i == 2 ? L"off" : L"auto");
                       Changed();
                   });
    }

    void Preview(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsPreview));
        std::wstring ot = keys::First(L"view.on_top");
        b.Toggle(0xE718, L"Preview window stays on top",
                 L"Keep the preview above other windows" + (ot.empty() ? std::wstring() : L" (" + ot + L" switches it for the open preview)"),
                 CfgBool(L"on_top", true), [](bool on) { SetBool(L"on_top", on); });
        // where the window opens (window.pos=center|remember; view.center centres it now).
        std::wstring ck = keys::First(L"view.center");
        bool rem = Lower(L"window.pos", L"center") == L"remember";
        std::wstring cd = rem ? L"Opens where you last moved it, always fully on a screen you have"
                              : L"Opens in the middle of the screen with the File Explorer window you preview from";
        if (!ck.empty()) cd += L" (" + ck + L" centres the open preview" + std::wstring(rem ? L" and remembers that spot)" : L")");
        b.Dropdown(0xE7C4, L"Open the preview", cd, {L"In the middle of the screen", L"Where I left it"}, rem ? 1 : 0, [this](int i) {
            CfgSet(L"window.pos", i == 1 ? L"remember" : L"center");
            Changed();
            PostRebuild();   // the description changes
        });
        b.Toggle(0xE73F, L"Remember window size", L"Resize a preview to set the size for future files. Turn this off to fit each file.",
                 CfgBool(L"keep_size", false), [](bool on) { SetBool(L"keep_size", on); });
        b.Toggle(0xE740, L"Open videos in full screen", L"Videos start in full screen; Esc returns to the window",
                 CfgBool(L"fullscreen_video", false), [](bool on) { SetBool(L"fullscreen_video", on); });
        b.Toggle(0xE8EC, L"Show file details in the title bar", L"Dimensions, duration, codec and size next to the file name",
                 CfgBool(L"title_details", true), [](bool on) { SetBool(L"title_details", on); });
    }

    void Video(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsMedia));
        b.Para(L"These defaults apply when you open a preview. Use the player controls for the current file.", true);
        b.Toggle(0xE768, L"Play automatically", L"Start videos and music as soon as the preview opens",
                 CfgBool(L"autoplay", true), [](bool on) { SetBool(L"autoplay", on); });
        b.Slider(0xE767, L"Default volume", L"Volume a preview starts with", 0, 100, 5, std::clamp(CfgInt(L"volume", 80), 0, 100),
                 [](int v) { return std::to_wstring(v); }, [](int v) { CfgSetInt(L"volume", v); CfgSetInt(L"volume.last", v); Changed(); });
        b.Toggle(0xE994, L"Remember volume", L"Use the last volume you set in a preview instead of the default",
                 CfgBool(L"remember_volume", true), [](bool on) {
                     if (!on) CfgSet(L"volume.last", L"");
                     SetBool(L"remember_volume", on);
                 });
        b.Toggle(0xE8EE, L"Loop short videos", L"Repeat videos shorter than 30 seconds",
                 CfgBool(L"loop_short", true), [](bool on) { SetBool(L"loop_short", on); });
        b.Section(L"Seek bar");
        // the waveform takes the seek bar's place (media.waveform toggles it in the player; remembered per kind).
        std::wstring wk = keys::First(L"media.waveform");
        std::wstring wh = wk.empty() ? std::wstring() : L" (" + wk + L" in the player)";
        b.Toggle(0xE9E9, L"Waveform for music", L"Show sound levels along the audio timeline" + wh,
                 CfgBool(L"waveform.audio", true), [](bool on) { SetBool(L"waveform.audio", on); });
        b.Toggle(0xE9E9, L"Waveform for videos", L"Show sound levels along the video timeline" + wh,
                 CfgBool(L"waveform.video", true), [](bool on) { SetBool(L"waveform.video", on); });
        b.Section(L"Related");
        b.Link(0xE945, L"Playback performance", L"Change hardware decoding and how long Pluto keeps the player ready.",
               [this] {
                   Select(P_Perf);
                   if (auto* row = FindBlock(L"Hardware decoding")) ScrollTo(row->y - 12, false);
               });
    }

    void Perf(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsPerformance));
        b.Section(L"While previewing");
        std::wstring pr = Lower(L"priority", L"high");
        b.Dropdown(0xE9D9, L"Priority while previewing", L"Keeps previews smooth while renders and exports use the CPU",
                   {L"High (recommended)", L"Above normal", L"Normal"}, pr == L"abovenormal" ? 1 : pr == L"normal" ? 2 : 0, [](int i) {
                       CfgSet(L"priority", i == 1 ? L"abovenormal" : i == 2 ? L"normal" : L"high");
                       Changed();
                   });
        b.Dropdown(0xE7F4, L"Rendering", L"Use the CPU if windows or videos display incorrectly. 3D models choose a graphics device separately.",
                   {L"GPU (recommended)", L"CPU (software)"}, CfgBool(L"software_render", false) ? 1 : 0, [](int i) {
                       CfgSetInt(L"software_render", i == 1 ? 1 : 0);
                       Changed();
                       AppWindow::ReThemeAll();   // our own windows switch renderer too
                   });
#ifdef GLIMPSE_WITH_MODEL
        auto quality=Lower(L"model.quality",L"auto");
        int choice=quality==L"high"?1:quality==L"fast"?2:0;
        const wchar_t* help[]={
            L"Balances smooth edges and movement. Reduces smoothing for slow models or battery saver.",
            L"Uses more graphics power to soften jagged edges, even in battery saver. Movement may slow down.",
            L"Turns edge smoothing off to keep complex models moving smoothly. Edges may look jagged."
        };
        b.Dropdown(0xF158,L"3D preview quality",std::wstring(help[choice])+L" Applies to the next model.",
            {L"Automatic (recommended)",L"Smoother edges",L"Faster movement"},choice,[this](int i) {
                CfgSet(L"model.quality",i==1?L"high":i==2?L"fast":L"auto");
                Changed();
                PostRebuild();
            });
#endif
        b.Toggle(0xE950, L"Hardware decoding", L"Use the graphics card for video when available. If playback looks wrong, turn this off and reopen the video.",
                 CfgBool(L"hwdec", true), [](bool on) { SetBool(L"hwdec", on); });
        b.Section(L"Memory while idle");
        static const int kTrim[] = {5, 15, 60, 300};
        int td = CfgInt(L"trim_delay", 15), sel = 1;
        for (int i = 0; i < 4; ++i) if (td == kTrim[i]) sel = i;
        b.Dropdown(0xE916, L"Free memory after closing", L"Keep recently used memory briefly so the next preview opens faster.",
                   {L"After 5 seconds", L"After 15 seconds", L"After 1 minute", L"After 5 minutes"}, sel, [](int i) {
                       CfgSetInt(L"trim_delay", kTrim[std::clamp(i, 0, 3)]);
                       Changed();
                   });
        Ready rm = ReadyMode();
        b.Dropdown(0xE945, L"Keep previews ready",
                   rm == Ready::Auto ? L"Keeps previews ready and frees memory when Windows runs low."
                   : rm == Ready::Always ? L"Keeps previews ready even when Windows runs low on memory."
                                         : L"Uses less memory. The first preview after a pause takes a moment longer.",
                   {L"Automatic", L"Always", L"Save memory"}, rm == Ready::Always ? 1 : rm == Ready::Save ? 2 : 0, [this](int i) {
                       CfgSet(L"ready", i == 1 ? L"always" : i == 2 ? L"save" : L"auto");
                       Changed();
                       PostRebuild();
                   });
        if (rm == Ready::Save) {
            static const int kMin[] = {2, 5, 10, 15, 30, 60};
            std::vector<std::wstring> mo;
            int ms = 0, best = INT_MAX, cur = ReadyMinutes();
            for (int i = 0; i < 6; ++i) {
                mo.push_back(Format(L"After %d minutes", kMin[i]));
                if (std::abs(kMin[i] - cur) < best) { best = std::abs(kMin[i] - cur); ms = i; }
            }
            b.Dropdown(0xE916, L"Give memory back", L"After this long without a preview", mo, ms,
                       [](int i) { CfgSetInt(L"ready.minutes", kMin[std::clamp(i, 0, 5)]); Changed(); });
        }
        b.Section(L"Details");
        b.Button(0xE977,L"About this PC",L"View hardware and the settings Pluto uses for 3D models and image sequences.",
            showHardware_?L"Hide details":L"Show details",[this] {
                showHardware_=!showHardware_;
                if (showHardware_) ReadHardware();
                else hardware_={};
                PostRebuild();
            });
        if (showHardware_) Hardware(b);
        b.Link(0xE897, L"How Pluto stays fast", L"Priority, memory and decoding explained in the Guide", [] {
            int perf = detail::GuidePageOf(L"Everything else") + 1;   // the page after the file categories
            detail::OpenGuidePage(perf);
        });
    }

    void Types(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsFiles));
        b.Para(L"Choose which files Pluto previews. Turning a category off leaves its file details available. Explorer thumbnails have separate settings.", true);
        b.Gap(4);
        for (auto& c : detail::FileCategories()) {
            std::wstring key = CategoryKey(c.name.c_str());
            size_t n = detail::CategoryExtensions(c.name).size();
            std::wstring desc = c.summary + (n ? Format(n == 1 ? L"  ·  %zu type" : L"  ·  %zu types", n) : std::wstring());
            b.Toggle(c.icon, c.name, desc, CategoryOn(c.name.c_str()), [key](bool on) { SetBool(key.c_str(), on); });
        }
        b.Section(L"Related");
        b.Link(0xE91B, L"File Explorer thumbnails", L"Choose providers by file type or check why a picture is missing.",
               [this] {
                   showThumbnailGroups_ = true;
                   Select(P_General);
                   if (auto* row = FindBlock(L"File Explorer thumbnails")) ScrollTo(row->y - 12, false);
               });
        if (CategoryOn(L"Office")) {
            b.Toggle(0xE8A5, L"Use installed Office preview handlers",
                     L"Prefer an installed Office viewer when available. Isolated previews use Pluto’s built-in reader.",
                     CfgBool(L"office.handlers", false), [](bool on) { SetBool(L"office.handlers", on); });
        }
        b.Link(0xE8A5, L"See every supported extension", L"The Guide lists the exact extensions and codecs per category",
               [] { detail::OpenGuidePage(detail::GuideSupportedFilesPage()); });
    }

    // The automatic check only looks for files. Reading the whole package
    // or large codecs is reserved for an explicit request.
    components::State deps_;
    bool depsBusy_=false, depsReady_=false;
    std::wstring depMessage_,depTime_;
    void InspectComponents(bool verify) {
        if (depsBusy_) return;
        depsBusy_=true;
        depMessage_.clear();
        auto post=UiPoster();
        std::thread([this,post,verify] {
            components::State s;
            try { s=components::Inspect(verify); } catch (...) {}
            post([this,s=std::move(s)]() mutable {
                deps_=std::move(s);
                depsBusy_=false;
                depsReady_=CurrentPage()==P_Deps;
                depTime_=NowText();
                if (depsReady_) Rebuild();
            });
        }).detach();
    }
    void PickSetup() {
        if (depsBusy_ || !deps_.repairable || detail::AppWindowTestMode()) return;
        if (!Confirm(Hwnd(),L"Reinstall components?",
              L"Save your work first. Choose your original PlutoSetup " GLIMPSE_VERSION_WSTR
              L" file. Pluto will check it before opening Setup. Choose Repair there to reinstall program files and keep your settings.",
              L"Choose installer")) return;
        Microsoft::WRL::ComPtr<IFileOpenDialog> fd;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&fd)))) {
            depMessage_=L"Couldn’t open the file picker. Open PlutoSetup yourself and choose Repair.";
            PostRebuild(); return;
        }
        COMDLG_FILTERSPEC spec{L"PlutoSetup (*.exe)",L"*.exe"};
        fd->SetFileTypes(1,&spec);
        fd->SetTitle(L"Choose the original PlutoSetup " GLIMPSE_VERSION_WSTR);
        DWORD options=0;
        fd->GetOptions(&options);
        fd->SetOptions(options|FOS_FORCEFILESYSTEM|FOS_FILEMUSTEXIST|FOS_NOCHANGEDIR|FOS_DONTADDTORECENT);
        if (FAILED(fd->Show(Hwnd()))) return;
        Microsoft::WRL::ComPtr<IShellItem> item;
        PWSTR p=nullptr;
        if (FAILED(fd->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&p))) return;
        std::wstring file=p;
        CoTaskMemFree(p);
        depsBusy_=true;
        depMessage_.clear();
        PostRebuild();
        auto post=UiPoster();
        std::thread([this,post,file] {
            std::wstring message;
            try { message=components::Repair(file); }
            catch (...) { message=L"Couldn’t verify the installer. Try opening the original PlutoSetup yourself."; }
            post([this,message] {
                depsBusy_=false;
                depMessage_=message;
                if (CurrentPage()==P_Deps) Rebuild();
            });
        }).detach();
    }
    void Deps(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsDependencies));
        b.Para(L"Pluto Setup manages these components. If a feature stops working, check its files here.",true);
        if (!depsReady_ && !depsBusy_) InspectComponents(false);
        auto& s=deps_;
        if (s.items.empty()) {
            if (depsBusy_) b.Info(0xEA86,L"Checking component files…",L"");
            else b.Status(Block::DotWarn,L"Couldn’t check the files",L"",L"Please try again.",{{L"Retry",[this]{ InspectComponents(false); PostRebuild(); }}});
            return;
        }
        auto title=s.issues?L"Some components need attention":s.verified?L"Bundled files verified":L"All components found";
        auto summary=Format(L"%d of %d available  ·  Checked at %s",int(s.items.size())-s.issues,int(s.items.size()),depTime_.c_str());
        b.Status(depsBusy_?Block::DotPending:s.issues?Block::DotWarn:Block::DotOk,depsBusy_?L"Checking files…":title,L"",summary,
            {{s.repairable?L"Verify files":L"Refresh",[this]{ InspectComponents(deps_.repairable); PostRebuild(); }}}).enabled=!depsBusy_;
        if (!depMessage_.empty()) b.Status(Block::DotWarn,L"Setup couldn’t start",L"",depMessage_);
        for (const auto& row : s.items) if (!row.ok)
            b.Status(Block::DotWarn, row.name, row.status, row.purpose);
        if (s.repairable) {
            b.Button(0xE90F,L"Reinstall components",L"Choose PlutoSetup " GLIMPSE_VERSION_WSTR L", then select Repair. Leave Keep settings on to retain preferences and shortcuts. "
                L"Don\u2019t have the file? Download it from GitHub (About > Pluto on GitHub).",L"Choose installer",[this]{ PickSetup(); }).enabled=!depsBusy_;
        } else b.Info(0xE90F,L"Reinstall components",L"This copy has no matching repair record. Open PlutoSetup "
            GLIMPSE_VERSION_WSTR L" (you can download it from GitHub) and choose Repair with Keep settings on.");
        for (bool system:{false,true}) {
            bool first = true;
            for (const auto& row : s.items) if (row.ok && row.system == system) {
                if (first) b.Section(system ? L"Provided by Windows" : L"Included with Pluto");
                first = false;
                b.Status(Block::DotOk, row.name, row.status, row.purpose);
            }
        }
    }

    // Logs & diagnostics. A preview is immutable until dismissed. A worker
    // started on a previous visit cannot restore private data on a later one.
    support::Logs logInfo_;
    support::Report report_;
    int area_=0;
    unsigned logGeneration_=0;
    bool private_=false, reading_=false, preparing_=false, logsReady_=false;
    std::wstring logError_;
    void CloseReport() {
        ++logGeneration_;
        private_=preparing_=false;
        report_={};
        logError_.clear();
    }
    void BackToLogs() {
        CloseReport();
        Select(P_Logs);
    }
    void ReadLogs(support::Cleanup cleanup=support::Cleanup::None,bool prepare=false) {
        if (reading_ || preparing_) return;
        reading_=!prepare;
        preparing_=prepare;
        logError_.clear();
        auto post=UiPoster();
        std::thread([this,post,cleanup,prepare,area=area_,raw=private_,generation=logGeneration_] {
            support::Logs logs;
            support::Report result;
            bool ok=true;
            try {
                logs=support::Scan(cleanup);
                if (prepare) result=support::Collect(logs,area,raw);
            } catch (...) { ok=false; }
            post([this,prepare,generation,ok,logs=std::move(logs),result=std::move(result)]() mutable {
                if (generation!=logGeneration_ || CurrentPage()!=P_Logs) return;
                reading_=preparing_=false;
                logsReady_=true;
                logInfo_=std::move(logs);
                if (!ok) logError_=L"Couldn’t read diagnostics. Try again.";
                if (prepare && ok) { report_=std::move(result); Select(P_Logs); }
                else Rebuild();
            });
        }).detach();
    }
    void Review(PageBuilder& b) {
        bool raw=report_.sensitive;
        b.Title(report_.sections.front().title==L"Original crash report"?L"Crash report":L"Support report");
        auto& row=b.Status(raw?Block::DotWarn:Block::DotOk,raw?L"Contains private details":L"Personal paths hidden",L"",
            raw?L"Check for file names, accounts and other private text before sharing.":L"Only the sections below will be copied. No raw log text or memory dumps.",
            {{L"Copy report",nullptr},{L"Back",[this]{ BackToLogs(); }}});
        row.accent=true;
        row.clicks[0]=[this,p=&row] {
            bool ok=CopyToClipboard(report_.CopyText());
            SetButtonLabel(p,0,ok?L"Copied":L"Try again",1800);
        };
        for (const auto& s:report_.sections) b.TextCard(0,s.title,s.text);
        b.Button(0xE72B,L"Return to diagnostics",L"Go back to change what’s included or create a fresh report.",L"Back",
                 [this]{ BackToLogs(); });
    }
    void Logs(PageBuilder& b) {
        if (!report_.sections.empty()) { Review(b); return; }
        b.Title(msg::Get(msg::Id::SettingsDiagnostics));
        b.Para(L"Choose what to include, then review the report before copying it. Nothing is sent automatically.",true);
        if (!logsReady_ && !reading_) ReadLogs();
        bool idle=logsReady_ && !reading_ && !preparing_;
        if (!logError_.empty()) b.Status(Block::DotWarn,L"Diagnostics unavailable",L"",logError_,{{L"Retry",[this]{ ReadLogs(); PostRebuild(); }}});
        b.Dropdown(0xE71C,L"Problem area",L"Choose which logs to check. Leave All features selected if unsure.",
                   support::Areas(),area_,[this](int i){ area_=i; }).enabled=!preparing_;
        auto& priv=b.Toggle(0xE72E,L"Include paths and log text",
            private_?L"Names, file paths and messages may appear. Check before sharing.":L"Off by default. Turn on only if you want to share file names, paths and recent messages.",
            private_,[this](bool v){ private_=v; PostRebuild(); });
        priv.enabled=!preparing_; priv.warn=private_;
        b.Button(0xE9F9,L"Support report",L"Includes system details, component checks, recent error counts and a crash summary.",
                 preparing_?L"Preparing…":L"Review report",[this]{ ReadLogs(support::Cleanup::None,true); PostRebuild(); },true).enabled=idle;
        b.Section(L"Activity logs");
        bool on=CfgBool(L"log",true);
        b.Toggle(0xE9D9,L"Record activity",on?L"Save events on this PC to help diagnose problems.":L"New activity won’t be logged. Existing files are kept.",
                 on,[this](bool v){ SetBool(L"log",v); PostRebuild(); }).enabled=!preparing_;
        int level=std::clamp(CfgInt(L"log_level",1),0,2);
        auto& detailRow=b.Dropdown(0xE9F9,L"Log detail",!on?L"Turn on Record activity to change this setting.":
            level==2?L"Reproduce the issue, then return to Normal to reduce disk use.":
            level==0?L"Records failures only. Normal adds context for troubleshooting.":L"Recommended for daily use. Debug adds detail for hard-to-reproduce problems.",
            {L"Errors only",L"Normal",L"Debug"},level,[this](int i){ CfgSetInt(L"log_level",i); LogSetLevel(i); Changed(); PostRebuild(); });
        detailRow.enabled=on && !preparing_; detailRow.warn=on && level==2;
        auto& li=logInfo_;
        auto open=[](std::wstring dir) {
            if (!dir.empty()) std::thread([dir]{ auto hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED); detail::OpenFolder(dir); if (SUCCEEDED(hr)) CoUninitialize(); }).detach();
        };
        auto size=Format(li.files==1?L"%d file  ·  %s":L"%d files  ·  %s",li.files,FormatSize(li.bytes).c_str());
        b.Status(0xE8B7,L"Saved logs",L"",!logsReady_?L"Checking…":size+L"  ·  Up to three previous copies per log at 5 MiB each.",
                 {{L"Open folder",[open,dir=li.dir]{ open(dir); }},{L"Refresh",[this]{ ReadLogs(); PostRebuild(); }}}).enabled=idle;
        if (li.incomplete) b.Status(Block::DotWarn,L"Partial results",L"",L"Some files could not be checked. Counts may be incomplete.");
        b.Section(L"Crash reports");
        if (!logsReady_) b.Info(0xE7BA,L"Checking crash history…",L"");
        else if (!li.reports && !li.dumps) b.Info(0xE73E,L"No saved crash reports",L"If Pluto closes unexpectedly, look here for details.");
        else {
            auto folder=li.dir+L"\\crash";
            auto& crash=b.Status(Block::DotWarn,L"Latest crash",L"",li.summary.empty()?L"No readable text report.":li.summary,
                 {{L"Open folder",[open,folder]{ open(folder); }}});
            crash.enabled=idle;
            if (!li.original.empty()) b.Button(0xE72E,L"Original crash report",L"May contain the full path of the file you opened.",L"View original",[this]{
                report_.sensitive=true;
                report_.sections={{L"Original crash report",logInfo_.original}};
                Select(P_Logs);
            }).enabled=idle;
        }
        if (li.old || li.dumps || li.reports || !li.feedback.empty()) {
            b.Section(L"Clean up");
            if (!li.feedback.empty()) b.Para(li.feedback,true);
            if (li.old) b.Button(0xE74D,L"Old logs",Format(L"%s can be removed. Current logs are kept.",FormatSize(li.reclaimable).c_str()),L"Clear old logs",[this]{
                if (Confirm(Hwnd(),L"Clear old logs?",L"Remove previous copies and test logs. Current logs stay in place.",L"Clear old logs")) {
                    ReadLogs(support::Cleanup::Logs); PostRebuild();
                }
            }).enabled=idle;
            if (li.reports || li.dumps) b.Button(0xE74D,L"Crash files",Format(L"Saved text reports · %d    Memory dumps · %d",li.reports,li.dumps),L"Clear crash files",[this]{
                if (Confirm(Hwnd(),L"Clear crash files?",L"Remove saved Pluto crash reports and memory dumps. This cannot be undone.",L"Clear crash files")) {
                    ReadLogs(support::Cleanup::Crashes); PostRebuild();
                }
            }).enabled=idle;
        }
    }

    // The Pluto that is running is the installed one. Tests name another version to see the other cases.
    static std::wstring RunningVersion() {
        wchar_t v[32] = {};
        if (detail::AppWindowTestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_VERSION", v, _countof(v))) return v;
        return GLIMPSE_VERSION_WSTR;
    }
    void History(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsChangelog));
        const std::wstring running = RunningVersion();
        for (auto& e : Changelog()) {
            Block& c = b.TextCard(0, e.version, L"");
            c.bullets.assign(e.items.begin(), e.items.end());
            c.note = e.date;
            if (IsVersion(e, running)) c.status = L"Installed version";
        }
    }

    // ---------------------------------------------------------------- Storage
    using CacheAction=storage::CacheAction;
    storage::CacheInfo cache_;
    std::map<std::wstring,uint64_t> sizes_;
    bool sizing_=false, sized_=false, showProtected_=false;
    std::wstring storageResult_;

    static std::wstring LimitName(uint64_t bytes) {
        return bytes%(1ull<<30)==0 ? Format(L"%llu GB",bytes>>30) : Format(L"%llu MB",bytes>>20);
    }
    void StorageWork(CacheAction action=CacheAction::Inspect) {
        if (sizing_) return;
        sizing_=true;
        storageResult_.clear();
        auto post=UiPoster();
        bool details=showProtected_, test=detail::AppWindowTestMode();
        std::thread([this,post,details,test,action] {
            auto root=test?ExeDir()+Format(L"\\cache-fixtures-%lu",GetCurrentProcessId()):std::wstring{};
            if (test) CreateDirectoryW(root.c_str(),nullptr);
            auto store=test?storage::CacheStore(root,storage::Limit()):storage::Caches();
            auto info=store.Manage(action);
            if (action==CacheAction::Inspect && !info.unavailable && info.limit!=storage::Limit())
                info=(test?storage::CacheStore(root,storage::Limit()):storage::Caches()).Manage(CacheAction::ApplyLimit);
            std::map<std::wstring,uint64_t> sizes;
            if (details) for (const auto& item:storage::Items()) sizes[item.id]=storage::Size(item.id,root);
            post([this,info,sizes=std::move(sizes),action] {
                sizing_=false;
                if (CurrentPage()!=P_Store) return;
                cache_=info;
                sizes_=std::move(sizes);
                sized_=true;
                if (!info.unavailable && action!=CacheAction::Inspect) {
                    if (info.removed)
                        storageResult_=Format(L"Freed %s from %u %s.",FormatSize(info.freed).c_str(),
                                              info.removed,info.removed==1?L"file":L"files");
                    else if (action!=CacheAction::ApplyLimit) storageResult_=L"No files were removed.";
                    if (info.skipped) {
                        if (!storageResult_.empty()) storageResult_+=L" ";
                        storageResult_+=Format(L"Skipped %u %s in use or protected.",info.skipped,info.skipped==1?L"item":L"items");
                    }
                }
                Rebuild();
            });
        }).detach();
    }

    void ClearCache(CacheAction action,const std::wstring& title) {
        if (sizing_) return;
        auto bytes = action == CacheAction::ClearModels ? cache_.models :
                     action == CacheAction::ClearVideo ? cache_.video : cache_.Used();
        // Active previews may still be using some files when cleanup runs.
        auto message = L"Free up to " + FormatSize(bytes) +
                       L". Files in use, recovery data and recordings stay in place. The next preview may take longer.";
        if (!Confirm(Hwnd(), title.c_str(), message.c_str(), L"Clear")) return;
        StorageWork(action);
        PostRebuild();
    }

    void Storage(PageBuilder& b) {
        b.Title(msg::Get(msg::Id::SettingsStorage));
        if (!sized_) StorageWork();
        auto bytes=cache_.Used(), cap=storage::Limit();
        bool ready=sized_ && !sizing_ && !cache_.unavailable;
        bool full=ready && bytes>=cap, nearLimit=ready && bytes>=cap-cap/20;
        std::wstring limit=LimitName(cap);
        b.Para(L"One limit covers reusable 3D scenes, materials and video playback files. Clearing the cache keeps your edits and recordings.", true);
        if (!ready) {
            if (sizing_) b.Status(Block::DotPending,L"Checking storage…",L"",L"").progress=-1;
            else b.Status(Block::DotWarn,L"Cache unavailable",L"",L"Pluto couldn’t check the cache folders. New cache writes may be paused.",
                {{L"Retry",[this]{ StorageWork(CacheAction::ApplyLimit); PostRebuild(); }}});
        } else if (!bytes) {
            b.Status(Block::DotOk,L"0 bytes of "+limit+L" used",L"",L"The cache is empty.",
                {{L"Refresh",[this]{ StorageWork(); PostRebuild(); }}}).progress=0;
        } else {
            auto summary=FormatSize(bytes)+L" of "+limit+L" used";
            std::wstring message=full?L"Caching is paused. Close previews and refresh, or raise the limit.":
                nearLimit?L"Almost full. Pluto will clear older unused files at the limit.":
                L"Pluto keeps files that are still in use.";
            auto& meter=b.Status(nearLimit?Block::DotWarn:Block::DotOk,summary,L"",message,
                {{L"Refresh",[this]{ StorageWork(cache_.Used()>=storage::Limit()?CacheAction::ApplyLimit:CacheAction::Inspect); PostRebuild(); }},
                 {L"Clear all cache",[this]{ ClearCache(CacheAction::ClearAll,L"Clear all cache?"); }}});
            meter.progress=float(double(bytes)/cap);
        }
        static const int limits[]={256,512,1024,2048,5120,10240,20480};
        std::vector<int> mb(std::begin(limits),std::end(limits));
        int current=int(cap>>20);
        auto pos=std::lower_bound(mb.begin(),mb.end(),current);
        int sel=int(pos-mb.begin());
        if (pos==mb.end() || *pos!=current) mb.insert(pos,current);
        std::vector<std::wstring> choices;
        for (int n:mb) choices.push_back(LimitName(uint64_t(n)<<20)+(n==2048?L" (recommended)":L""));
        auto explain=L"Pluto alerts you at "+FormatSize(cap-cap/20)+L" (95%). At "+limit+
                     L", it removes the oldest unused files in batches until about 90% remains.";
        b.Dropdown(0xEDA2,L"Cache limit",explain,choices,sel,[this,mb](int i) {
            if (i<0 || size_t(i)>=mb.size() || sizing_) return;
            CfgSetInt(L"cache.limit_mb",mb[i]);
            StorageWork(CacheAction::ApplyLimit);
            Changed();
            PostRebuild();
        }).enabled=!sizing_;
        if (!storageResult_.empty()) b.Para(storageResult_);
        if (ready && bytes) {
            b.Section(L"Cache by activity");
            if (cache_.models) b.Button(0xF158,L"3D models",FormatSize(cache_.models)+L"  ·  Full scenes and compiled materials",
                L"Clear",[this]{ ClearCache(CacheAction::ClearModels,L"Clear the 3D cache?"); });
            if (cache_.video) b.Button(0xE714,L"Video playback",FormatSize(cache_.video)+L"  ·  Compiled video shaders and playback data",
                L"Clear",[this]{ ClearCache(CacheAction::ClearVideo,L"Clear the playback cache?"); });
        }
        b.Section(L"Outside the cache limit");
        b.Button(0xE72E,L"Working files and recovery",L"Working files, recovery copies, logs and crash reports are outside the limit. Clear all cache leaves them in place.",
            showProtected_?L"Hide details":L"Show details",[this] {
                showProtected_=!showProtected_;
                if (showProtected_) StorageWork();
                PostRebuild();
            }).enabled=!sizing_;
        if (showProtected_ && !sizing_) {
            for (const auto& i:storage::Items()) {
                auto n=sizes_[i.id];
                if (!n && !wcscmp(i.id,L"downloads")) continue;
                b.Info(i.icon,std::wstring(i.name)+L"  \u00b7  "+(n?FormatSize(n):L"Empty"),i.about);
            }
        }
        b.Link(0xE9F9,msg::Get(msg::Id::SettingsDiagnostics),L"Review reports and clear old logs or crash files.",[this]{ Select(P_Logs); });
    }

    struct HardwareSnapshot {
        HardwareInfo pc;
#ifdef GLIMPSE_WITH_MODEL
        model::AdapterQuality adapter;
        uint64_t pixels=0;
#endif
    } hardware_;
    bool showHardware_=false, hardwareBusy_=false;
    void ReadHardware() {
        // Repeated collapse/expand clicks share one pending device probe.
        if (hardwareBusy_) return;
        hardwareBusy_=true;
        auto post=UiPoster();
        std::thread([this,post] {
            HardwareSnapshot result;
            result.pc=DetectHardware();
#ifdef GLIMPSE_WITH_MODEL
            result.adapter=model::InspectAdapter();
            result.pixels=uint64_t(std::max(1,GetSystemMetrics(SM_CXSCREEN)))*std::max(1,GetSystemMetrics(SM_CYSCREEN));
#endif
            post([this,result=std::move(result)]() mutable {
                hardwareBusy_=false;
                if (!showHardware_ || CurrentPage()!=P_Perf) return;
                hardware_=std::move(result);
                Rebuild();
                if (auto* row=FindBlock(L"About this PC")) ScrollTo(row->y-12,ui::AnimationsEnabled());
            });
        }).detach();
    }

    void Hardware(PageBuilder& b) {
        if (hardwareBusy_) {
            b.Status(Block::DotPending,L"Checking this PC…",L"",L"").progress=-1;
            return;
        }
        const auto& h=hardware_.pc;
        b.Button(0xE72C,L"Current hardware",L"Read-only details. Refresh to check power, memory or display changes.",L"Refresh",
            [this]{ ReadHardware(); PostRebuild(); });
#ifdef GLIMPSE_WITH_MODEL
        auto& adapter=hardware_.adapter;
        std::wstring desc=L"Direct3D is unavailable. Check the graphics driver and refresh.";
        if (adapter.ready) {
            auto quality=Lower(L"model.quality",L"auto");
            auto limits=ModelLimitsFor(quality,adapter.software,adapter.vram,h.batterySaver,hardware_.pixels);
            int samples=adapter.Supported(limits.samples);
            int hz=h.displays.empty()?0:h.displays.front().hz;
            int cap=limits.fps;
            if (hz>1) cap=cap?std::min(cap,hz):hz;
            desc=adapter.software?L"CPU fallback":adapter.name.empty()?L"Graphics card":adapter.name;
            desc+=samples>1?Format(L"  ·  Up to %d× edge smoothing",samples):L"  ·  Edge smoothing off";
            desc+=cap?Format(L"  ·  Up to %d fps",cap):L"  ·  Follows display refresh";
            if (hz>1) desc+=L" on the main display";
            if (quality==L"auto" && samples>1) desc+=L". Pluto can turn smoothing off if a model draws slowly.";
            else if (adapter.software) desc+=L". CPU rendering limits quality and frame rate.";
            else if (h.batterySaver && quality!=L"high") desc+=L". Battery saver limits graphics use.";
            else if (samples<limits.samples) desc+=L". The graphics driver limits smoothing.";
        }
        b.Info(0xF158,L"Next 3D preview",desc);
#endif
        b.Info(0xE8B9,L"Image sequences",Format(L"Up to %d threads for PNG, JPEG and TIFF, and %d decoders for EXR and DPX.",
            SequenceThreads(true),SequenceThreads(false)));
        auto gb = [](uint64_t n) { return Format(n >= (10ull << 30) ? L"%.0f GB" : L"%.1f GB", double(n) / double(1ull << 30)); };
        b.TextCard(0xE950, L"Processor", h.cpu + Format(L"\n%d cores, %d threads", h.cores, h.threads));
        b.TextCard(0xE964, L"Memory", gb(h.ramTotal) + L" usable, " + gb(h.ramFree) + L" free now");
        for (auto& g : h.gpus) {
            if (g.software && h.gpus.size() > 1) continue;
            b.TextCard(0xF211, g.software ? L"Graphics (software only)" : L"Graphics",
                       g.name + (g.vram >= (512ull << 20) ? L"\n" + gb(g.vram) + L" of its own memory" : std::wstring(L"\nShares the main memory")));
        }
        for (auto& d : h.displays)
            b.TextCard(0xE7F4, d.primary ? L"Main display" : L"Display", (d.name.empty() ? L"" : d.name + L"\n") +
                       Format(L"%d \u00d7 %d at %d Hz, %d%% scale%s", d.w, d.h, d.hz, d.scalePercent, d.hdr ? L", HDR on" : L""));
        b.TextCard(ui::Icon::WindowsLogo, L"Windows", h.windows);
        std::wstring power=h.onBattery?L"On battery":h.battery?L"Plugged in":L"External power";
        b.Info(0xE83F,L"Power",power+(h.batterySaver?L"  ·  Battery saver on":L"  ·  Battery saver off"));
    }

    void About(PageBuilder& b) {
        const bool offer = !update::Now().version.empty();
        b.Title(msg::Get(msg::Id::SettingsAbout));
        b.Hero(L"Pluto", L"by Suraj-az", L"Instant previews for File Explorer", [] { detail::OpenUrl(links::kCoffee); });
        b.Section(L"Updates");
        Updates(b);
        b.Section(L"Help");
        b.Button(0xE82D, L"Guide", L"Shortcuts, supported file types, tips and troubleshooting", L"Open Guide", [] { OpenGuide(); }, !offer);
        b.Button(0xE82F, L"Welcome tour", L"How to preview a file, in three short steps", L"Start the tour", [] {
            if (detail::AppWindowTestMode()) detail::TestLog(L"settings: welcome tour");
            OpenWelcomeTour();
        });
        b.Section(L"Source code");
        b.Link(0xE943, L"Pluto on GitHub", L"Free and open source under the GNU General Public License v3.0",
               [] { detail::OpenUrl(links::kRepo); }, true).buttonText = links::kRepoText;
        Online(b.Button(0xEBE8, L"Report a problem", L"Opens a new issue on GitHub. Nothing is sent until you submit it.", L"New issue",
               [] { detail::OpenUrl(links::kNewIssue); }));
        b.Section(L"Troubleshooting");
        b.Link(0xEA86, L"Dependencies", L"Check that every part of Pluto is installed", [this] { Select(P_Deps); });
        b.Button(0xE8B7, L"Log folder", LogDir(), L"Open folder", [] { detail::OpenFolder(LogDir()); });
        b.Button(0xE7BA, L"Crash reports", LogDir() + L"\\crash", L"Open folder", [] { detail::OpenFolder(LogDir() + L"\\crash"); });
        b.Button(0xE70F, L"Settings file (advanced)", ConfigPath(), L"Open file", [] { detail::OpenSettingsFile(); });
        b.Button(0xE777, L"Reset all settings", L"Every setting goes back to its default", L"Reset", [this] { Reset(); });
        b.EvenButtons();
    }

    static void Online(Block& b) { b.buttonIcon = 0xE8A7; b.iconRight = true; }   // the button opens a web page

    bool listening_ = false;
    update::Step shownStep_ = update::Step::Idle;
    static std::wstring Arrived(const update::State& s) {
        auto mb = [](uint64_t n) { return (n + (1u << 19)) >> 20; };
        return Format(L"%llu of %llu MB", mb(s.done), mb(s.size));
    }
    void UpdateChanged() {
        const auto s = update::Now();
        SetNavDot(P_About, !s.version.empty());
        if (CurrentPage() != P_About) return;
        Block* b = s.step == update::Step::Downloading && shownStep_ == s.step ? FindBlock(L"Downloading Pluto " + s.version) : nullptr;
        if (!b) return PostRebuild();
        b->text = Arrived(s);      // in place: the page keeps its focus and a pressed button
        b->progress = s.size ? float(double(s.done) / double(s.size)) : 0.f;
        Relayout();
    }
    void Updates(PageBuilder& b) {
        using update::Step;
        const auto s = update::Now();
        const bool offer = !s.version.empty();
        const std::wstring last = update::LastCheck(), newer = L"Pluto " + s.version;
        const std::wstring page = offer ? std::wstring(links::kReleases) + L"/tag/v" + s.version : links::kReleases;
        shownStep_ = s.step;
        if (!update::Supported())
            Online(b.Button(0xE896, L"New versions", L"This build doesn\u2019t update itself. New versions are published on GitHub.", L"Releases",
                   [] { detail::OpenUrl(links::kReleases); }));
        else if (s.step == Step::Checking)
            b.Button(0xE895, L"Checking for updates\u2026", last, L"Check for updates", {}).enabled = false;
        else if (s.step == Step::Downloading)
            b.Button(0xE896, L"Downloading " + newer, Arrived(s), L"Cancel", [] { update::Cancel(); }).progress =
                s.size ? float(double(s.done) / double(s.size)) : 0.f;
        else if (s.step == Step::Installing)
            b.Info(0xE896, L"Installing " + newer, L"Pluto closes for a moment and opens again when it\u2019s done.").progress = -1.f;
        else if (!s.error.empty())
            b.Button(0xE783, s.updating ? L"Couldn\u2019t update Pluto" : L"Couldn\u2019t check for updates", s.error, L"Try again",
                     [again = s.updating && offer] { if (again) update::Install(); else update::Check(); });
        else if (offer && update::CanInstall())
            b.Button(0xE896, newer + L" is available", Format(L"%llu MB. Pluto closes for a moment and opens again when it\u2019s done.",
                     (s.size + (1u << 19)) >> 20), L"Update now", [] { update::Install(); }, true);
        else if (offer)
            Online(b.Button(0xE896, newer + L" is available", L"This copy wasn\u2019t installed with PlutoSetup. Download the new version from GitHub.",
                   L"Download", [page] { detail::OpenUrl(page); }, true));
        else
            b.Button(last.empty() ? 0xE895 : 0xE73E, last.empty() ? L"Look for a new version" : L"No update found at last check",
                     last.empty() ? L"Pluto hasn\u2019t checked yet" : last, L"Check for updates", [] { update::Check(); });
        b.Button(0xE946, L"Version " GLIMPSE_VERSION_WSTR, L"Currently running on this PC. Include this version in problem reports.", L"Copy version", [this] {
            if (CopyToClipboard(L"Pluto " GLIMPSE_VERSION_WSTR)) SetButtonLabel(FindBlock(L"Version " GLIMPSE_VERSION_WSTR), 0, L"Copied", 1500);
        }).buttonIcon = 0xE8C8;
        if (offer)   // this version's own list can't know it
            Online(b.Button(0xE81C, L"Changelog for " + s.version, L"Open the release notes on GitHub before updating.", L"Changelog", [page] { detail::OpenUrl(page); }));
        else
            b.Button(0xE81C, L"Changelog for " GLIMPSE_VERSION_WSTR, L"See what changed in each version", L"Changelog", [this] { Select(P_New); });
        if (update::Supported() && update::CanInstall())
            b.Toggle(0xE895, L"Check for updates automatically", L"Check GitHub once a day. You choose when to download and install.",
                     CfgBool(L"update.auto", true), [this](bool on) { CfgSetInt(L"update.auto", on); Changed(); });
    }

    void Reset() {
        if (!Confirm(Hwnd(), L"Reset all settings?", L"Every Pluto setting goes back to its default. Your files are not affected.",
                     L"Reset"))
            return;
        ConfigReset();
        detail::SyncAutostart(CfgBool(L"autostart", true));
        // The broker applies logging when it receives the settings change.
        // A Settings harness must never open or rotate the installed log.
        LogSetLevel(CfgInt(L"log_level", 1));
        LookChanged();
        PostRebuild();
    }
};

bool SettingsWin::OnCaptureKey(UINT vk, bool ctrl, bool shift, bool alt, bool down) {
    if (down && vk==VK_ESCAPE && CurrentPage()==P_Logs && (!report_.sections.empty() || preparing_)) {
        BackToLogs(); return true;
    }
    if (!confId_.empty()) {
        if (down && vk == VK_ESCAPE) { EndCapture(); Rebuild(); return true; }
        if (down && vk == VK_RETURN) { Replace(); return true; }
        return false;
    }
    if (capId_.empty()) return false;
    if (keys::IsModifierKey(vk)) {
        // Show what is held so far.
        std::wstring s;
        if (ctrl) s += L"Ctrl+";
        if (alt) s += L"Alt+";
        if (shift) s += L"Shift+";
        live_ = s.empty() ? std::wstring() : s + L"…";
        Rebuild();
        return true;
    }
    if (!down) return true;
    if (!ctrl && !shift && !alt && vk == VK_ESCAPE) { EndCapture(); Rebuild(); return true; }
    if (!ctrl && !shift && !alt && vk == VK_BACK) {
        std::wstring id = capId_;
        int slot = capSlot_;
        EndCapture();
        auto v = keys::Get(id);
        if (slot >= 0 && slot < (int)v.size()) { v.erase(v.begin() + slot); keys::Set(id, v); Changed(); }
        Rebuild();
        return true;
    }
    if (keys::KeyName(vk).empty()) return true;   // a key we can't name: ignore, keep waiting
    keys::Combo c;
    c.vk = vk; c.ctrl = ctrl; c.shift = shift; c.alt = alt;
    Commit(c);
    return true;
}

SettingsWin* g_settings = nullptr;

void SettingsWin::OnDestroyed() {
    update::Listen(nullptr);
    if (g_settings == this) g_settings = nullptr;
    delete this;
}

} // namespace

namespace detail {
AppWindow* SettingsWindow() { return g_settings; }
void OpenSettingsPage(int page) {
    if (!g_settings) g_settings = new SettingsWin();
    g_settings->Open(page);
}
} // namespace detail

bool CaptureConfettiShortcut(UINT vk) {
    return g_settings && g_settings->CaptureConfetti(vk);
}

void NotifySettingsSaveFailure(unsigned error, bool inBroker) {
    detail::ShowTrayNotice(L"Pluto could not save settings",Format(L"Windows error %u. %s",error,
        inBroker ? L"Check the settings file and use Retry in Settings." :
                   L"Check the settings file and retry the change in the originating window."),detail::kSetGeneral);
}
void NotifyDone(const std::wstring& title, const std::wstring& text) { detail::ShowTrayNotice(title, text, detail::kNoticeOnly); }
void RefreshSettingsWindow() {
    if (g_settings) g_settings->Rebuild();   // called from the broker's message loop, not from inside a page callback
}

void OpenSettings() {
    if (!g_settings) g_settings = new SettingsWin();
    g_settings->Open(-1);
}

} // namespace glimpse::tray
