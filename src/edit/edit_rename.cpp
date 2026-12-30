// Pluto - Quick Edit: batch rename (edit.folder). "Edit" on a folder preview opens this editor for the
// folder's contents: find & replace (plain or regular expression, match case), a name pattern with a counter
// ("Trip_###", "* (copy)", "{date} *"), new extension, letter case, which items take part (files / folders,
// per-item checkboxes). The list shows every original name next to its new name live; conflicts (duplicates,
// invalid characters, an existing name) are red and block Apply.
//
// Apply (the Save button) renames in two phases (each item to a unique temporary name, then to its final name)
// so swaps and chains like a->b, b->c work; a failure half-way rolls everything back. "Undo rename" reverses
// the last Apply the same way. Settings edits are ordinary undo steps; the folder itself is never rewritten.
#include "ui/strings.h"
#include "edit/edit_doc.h"
#include <shlwapi.h>
#include <dpapi.h>
#pragma comment(lib, "crypt32.lib")
#include <algorithm>
#include <map>
#include <regex>
#include <set>

namespace glimpse::edit {
namespace {
using doc::TextField;

struct Item {
    std::wstring name;            // original file name
    bool dir = false;
    FILETIME modified{}, created{};
    uint64_t size = 0;
    bool include = true;          // checkbox
    // computed
    std::wstring newName;
    bool changed = false;
    std::wstring problem;         // non-empty = conflict / invalid (blocks Apply)
};

struct Opts {
    std::wstring find, replace, pattern, ext;
    bool matchCase = false, regex = false, files = true, folders = false;
    int letterCase = 0;           // 0 unchanged, 1 lower, 2 UPPER, 3 Title Case, 4 Sentence case
    int order = 0;                // numbering order: 0 name, 1 date modified, 2 date created, 3 size
    int start = 1, digits = 0;    // counter start; minimum digits (0 = as many as # in the pattern)
    bool operator==(const Opts& o) const {
        return find == o.find && replace == o.replace && pattern == o.pattern && ext == o.ext && matchCase == o.matchCase &&
               regex == o.regex && files == o.files && folders == o.folders && letterCase == o.letterCase && order == o.order &&
               start == o.start && digits == o.digits;
    }
};

constexpr float kFormH = 124.f, kRowH = 28.f, kHeadH = 30.f, kPad = ui::Tok::S4, kCheckW = 36.f;

bool BadChar(wchar_t c) { return c < 32 || wcschr(L"\\/:*?\"<>|", c) != nullptr; }

std::wstring Lower(std::wstring s) { CharLowerBuffW(s.data(), (DWORD)s.size()); return s; }
std::wstring Upper(std::wstring s) { CharUpperBuffW(s.data(), (DWORD)s.size()); return s; }

std::wstring TitleCase(const std::wstring& s, bool sentence) {
    std::wstring o = Lower(s);
    bool start = true;
    for (auto& c : o) {
        if (start && IsCharAlphaW(c)) { CharUpperBuffW(&c, 1); start = false; continue; }
        if (!sentence && (c == L' ' || c == L'_' || c == L'-' || c == L'.' || c == L'(' || c == L'[')) start = true;
        else if (IsCharAlphaNumericW(c)) start = false;
    }
    return o;
}

// Image sequences and photo dumps run into thousands of files; every item in a batch keeps one handle open.
constexpr size_t kFolderLimit = 100000, kBatchLimit = 20000;
constexpr wchar_t kReport[] = L".pluto-rename-recovery.txt";
bool InternalName(const std::wstring& name) {
    return !_wcsicmp(name.c_str(), kReport) || !_wcsnicmp(name.c_str(), L".pluto-rn-", 10);
}

bool DeviceName(const std::wstring& name) {
    std::wstring stem = Upper(name.substr(0, name.find(L'.')));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        stem == L"CONIN$" || stem == L"CONOUT$") return true;
    return stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
           wcschr(L"123456789¹²³", stem[3]) != nullptr;
}

#include "edit_rename_recovery.h"

// Evaluates a snapshot only. Never touches the window, opens files or
// mutates the source folder. The UI decides whether this revision still applies.
struct RenamePreview {
    std::shared_ptr<const std::vector<Item>> source;
    std::shared_ptr<const std::set<std::wstring>> hidden;
    std::vector<bool> included;
    std::wstring parent, regexError_;
    Opts o_;
    std::atomic_bool obsolete{false};
    std::vector<Item> items_;
    int changes_ = 0, conflicts_ = 0;

