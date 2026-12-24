// Pluto - the preview's quick actions: the "Quick actions" submenu of the right-click menu (the same entries as
// Pluto's menu in Explorer, core/quick_actions.h) and the actions a quick action asks for once the file is shown.
#include "host.h"
#include "keymap.h"
#include "config.h"
#include "ui/ui_action_search.h"
#include "menu.h"
#include "quick_actions.h"
#include "file_drag.h"
#include "util.h"

namespace glimpse {
namespace {
constexpr UINT kQuickBase = kMenuHostBase + 500;   // + index into qa::Actions()

// The files the quick actions work on: the whole grid (the Explorer selection) or the file shown.
qa::Selection SelectionOf(const std::vector<std::pair<std::wstring, bool>>& items) {
    qa::Selection s;
    for (auto& [path, dir] : items) {
        if (dir) s.Add(path.size() <= 3 ? qa::kDrive : qa::kFolder);
        else s.AddFile(path.c_str());
    }
    return s;
}

void AddNodes(Menu& m, const std::vector<qa::Node>& nodes) {
    for (auto& n : nodes) {
        if (n.separator) { m.Separator(); continue; }
        if (!n.act) { AddNodes(m.Sub(n.text), n.kids); continue; }
        size_t i = size_t(n.act - qa::Actions().data());
        m.Add(UINT(kQuickBase + i), n.text);
    }
}
} // namespace

void PreviewHost::RunWhenReady(const std::wstring& action) {
    Log(L"quick action in the preview: %s", action.c_str());
    if (action == L"info") { if (!infoOpen_) ToggleInfo(); return; }
    if (action == L"info.advanced") { RunAction(L"info.advanced", false); return; }
    pendingAction_ = action;
    pendingFor_ = CurrentPath();
    if (cur_ && cur_->IsReady()) RunPendingAction();
}

void PreviewHost::RunPendingAction() {
    if (pendingAction_.empty() || !cur_) return;
    std::wstring a = pendingAction_;
    pendingAction_.clear();
    if (pendingFor_ != CurrentPath()) return;   // its own file never became ready
    // A previewer action: its own key, as if the user pressed it (Alt bindings can't be sent this way; none are by default).
    auto combos = keys::Get(a);
    if (combos.empty()) { Log(L"quick action %s: no key bound", a.c_str()); return; }
    try { cur_->OnKey(combos[0].vk, combos[0].ctrl, combos[0].shift); } catch (...) {}
    if (scriptOut) scriptOut(L"quick action run: " + a);
}

std::vector<std::pair<std::wstring, bool>> PreviewHost::QuickItems() const {
    std::vector<std::pair<std::wstring, bool>> items;
    if (gridMode_) for (auto& c : grid_) items.push_back({c.path, c.dir});
    else if (!file_.path.empty()) items.push_back({file_.path, file_.isDir});
    if (!gridMode_ && (!file_.attrs || OnlineOnly(file_) || FallbackIssue() != PreviewIssue::None)) return {};
    return items;
}

void PreviewHost::AddQuickActions(Menu& m) {
    auto items = QuickItems();
    if (items.empty()) return;
    auto selection = SelectionOf(items);
    if (gridMode_ ? gridTypesPending_ : selectionPending_) selection.tooMany = true; // only universal actions until attributes arrive
    auto nodes = qa::BuildMenu(selection, false);
    bool any = false;
    for (auto& n : nodes) any |= !n.separator;
    if (!any) return;
    std::wstring title = gridMode_ ? Format(L"Quick actions (%zu files)", items.size()) : std::wstring(L"Quick actions");
    m.Add(kQuickBase - 1, L"Find a quick action…", keys::First(L"quick.search"));
    AddNodes(m.Sub(title), nodes);
}

bool PreviewHost::SearchQuickActions(const std::wstring* testQuery) {
    auto items = QuickItems();
    if (items.empty()) return false;
    auto selection = SelectionOf(items);
    selection.tooMany = gridMode_ ? gridTypesPending_ : selectionPending_;
    auto menu = qa::BuildMenu(selection, false);
    if (menu.empty()) return false;
    if (testMode_) {
        if (scriptOut && testQuery) {
            std::wstring matches = L"search results:";
            for (auto& id : ui::MatchingQuickActionIds(menu,*testQuery)) matches += L" " + id;
            scriptOut(matches);
        } else if (scriptOut) scriptOut(L"quick action search available");
        return true;
    }
    auto favorites = CfgStr(L"quick.favorites", L"");
    const auto before = favorites;
    int index = ui::FindQuickAction(hwnd_, menu, favorites);
    if (before != favorites) CfgSet(L"quick.favorites", favorites);
    if (index >= 0 && visible_ && items == QuickItems()) {
        selection.tooMany = gridMode_ ? gridTypesPending_ : selectionPending_;
        if (qa::Fits(qa::Actions()[index], selection)) RunQuickAction(kQuickBase + UINT(index));
    }
    return true;
}

bool PreviewHost::RunQuickAction(UINT id) {
    if (id == kQuickBase - 1) return SearchQuickActions();
    if (id < kQuickBase || id >= kQuickBase + qa::Actions().size()) return false;
    const qa::Action& a = qa::Actions()[id - kQuickBase];
    std::vector<std::wstring> files;
    if (gridMode_) for (auto& c : grid_) files.push_back(c.path);
    else if (!file_.path.empty()) files.push_back(file_.path);
    if (files.empty()) return true;
    if (scriptOut) scriptOut(Format(L"quick action: %s (%zu files)", a.id, files.size()));
    if (testMode_) return true;   // tests: report only
    // Results go beside the file, so a copy from inside an archive first gets a place of its own.
    if (!gridMode_ && filedrag::InnerCopy(files[0]) && !SaveInnerCopy(files[0])) return true;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = qa::QuoteArg(exe) + L" --job " + a.id;
    for (auto& f : files) cmd += L" " + qa::QuoteArg(f);
    if (cmd.size() > 30000) { SetStatusNote(L"Too many files for one quick action. Select fewer files."); return true; }
    if (a.run == qa::Run::Edit) {   // an editor takes over, like Quick Edit
        handingOff_ = true;
        Hide();
        handingOff_ = false;
    }
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        Log(L"quick action %s: couldn't start Pluto (%lu)", a.id, GetLastError());
        SetStatusNote(L"Couldn't start the quick action");
    }
    return true;
}

} // namespace glimpse