    bool Calculate(Job& job) {
        auto cancel = [&] { return obsolete.load(std::memory_order_relaxed) || job.Cancelled(); };
        items_.reserve(source->size());
        for (size_t i = 0; i < source->size(); ++i) {
            if (cancel()) return false;
            items_.push_back((*source)[i]);
            if (i < included.size()) items_.back().include = included[i];
        }
        regexError_.clear();
        std::wregex re;
        bool useRe = o_.regex && !o_.find.empty();
        if (useRe) {
            try {
                re = std::wregex(o_.find, o_.matchCase ? std::regex::ECMAScript : (std::regex::ECMAScript | std::regex::icase));
            } catch (const std::regex_error&) { regexError_ = L"The regular expression isn't valid"; return false; }
        }
        // numbering order
        std::vector<size_t> order;
        for (size_t i = 0; i < items_.size(); ++i) if (Participates(items_[i])) order.push_back(i);
        auto ft = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        if (o_.order == 1) std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ft(items_[a].modified) < ft(items_[b].modified); });
        if (o_.order == 2) std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ft(items_[a].created) < ft(items_[b].created); });
        if (o_.order == 3) std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return items_[a].size < items_[b].size; });
        if (cancel()) return false;
        for (auto& it : items_) it.newName = it.name;
        int counter = o_.start;
        for (size_t idx : order) {
            if (cancel()) return false;
            Item& it = items_[idx];
            std::wstring stem = it.name, ext;
            size_t dot = it.dir ? std::wstring::npos : it.name.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0) { stem = it.name.substr(0, dot); ext = it.name.substr(dot + 1); }
            // 1) find & replace on the name without its extension
            if (!o_.find.empty()) {
                if (useRe) {
                    try { stem = std::regex_replace(stem, re, o_.replace); } catch (const std::regex_error&) { regexError_ = L"The regular expression failed"; return false; }
                } else {
                    stem = ReplaceAll(stem, o_.find, o_.replace, o_.matchCase);
                }
            }
            // 2) pattern: * = the name so far, ### = counter, {date} {parent}
            if (!o_.pattern.empty()) stem = ApplyPattern(o_.pattern, stem, counter, it);
            ++counter;
            // 3) letter case
            switch (o_.letterCase) {
            case 1: stem = Lower(stem); break;
            case 2: stem = Upper(stem); break;
            case 3: stem = TitleCase(stem, false); break;
            case 4: stem = TitleCase(stem, true); break;
            default: break;
            }
            // 4) extension
            if (!it.dir && !o_.ext.empty()) {
                ext = o_.ext;
                while (!ext.empty() && ext[0] == L'.') ext.erase(0, 1);
            }
            // An expanding pattern can be vastly larger than a file name.
            // Keep only enough to display the error, never an applicable truncation.
            if (stem.size() > 256) stem.resize(256);
            it.newName = ext.empty() ? stem : stem + L"." + ext;
            it.changed = it.newName != it.name;
        }
        // conflicts: invalid names, two items ending with the same name, a name taken by an item that keeps it
        std::map<std::wstring, int> count;
        for (auto& it : items_) {
            if (cancel()) return false;
            count[Lower(it.newName)]++;
        }
        conflicts_ = changes_ = 0;
        for (auto& it : items_) {
            if (cancel()) return false;
            if (!it.changed) continue;
            ++changes_;
            const std::wstring& n = it.newName;
            if (n.empty() || n == L"." || n == L"..") it.problem = L"empty name";
            else if (std::any_of(n.begin(), n.end(), BadChar)) it.problem = L"invalid character (\\ / : * ? \" < > |)";
            else if (n.back() == L' ' || n.back() == L'.') it.problem = L"ends with a space or dot";
            else if (DeviceName(n)) it.problem = L"reserved Windows device name";
            else if (InternalName(n)) it.problem = L"reserved for rename recovery";
            else if (n.size() > 255) it.problem = L"name too long";
            else if (hidden->contains(Lower(n))) it.problem = L"name taken by a hidden or system item";
            else if (count[Lower(n)] > 1) it.problem = L"duplicate name";
            if (!it.problem.empty()) ++conflicts_;
        }
        return !cancel();
    }

    bool Participates(const Item& it) const { return it.include && (it.dir ? o_.folders : o_.files); }

    static std::wstring ReplaceAll(const std::wstring& s, const std::wstring& f, const std::wstring& r, bool matchCase) {
        if (f.empty()) return s;
        std::wstring hay = matchCase ? s : Lower(s), needle = matchCase ? f : Lower(f), out;
        size_t pos = 0;
        for (;;) {
            size_t m = hay.find(needle, pos);
            if (m == std::wstring::npos) break;
            out.append(s, pos, m - pos);
            out += r;
            pos = m + f.size();
        }
        out.append(s, pos, std::wstring::npos);
        return out;
    }

    std::wstring ApplyPattern(const std::wstring& pat, const std::wstring& name, int counter, const Item& it) const {
        std::wstring out;
        for (size_t i = 0; i < pat.size();) {
            if (out.size() > 255) break;
            wchar_t c = pat[i];
            if (c == L'*') { out += name; ++i; continue; }
            if (c == L'#') {
                size_t j = i;
                while (j < pat.size() && pat[j] == L'#') ++j;
                int width = std::max<int>((int)(j - i), o_.digits);
                std::wstring num = std::to_wstring(counter);
                if ((int)num.size() < width) num.insert(0, width - num.size(), L'0');
                out += num;
                i = j;
                continue;
            }
            if (c == L'{') {
                size_t e = pat.find(L'}', i);
                if (e != std::wstring::npos) {
                    std::wstring tok = Lower(pat.substr(i + 1, e - i - 1));
                    if (tok == L"date" || tok == L"time") {
                        SYSTEMTIME st{}, lt{};
                        FileTimeToSystemTime(&it.modified, &st);
                        SystemTimeToTzSpecificLocalTime(nullptr, &st, &lt);
                        out += tok == L"date" ? Format(L"%04u-%02u-%02u", lt.wYear, lt.wMonth, lt.wDay)
                                              : Format(L"%02u%02u%02u", lt.wHour, lt.wMinute, lt.wSecond);
                        i = e + 1;
                        continue;
                    }
                    if (tok == L"parent") { out += parent; i = e + 1; continue; }
                    if (tok == L"name") { out += name; i = e + 1; continue; }
                }
            }
            out += c;
            ++i;
        }
        return out;
    }

};

class RenameEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Folder; }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        fields_[0].maxLen = fields_[1].maxLen = fields_[2].maxLen = 255;
        fields_[3].maxLen = 32;
        Load(true);
        return true;
    }

    void Load(bool first) {
        loaded_ = false;
        Focus(-1);
        loadError_.clear();
        recovery_.reset();
        if (!first) RebuildPanel();
        auto review = std::make_shared<RenameRecovery>();
        auto history = std::make_shared<Map>();
        auto items = std::make_shared<std::vector<Item>>();
        auto hidden = std::make_shared<std::set<std::wstring>>();
        std::wstring dir = Path();
        RunJob(L"Reading the folder", [items, hidden, dir, review, history, first, test=TestMode()](Job& job, std::wstring& e) {
                std::wstring base = dir;
                if (base.back() != L'\\') base.push_back(L'\\');
                if (GetFileAttributesW((base + kReport).c_str()) != INVALID_FILE_ATTRIBUTES) {
                    RenameRecovery::Locks locks;
                    return review->Inspect(base, locks, job, e);
                }
                if (GetLastError() != ERROR_FILE_NOT_FOUND) {
                    e = L"Could not check the folder for an earlier rename.";
                    return false;
                }
                if (first) *history = HistoryStore(test).Read(base);
                size_t scanned = 0;
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (h == INVALID_HANDLE_VALUE) { e = L"can't read the folder"; return false; }
                do {
                    if (fd.cFileName[0] == L'.' && (!fd.cFileName[1] || (fd.cFileName[1] == L'.' && !fd.cFileName[2]))) continue;
                    if (job.Cancelled() || ++scanned > kFolderLimit) {
                        e = job.Cancelled() ? L"Cancelled" : L"Batch rename supports folders with up to 100,000 entries.";
                        FindClose(h); return false;
                    }
                    if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
                        hidden->insert(Lower(fd.cFileName));
                        continue;
                    }
                    Item it;
                    it.name = fd.cFileName;
                    it.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    it.modified = fd.ftLastWriteTime;
                    it.created = fd.ftCreationTime;
                    it.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    items->push_back(std::move(it));
                } while (FindNextFileW(h, &fd));
                DWORD end = GetLastError();
                if (end != ERROR_NO_MORE_FILES) { FindClose(h); e = SysErrorText(end); return false; }
                FindClose(h);
                std::sort(items->begin(), items->end(), [](const Item& a, const Item& b) {
                    if (a.dir != b.dir) return a.dir;
                    return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
                });
                return true;
            },
            [this, items, hidden, first, review, history](bool ok, bool, const std::wstring& e) {
                if (!ok) Note(L"Couldn't read " + FileName() + L": " + e, true);
                loadError_ = ok ? L"" : e;
                items_.clear();
                visible_.clear();
                source_ = items;
                hidden_ = hidden;
                selected_ = SIZE_MAX;
                filter_ = 0;
                regexError_.clear();
                if (ok && !review->rows.empty()) recovery_ = review;
                reviewRow_ = 0;
                reviewScroll_ = 0;
                loaded_ = ok && !recovery_;
                if (loaded_ && first && !history->empty()) {
                    last_ = std::move(*history);
                    remembered_ = true;
                }
                scroll_ = 0;
                Recompute();
                RebuildPanel();
                if (first) ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
    }

    bool Participates(const Item& it) const { return it.include && (it.dir ? o_.folders : o_.files); }

    // At most one worker and one requested revision. Further typing just
    // invalidates its snapshot. No unbounded queue of full folder copies.
    void Recompute() {
        if (!loaded_) return;
        ++revision_;
        if (pending_) {
            pending_->obsolete.store(true, std::memory_order_relaxed);
            return;
        }
        LaunchPreview();
    }
    void LaunchPreview() {
        auto plan = std::make_shared<RenamePreview>();
        plan->source = source_;
        plan->hidden = hidden_;
        plan->parent = NameOf(Path());
        plan->o_ = o_;
        plan->included.reserve(items_.size());
        for (auto& it : items_) plan->included.push_back(it.include);
        pending_ = plan;
        RunJob(L"Checking names", [plan](Job& job, std::wstring& e) {
                bool ok = plan->Calculate(job);
                if (!ok) e = plan->regexError_;
                return ok;
            }, [this, plan, rev = revision_](bool ok, bool cancelled, const std::wstring& e) {
                pending_.reset();
                if (cancelled || !loaded_) { RebuildPanel(); Invalidate(); return; }
                if (rev != revision_) { LaunchPreview(); return; }
                if (!ok) {
                    regexError_ = e.empty() ? L"Unable to check names. Change the rules to try again." : e;
                    conflicts_ = changes_ = 0;
                } else {
                    items_ = std::move(plan->items_);
                    regexError_.clear();
                    changes_ = plan->changes_;
                    conflicts_ = plan->conflicts_;
                    displayed_ = rev;
                }
                UpdateRows();
            }, JobFlags::Quiet);
    }
    bool Current() const { return loaded_ && !pending_ && displayed_ == revision_ && regexError_.empty(); }
    void UpdateRows() {
        visible_.clear();
        hover_ = SIZE_MAX;
        for (size_t i = 0; i < items_.size(); ++i) {
            const auto& it = items_[i];
            if (!filter_ || (Current() && (filter_ == 1 ? it.changed : !it.problem.empty())))
                visible_.push_back(i);
        }
        if (!std::binary_search(visible_.begin(), visible_.end(), selected_)) selected_ = SIZE_MAX;
        ClampScroll();
        RebuildPanel(); Invalidate();
    }
    void ShowRow(size_t pos) {
        if (pos >= visible_.size()) return;
        selected_ = visible_[pos];
        float height = std::max(kRowH, viewH_ - listTop_);
        if (pos * kRowH < scroll_) scroll_ = pos * kRowH;
        else if ((pos + 1) * kRowH > scroll_ + height) scroll_ = (pos + 1) * kRowH - height;
        Focus(-1);
        ClampScroll(); Invalidate();
    }
    void NextConflict() {
        if (!Current() || !conflicts_ || visible_.empty()) return;
        auto first = std::upper_bound(visible_.begin(), visible_.end(), selected_) - visible_.begin();
        for (size_t i = 0; i < visible_.size(); ++i) {
            auto pos = (first + i) % visible_.size();
            if (!items_[visible_[pos]].problem.empty()) { ShowRow(pos); return; }
        }
    }

    // ------------------------------------------------------------------ edits (undoable)
    void Change(const std::wstring& label, const std::function<void(Opts&)>& f, const std::wstring& mergeKey = {}) {
        Opts before = o_;
        f(o_);
        if (o_ == before) return;
        Opts after = o_;
        Recompute();
        PushUndo(label, [this, before] { o_ = before; SyncFields(); Recompute(); },
                 [this, after] { o_ = after; SyncFields(); Recompute(); }, mergeKey);
        RebuildPanel();
        Invalidate();
    }
    void SyncFields() {
        std::wstring* v[4] = {&o_.find, &o_.replace, &o_.pattern, &o_.ext};
        for (int i = 0; i < 4; ++i) if (fields_[i].text != *v[i]) fields_[i].Set(*v[i]);
    }
    void FieldChanged(int i) {
        static const wchar_t* labels[4] = {L"Find", L"Replace", L"Pattern", L"Extension"};
        std::wstring t = fields_[i].text;
        Change(labels[i], [i, t](Opts& o) { std::wstring* v[4] = {&o.find, &o.replace, &o.pattern, &o.ext}; *v[i] = t; },
               L"field" + std::to_wstring(i));
    }
    void ToggleItem(size_t i) {
        if (i >= items_.size()) return;
        bool now = !items_[i].include;
        items_[i].include = now;
        Recompute();
        PushUndo(now ? L"Include item" : L"Exclude item",
                 [this, i, now] { if (i < items_.size()) items_[i].include = !now; Recompute(); },
                 [this, i, now] { if (i < items_.size()) items_[i].include = now; Recompute(); });
        RebuildPanel();
        Invalidate();
    }
    void SetAll(int mode) {   // 0 none, 1 all, 2 invert
        std::vector<bool> before, after;
        for (auto& it : items_) before.push_back(it.include);
        for (auto& it : items_) it.include = mode == 2 ? !it.include : mode == 1;
        for (auto& it : items_) after.push_back(it.include);
        if (before == after) return;
        Recompute();
        auto apply = [this](const std::vector<bool>& v) { for (size_t i = 0; i < items_.size() && i < v.size(); ++i) items_[i].include = v[i]; Recompute(); };
        PushUndo(L"Selection", [apply, before] { apply(before); }, [apply, after] { apply(after); });
        RebuildPanel();
        Invalidate();
    }

    // ------------------------------------------------------------------ panel
    std::wstring PanelTitle() override { return L"Batch rename"; }
    void BuildPanel(Panel& p) override {
        if (recovery_) { RecoveryPanel(p); return; }
        if (!loaded_) {
            if (!loadError_.empty()) {
                p.Label(loadError_);
                p.Buttons({{0, L"Check again", [this] { if (!JobRunning()) Load(false); }}});
            }
            return;
        }
        p.Section(L"Review changes");
        if (pending_) p.Label(L"Checking names…");
        else if (!regexError_.empty()) p.Label(regexError_, false);
        else if (Current()) {
            p.Readouts({{L"Shown", Format(L"%zu / %zu", visible_.size(), items_.size())},
                        {L"To rename", std::to_wstring(changes_)}, {L"Conflicts", std::to_wstring(conflicts_)}});
            if (changes_ > int(kBatchLimit)) p.Label(L"Select up to 20,000 items per batch.", false);
            if (conflicts_) p.Label(L"Resolve conflicts before applying changes.", false);
        }
        p.Dropdown(L"Show", {L"All items", L"Changed only", L"Conflicts only"}, filter_,
                   [this](int mode) {
                       filter_ = mode;
                       scroll_ = 0;
                       selected_ = SIZE_MAX;
                       UpdateRows();
                   });
        p.Buttons({{0, L"Next conflict", [this] { NextConflict(); }, false, Current() && conflicts_ > 0}});
        if (filter_) p.Label(L"Apply includes changed items hidden by this filter.", false);
        p.Section(L"Find and replace");
        p.Toggle(L"Match case", o_.matchCase, [this](bool on) { Change(L"Match case", [on](Opts& o) { o.matchCase = on; }); });
        p.Toggle(L"Regular expression", o_.regex, [this](bool on) { Change(L"Regular expression", [on](Opts& o) { o.regex = on; }); });
        p.Dropdown(L"Letter case", {L"Unchanged", L"lower case", L"UPPER CASE", L"Title Case", L"Sentence case"}, o_.letterCase,
                   [this](int i) { Change(L"Letter case", [i](Opts& o) { o.letterCase = i; }); });
        p.Section(L"Name pattern and numbering");
        p.Label(L"Use * for the name and # for a number. You can also use {date}, {time} and {parent}.");
        p.Dropdown(L"Order", {L"Name", L"Date modified", L"Date created", L"Size"}, o_.order,
                   [this](int i) { Change(L"Numbering order", [i](Opts& o) { o.order = i; }); });
        p.Numbers({{L"Start at", double(o_.start), 0, 999999, 0, L"", [this](double v) { Change(L"Counter start", [v](Opts& o) { o.start = (int)v; }); }},
                   {L"Digits", double(o_.digits), 0, 9, 0, L"", [this](double v) { Change(L"Counter digits", [v](Opts& o) { o.digits = (int)v; }); }}});
        p.Section(L"Items");
        p.Toggle(L"Rename files", o_.files, [this](bool on) { Change(L"Files", [on](Opts& o) { o.files = on; }); });
        p.Toggle(L"Rename folders", o_.folders, [this](bool on) { Change(L"Folders", [on](Opts& o) { o.folders = on; }); });
        p.Buttons({{0, L"All", [this] { SetAll(1); }}, {0, L"None", [this] { SetAll(0); }}, {0, L"Invert", [this] { SetAll(2); }}});
        p.Label(L"Use the arrow keys to move and Space to include or exclude a row.");
        p.Section(msg::Get(msg::Id::RenameUndoTitle));
        p.Toggle(msg::Get(msg::Id::RenameKeep), keepUndo_, [this](bool on) { keepUndo_ = on; RebuildPanel(); });
        p.Label(msg::Get(msg::Id::RenameExplanation));
        if (!last_.empty()) {
            p.Section(L"Last rename");
            resultRow_ = std::min(resultRow_, last_.size() - 1);
            p.Numbers({{L"Result", double(resultRow_ + 1), 1, double(last_.size()), 0, L"",
                        [this](double n) { resultRow_ = size_t(n - 1); RebuildPanel(); }}});
            p.Label(L"From · " + NameOf(last_[resultRow_].first));
            p.Label(L"To · " + NameOf(last_[resultRow_].second));
            p.Buttons({{ui::Icon::Undo, msg::Count(msg::Id::RenameUndo, last_.size()), [this] { UndoRename(); }}});
            if (remembered_) p.Buttons({{0, msg::Get(msg::Id::RenameForget), [this] { ForgetRename(); }}});
        }
    }

    // ------------------------------------------------------------------ canvas
    D2D1_RECT_F FieldRect(int i) const {
        float w = (viewW_ - kPad * 3) / 2;
        float x = kPad + (i % 2) * (w + kPad);
        float y = 34.f + (i / 2) * 62.f;
        return D2D1::RectF(x, y, x + w, y + 32.f);
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (recovery_) { DrawRecovery(dc, rc); return; }
        if (!loaded_) return;
        const Theme& th = GetTheme();
        viewW_ = rc.right;
        viewH_ = rc.bottom;
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        static const wchar_t* labels[4] = {L"Find", L"Replace with", L"Name pattern", L"New extension"};
        static const wchar_t* holders[4] = {L"text to find", L"Leave empty to remove matches", L"Example: Trip_###", L"Keep current extension"};
        for (int i = 0; i < 4; ++i) {
            D2D1_RECT_F r = FieldRect(i);
            p.Text(labels[i], D2D1::RectF(r.left, r.top - 21, r.right, r.top - 2), ui::Tok::Caption, th.textDim);
            fields_[i].Draw(p, dc, DWrite(), r, holders[i]);
        }
        // list
        float top = kFormH + 20.f;
        float colW = (viewW_ - kCheckW - kPad * 2) / 2;
        float x0 = kPad + kCheckW, x1 = x0 + colW;
        p.Text(L"Original name", D2D1::RectF(x0, top, x1, top + kHeadH), 12.f, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(L"New name", D2D1::RectF(x1, top, viewW_ - kPad, top + kHeadH), 12.f, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.FillRound(D2D1::RectF(kPad, top + kHeadH - 1, viewW_ - kPad, top + kHeadH), 0, th.border);
        listTop_ = top + kHeadH;
        ClampScroll();
        dc->PushAxisAlignedClip(D2D1::RectF(0, listTop_, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        size_t first = (size_t)(scroll_ / kRowH);
        float y = listTop_ - std::fmod(scroll_, kRowH);
        D2D1_COLOR_F red = th.critical;
        for (size_t i = first; i < visible_.size() && y < viewH_; ++i, y += kRowH) {
            const Item& it = items_[visible_[i]];
            bool part = Participates(it);
            if (i == hover_ || visible_[i] == selected_) p.ListRow(D2D1::RectF(kPad, y + 1, viewW_ - kPad, y + kRowH - 1), true);
            // checkbox
            ui::Checkbox cb;
            cb.rect = D2D1::RectF(kPad + 6, y, kPad + 6 + ui::Tok::CheckBox, y + kRowH);
            cb.checked = it.include;
            cb.hover = i == hover_;
            p.Checkbox(cb);
            D2D1_COLOR_F nameCol = part ? th.text : th.textDim;
            float tx = x0;
            if (it.dir) { p.Glyph(ui::Icon::Folder, D2D1::RectF(x0, y, x0 + 20, y + kRowH), ui::Tok::Icon, ui::FolderColor()); tx += 24; }
            p.Text(it.name, D2D1::RectF(tx, y, x1 - 8, y + kRowH), ui::Tok::Body, nameCol);
            if (!Current()) {
                p.Text(pending_ ? L"Checking…" : L"Preview unavailable", D2D1::RectF(x1, y, viewW_ - kPad, y + kRowH),
                       ui::Tok::Caption, th.textDim);
            } else if (part && it.changed) {
                D2D1_COLOR_F c = it.problem.empty() ? th.accent : red;
                std::wstring nn = it.problem.empty() ? it.newName : L"! " + it.problem + L" · " + it.newName;
                p.Text(nn, D2D1::RectF(x1, y, viewW_ - kPad, y + kRowH), ui::Tok::Body, c, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            } else {
                p.Text(part ? L"(unchanged)" : L"(left out)", D2D1::RectF(x1, y, viewW_ - kPad, y + kRowH), 12.f, th.textDim);
            }
        }
        dc->PopAxisAlignedClip();
        if (float view = viewH_ - listTop_, content = visible_.size() * kRowH; view > 0 && content > view + 1) {
            float h = std::max(28.f, view * view / content), t = listTop_ + (view - h) * scroll_ / (content - view);
            p.ScrollThumb({viewW_ - 12, t + 2, viewW_, t + h - 2}, false);
        }
        if (visible_.empty()) p.Text(pending_ ? L"Checking names…" : !Current() ? L"Check the rules in the panel." :
                                      items_.empty() ? L"This folder is empty" : L"No items match this filter.", D2D1::RectF(0, listTop_ + 20, viewW_, listTop_ + 50), ui::Tok::Body, th.textDim, 1);
    }

    void ClampScroll() {
        float maxS = std::max(0.f, visible_.size() * kRowH - (viewH_ - listTop_));
        scroll_ = std::clamp(scroll_, 0.f, maxS);
    }

    int FieldAt(D2D1_POINT_2F pt) const {
        for (int i = 0; i < 4; ++i) if (ui::InRect(FieldRect(i), pt)) return i;
        return -1;
    }
    void Focus(int i) {
        for (int k = 0; k < 4; ++k) fields_[k].focused = k == i;
        focus_ = i;
        Invalidate();
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (recovery_) return ReviewMouse(msg, pt, wp);
        if (!loaded_) return false;
        if (msg == WM_MOUSEWHEEL) {
            scroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * kRowH * 3;
            ClampScroll();
            Invalidate();
            return true;
        }
        if (msg == WM_LBUTTONDOWN) {
            int f = FieldAt(pt);
            if (f >= 0) { Focus(f); fields_[f].MouseAt(pt, true, (wp & MK_SHIFT) != 0); dragField_ = f; return true; }
            Focus(-1);
            if (pt.y >= listTop_) {
                size_t i = (size_t)((pt.y - listTop_ + scroll_) / kRowH);
                if (i < visible_.size()) { selected_ = visible_[i]; ToggleItem(selected_); }
            }
            return true;
        }
        if (msg == WM_MOUSEMOVE) {
            if (dragField_ >= 0 && (wp & MK_LBUTTON)) { fields_[dragField_].MouseAt(pt, false, true); Invalidate(); return true; }
            size_t h = pt.y >= listTop_ ? (size_t)((pt.y - listTop_ + scroll_) / kRowH) : SIZE_MAX;
            if (h >= visible_.size()) h = SIZE_MAX;
            if (h != hover_) { hover_ = h; Invalidate(); }
            return true;
        }
        if (msg == WM_LBUTTONUP) { dragField_ = -1; return true; }
        if (msg == WM_MOUSELEAVE) { hover_ = SIZE_MAX; Invalidate(); }
        return false;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        static HCURSOR beam = LoadCursorW(nullptr, IDC_IBEAM), hand = LoadCursorW(nullptr, IDC_HAND);
        if (recovery_) return pt.y >= kReviewTop ? hand : nullptr;
        if (!loaded_) return nullptr;
        if (FieldAt(pt) >= 0) return beam;
        if (pt.y >= listTop_) return hand;
        return nullptr;
    }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (recovery_) return !ctrl && !shift && ReviewKey(vk);
        if (!loaded_) return false;
        if (focus_ < 0) {
            if (vk == VK_TAB) { Focus(shift ? 3 : 0); return true; }
            if (ctrl || shift || visible_.empty()) return false;
            auto pos = std::lower_bound(visible_.begin(), visible_.end(), selected_) - visible_.begin();
            size_t last = visible_.size() - 1;
            switch (vk) {
            case VK_HOME: ShowRow(0); return true;
            case VK_END: ShowRow(last); return true;
            case VK_UP: ShowRow(pos ? pos - 1 : 0); return true;
            case VK_DOWN: ShowRow(selected_ == SIZE_MAX ? 0 : std::min(last, size_t(pos + 1))); return true;
            case VK_SPACE: if (selected_ < items_.size()) ToggleItem(selected_); return true;
            }
            return false;
        }
        if (vk == VK_TAB) {
            int next = focus_ + (shift ? -1 : 1);
            if (next < 0 || next > 3) {
                Focus(-1);
                if (selected_ == SIZE_MAX) ShowRow(0);
            } else { Focus(next); fields_[focus_].SelectAll(); }
            return true;
        }
        if (vk == VK_ESCAPE) { Focus(-1); return true; }
        if (ctrl && (vk == 'Z' || vk == 'Y' || vk == 'S')) return false;   // shell: undo / redo / save
        bool changed = false;
        bool used = fields_[focus_].Key(vk, ctrl, shift, Hwnd(), &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }
    bool OnChar(wchar_t ch) override {
        if (!loaded_ || focus_ < 0) return false;
        bool changed = false;
        bool used = fields_[focus_].Char(ch, &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }

    std::wstring StatusText() override {
        if (recovery_) return Format(L"Rename recovery · %zu items · %zu blocked", recovery_->rows.size(), recovery_->blocked);
        if (!loaded_) return loadError_.empty() ? L"Checking folder…" : L"Folder unavailable";
        if (pending_) return L"Checking names…";
        if (!Current()) return L"Preview unavailable";
        if (selected_ < items_.size() && !items_[selected_].problem.empty())
            return items_[selected_].problem + L" · " + items_[selected_].name;
        return Format(L"%zu shown  ·  %d to rename  ·  %d conflicts", visible_.size(), changes_, conflicts_);
    }

    // ------------------------------------------------------------------ apply (Save)
    const wchar_t* SaveBlockedReason() const override {
        if (recovery_) return L"Review the interrupted rename first.";
        if (!loaded_) return L"Wait for the folder to load.";
        if (pending_) return L"Wait for the name preview to finish.";
        if (!regexError_.empty()) return regexError_.c_str();
        if (!Current()) return L"Change a rule to refresh the preview.";
        if (conflicts_) return L"Resolve the rename conflicts first.";
        if (changes_ > int(kBatchLimit)) return L"Select up to 20,000 items per batch.";
        if (!changes_) return L"No names would change.";
        return nullptr;
    }
    bool SaveInPlace() const override { return true; }
    std::wstring ConfirmSaveText() override {
        return Format(L"Rename %d item%s in %s? You can undo it from the panel afterwards.", changes_, changes_ == 1 ? L"" : L"s",
                      FileName().c_str());
    }
    std::vector<SaveFormat> SaveFormats() override { return {{L"Rename in place", L""}}; }
    int FormatForExt(const std::wstring&) override { return 0; }

    struct Move {
        std::wstring first, second;
        FILETIME created{};
        DWORD volume = 0;
        uint64_t id = 0;
        std::wstring stamp;
    };
    using Map = std::vector<Move>;

    static bool RenameHandle(HANDLE h, const std::wstring& path) {
        DWORD bytes = DWORD(path.size() * sizeof(wchar_t));
        std::vector<BYTE> data(sizeof(FILE_RENAME_INFO) + bytes);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(data.data());
        info->FileNameLength = bytes;
        memcpy(info->FileName, path.data(), bytes);
        // ReplaceIfExists stays false for forward moves and rollback.
        return SetFileInformationByHandle(h, FileRenameInfo, info, DWORD(data.size())) != FALSE;
    }

#include "edit_rename_recovery_ui.h"
#include "edit_rename_history.h"

    static bool RenameAll(const Map& plan, Map& done, Job& job, std::wstring& err, bool testStop = false) {
        if (plan.empty() || plan.size() > kBatchLimit) { err = L"Select 1 to 20,000 items per batch."; return false; }
        struct Handles {
            std::vector<HANDLE> files;
            HANDLE journal = INVALID_HANDLE_VALUE;
            ~Handles() { for (HANDLE h : files) CloseHandle(h); if (journal != INVALID_HANDLE_VALUE) CloseHandle(journal); }
        } open;
        const std::wstring base = DirOf(plan.front().first) + L"\\";
        const std::wstring report = base + kReport;
        Map checked = plan;
        std::vector<std::wstring> temps;
        std::vector<int> positions(plan.size(), 0); // original, staged, final
        std::set<std::pair<DWORD, uint64_t>> identities;
        auto tick = GetTickCount64();
        std::wstring manifest = std::wstring(kJournalHeading) + Format(L"V2\t%zu\r\n", checked.size());
        for (size_t i = 0; i < checked.size(); ++i) {
            if (job.Cancelled()) { err = L"Cancelled"; return false; }
            auto& m = checked[i];
            HANDLE h = CreateFileW(m.first.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE) { err = NameOf(m.first) + L": " + SysErrorText(GetLastError()); return false; }
            open.files.push_back(h);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h, &info)) { err = SysErrorText(GetLastError()); return false; }
            uint64_t id = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            if (!id || CompareFileTime(&m.created, &info.ftCreationTime) ||
                (m.id && (m.id != id || m.volume != info.dwVolumeSerialNumber))) {
                err = L"File identity changed or unavailable: " + NameOf(m.first); return false;
            }
            if (!identities.emplace(info.dwVolumeSerialNumber, id).second) {
                err = L"Select only one hard link to the same file per batch."; return false;
            }
            m.id = id; m.volume = info.dwVolumeSerialNumber;
            if (!m.stamp.empty() && m.stamp != RenameStamp(info)) {
                err = L"File changed since the rename: " + NameOf(m.first);
                return false;
            }
            m.stamp = RenameStamp(info);
            temps.push_back(base + Format(L".pluto-rn-%lu-%llu-%zu", GetCurrentProcessId(), tick, i));
            manifest += Format(L"PLAN\t%zu\t%08lX:%016llX\t", i, m.volume, m.id) + NameOf(m.first) + L"\t" +
                        NameOf(temps.back()) + L"\t" + NameOf(m.second) + L"\r\n";
            manifest += Format(L"STAMP\t%zu\t", i) + m.stamp + L"\r\n";
        }
        manifest += L"READY\r\n";
        // The preview is a snapshot. Reject a newly occupied destination
        // before even writing a journal. Other sources in this same plan
        // are vacated first, so cycles and changes of case remain valid.
        std::set<std::wstring> vacated;
        for (auto& m : checked) vacated.insert(Lower(m.first));
        for (auto& m : checked) {
            if (job.Cancelled()) { err = L"Cancelled"; return false; }
            if (vacated.contains(Lower(m.second))) continue;
            if (GetFileAttributesW(m.second.c_str()) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND) {
                err = NameOf(m.second) + L" is no longer available. Reopen the folder to refresh the preview.";
                return false;
            }
        }
        open.journal = CreateFileW(report.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, CREATE_NEW, 0, nullptr);
        if (open.journal == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            err = e == ERROR_FILE_EXISTS
                ? L"Reopen this folder to review the interrupted rename. No names changed."
                : L"Cannot create recovery report " + report + L": " + SysErrorText(e);
            return false;
        }
        // The plan is flushed before any name changes; MOVED lines are flushed in groups (a flush per move made large
        // batches take minutes). After a crash the report says to verify each file ID anyway.
        size_t unflushed = 0;
        auto append = [&](const std::wstring& line, bool flush = true) {
            auto bytes = WideToUtf8(line); DWORD written = 0;
            if (bytes.empty() || !WriteFile(open.journal, bytes.data(), DWORD(bytes.size()), &written, nullptr) ||
                written != bytes.size()) return false;
            if (!flush && ++unflushed < 64) return true;
            unflushed = 0;
            return FlushFileBuffers(open.journal) != FALSE;
        };
        auto removeReport = [&] {
            FILE_DISPOSITION_INFO disp{TRUE};
            return SetFileInformationByHandle(open.journal, FileDispositionInfo, &disp, sizeof disp) != FALSE;
        };
        if (!append(manifest)) { removeReport(); err = L"Could not persist the rename plan; no names changed."; return false; }
        auto move = [&](size_t i, int pos) {
            const auto& to = pos == 2 ? checked[i].second : pos == 1 ? temps[i] : checked[i].first;
            if (!RenameHandle(open.files[i], to)) { err = NameOf(to) + L": " + SysErrorText(GetLastError()); return false; }
            positions[i] = pos;
            if (!append(Format(L"MOVED\t%zu\t%s\r\n", i, pos == 2 ? L"final" : pos == 1 ? L"temporary" : L"original"), false)) {
                err = L"Could not update the recovery report."; return false;
            }
            return true;
        };
        for (int phase = 1; phase <= 2; ++phase) {
            for (size_t i = 0; i < plan.size(); ++i) {
                if (job.Cancelled() || !move(i, phase)) {
                    std::wstring cause = job.Cancelled() ? L"Cancelled" : err;
                    // Vacate final names before restoring originals so cycles can unwind.
                    for (int pos = 2; pos >= 1; --pos)
                        for (size_t k = plan.size(); k-- > 0;)
                            if (positions[k] == pos) move(k, pos - 1);
                    FlushFileBuffers(open.journal);
                    bool restored = std::all_of(positions.begin(), positions.end(), [](int pos) { return pos == 0; });
                    err = cause + (restored ? L". Original names restored." : L". Partial rollback.");
                    if (!restored || !removeReport()) err += L" Review " + report;
                    return false;
                }
                job.Progress(float((phase - 1) * plan.size() + i + 1) / (2 * plan.size()));
            }
            FlushFileBuffers(open.journal);
            unflushed = 0;
            if (phase == 1 && testStop) {
                err = L"Test interruption after staging.";
                return false;
            }
        }
        // A name swap can change creation times on NTFS. Remember the
        // published handle's actual timestamps for the subsequent Undo.
        for (size_t i = 0; i < checked.size(); ++i) {
            BY_HANDLE_FILE_INFORMATION info{};
            if (GetFileInformationByHandle(open.files[i], &info)) {
                checked[i].created = info.ftCreationTime;
                checked[i].stamp = RenameStamp(info);
            }
        }
        done = std::move(checked);
        append(L"COMPLETED: all final names published.\r\n");
        if (!removeReport()) Log(L"edit.folder: completed rename report retained: %s", report.c_str());
        return true;
    }

    SaveWork PrepareSave(const SaveRequest&, std::wstring& err) override {
        if (auto reason = SaveBlockedReason()) { err = reason; return {}; }
        std::wstring base = Path();
        if (base.back() != L'\\') base.push_back(L'\\');
        auto plan = std::make_shared<Map>();
        for (auto& it : items_) if (Participates(it) && it.changed) plan->push_back({base + it.name, base + it.newName, it.created});
        if (plan->empty()) { err = L"nothing to rename"; return {}; }
        auto done = std::make_shared<Map>();
        result_ = done;
        // Only scripted fixtures that opt in with their exact folder may
        // leave an unfinished journal for a second editor session.
        wchar_t fixture[1024]{};
        DWORD len = TestMode() ? GetEnvironmentVariableW(L"PLUTO_TEST_STAGE_RENAME", fixture, DWORD(std::size(fixture))) : 0;
        bool testStop = len && len < std::size(fixture) && Path() == fixture;
        persisted_ = std::make_shared<bool>(false);
        auto prior = remembered_ ? std::make_shared<Map>(last_) : nullptr;
        return [plan, done, testStop, prior, test=TestMode(), keep=keepUndo_, saved=persisted_](const std::wstring&, Job& job, std::wstring& e) {
            if (!RenameAll(*plan, *done, job, e, testStop)) return false;
            if (keep || prior) {
                HistoryStore store(test);
                if (keep) *saved = store.Save(*done);
                if (!*saved && prior) store.Forget(*prior);
            }
            return true;
        };
    }

    void OnSaved(const SaveRequest&) override {
        resultRow_ = 0;
        if (result_) last_ = *result_;
        result_.reset();
        remembered_ = persisted_ && *persisted_;
        const bool saveMissed = keepUndo_ && !remembered_;
        keepUndo_ = false;
        Log(L"edit.folder: renamed %zu item(s) in %s", last_.size(), Path().c_str());
        Note(msg::Plural(msg::Id::RenameDoneOne, msg::Id::RenameDoneOther, last_.size()));
        ResetAfterApply();
        if (saveMissed) Note(L"Renamed. Undo is available only until you close this window.", true);
    }

    void ResetAfterApply() {
        o_ = Opts{};
        SyncFields();
        History().Clear();
        Load(false);
    }

    void UndoRename() {
        if (last_.empty() || JobRunning()) return;
        auto back = std::make_shared<Map>();
        for (auto it = last_.rbegin(); it != last_.rend(); ++it) back->push_back({it->second, it->first, it->created, it->volume, it->id, it->stamp});
        auto done = std::make_shared<Map>();
        auto prior = remembered_ ? std::make_shared<Map>(last_) : nullptr;
        RunJob(L"Undoing the rename", [back, done, prior, test=TestMode()](Job& j, std::wstring& e) {
            if (!RenameAll(*back, *done, j, e)) return false;
            if (prior) HistoryStore(test).Forget(*prior);
            return true;
        },
            [this, done](bool ok, bool, const std::wstring& e) {
                if (!ok) { Note(L"Couldn't undo: " + e, true); return; }
                Note(msg::Plural(msg::Id::RenameUndoneOne, msg::Id::RenameUndoneOther, done->size()));
                last_.clear();
                remembered_ = false;
                ResetAfterApply();
            });
    }

    void OnClose() override { items_.clear(); last_.clear(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"recovery") return RecoveryState();
        if (cmd == L"saved_rename") return Format(L"remembered=%d items=%zu", int(remembered_), last_.size());
        if (!loaded_) return L"Folder unavailable";
        auto setField = [&](int i, const std::wstring& v) { fields_[i].Set(v); FieldChanged(i); return Info(); };
        if (cmd.rfind(L"find=", 0) == 0) return setField(0, cmd.substr(5));
        if (cmd.rfind(L"replace=", 0) == 0) return setField(1, cmd.substr(8));
        if (cmd.rfind(L"pattern=", 0) == 0) return setField(2, cmd.substr(8));
        if (cmd.rfind(L"ext=", 0) == 0) return setField(3, cmd.substr(4));
        if (cmd == L"undo_rename") { UndoRename(); return L"undoing"; }
        if (cmd == L"info") return Info();
        if (cmd == L"preview") return Format(L"revision=%llu displayed=%llu pending=%d blocked=%d shown=%zu chosen=%s %s",
            revision_, displayed_, int(bool(pending_)), int(SaveBlockedReason() != nullptr), visible_.size(),
            selected_ < items_.size() ? items_[selected_].name.c_str() : L"-", regexError_.c_str());
        if (cmd == L"burst") {
            double start = NowMs(), worst = 0;
            for (int i = 0; i < 40; ++i) {
                double tick = NowMs();
                fields_[2].Set(Format(L"batch%02d_#####", i));
                FieldChanged(2);
                worst = std::max(worst, NowMs() - tick);
            }
            return Format(L"rule dispatch mean=%.3f ms max=%.3f ms blocked=%d", (NowMs() - start) / 40, worst,
                          int(SaveBlockedReason() != nullptr));
        }
        if (cmd.rfind(L"expect:changes=", 0) == 0) {
            int n = _wtoi(cmd.c_str() + 15);
            return Format(L"%s changes %d", n == changes_ ? L"PASS" : L"FAIL", changes_);
        }
        if (cmd.rfind(L"expect:conflicts=", 0) == 0) {
            int n = _wtoi(cmd.c_str() + 17);
            return Format(L"%s conflicts %d", n == conflicts_ ? L"PASS" : L"FAIL", conflicts_);
        }
        return L"unknown command " + cmd;
    }

private:
    std::wstring Info() {
        if (!Current()) return pending_ ? L"checking" : regexError_;
        std::wstring s = Format(L"%zu items, %d changes, %d conflicts:", items_.size(), changes_, conflicts_);
        int n = 0;
        for (auto& it : items_) {
            if (!it.changed || !Participates(it)) continue;
            s += L" [" + it.name + L" -> " + it.newName + (it.problem.empty() ? L"" : L" !" + it.problem) + L"]";
            if (++n == 6) break;
        }
        return s;
    }

    std::shared_ptr<const std::set<std::wstring>> hidden_;
    std::shared_ptr<const std::vector<Item>> source_;
    std::shared_ptr<RenamePreview> pending_;
    uint64_t revision_ = 0, displayed_ = 0;
    std::vector<size_t> visible_;
    size_t selected_ = SIZE_MAX;
    int filter_ = 0;
    std::vector<Item> items_;
    Opts o_;
    TextField fields_[4];
    int focus_ = -1, dragField_ = -1;
    int changes_ = 0, conflicts_ = 0;
    std::wstring regexError_, loadError_;
    bool loaded_ = false;
    float viewW_ = 800, viewH_ = 600, listTop_ = 200, scroll_ = 0;
    size_t hover_ = SIZE_MAX;
    std::shared_ptr<Map> result_;
    Map last_;
};

bool MatchFolder(const FileInfo& f) { return f.isDir; }

} // namespace

void RegisterFolderEditor() {
    RegisterEditor({L"edit.folder", L"Folders & shortcuts", L"",
                    L"Folders: batch rename the items inside - find & replace (plain or regular expression), a name pattern with a "
                    L"counter (Trip_###, {date} *), new extension, letter case, numbering by name / date / size, per-item "
                    L"checkboxes, live preview with conflict checks, two-phase rename with rollback and Undo rename.",
                    MatchFolder, [](const EditorContext& c) { return Launch(std::make_unique<RenameEditor>(), c); }});
}

} // namespace glimpse::edit
