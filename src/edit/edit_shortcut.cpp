// Pluto - Quick Edit: shortcut editor (edit.shortcut). .lnk: target, arguments, start-in folder, comment, icon,
// window state and "run as administrator"; .url: the web address and icon. Saved through IShellLink /
// IPersistFile (.lnk) or the [InternetShortcut] INI keys (.url) into the shell's temp file, so the original is
// replaced atomically like every other editor.
#include "edit/edit_doc.h"
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <string_view>

namespace glimpse::edit {
namespace {
using doc::TextField;

// Expand only for an explicit inspection. Never call Resolve, and never
// probe a UNC path, mapped drive or a child of a junction or cloud placeholder.
struct TargetCheck {
    enum State { Skipped, Missing, Unavailable, File, Folder } state = Skipped;
    std::wstring path, message;
    bool Exists() const { return state == File || state == Folder; }
};

TargetCheck InspectLocal(const std::wstring& raw, Job& job) {
    using C = TargetCheck;
    if (raw.empty()) return {C::Skipped, {}, L"Enter a target path."};
    std::wstring path(32768, L'\0');
    auto n = ExpandEnvironmentStringsW(raw.c_str(), path.data(), DWORD(path.size()));
    if (!n || n > path.size()) return {C::Skipped, {}, L"Could not expand this path."};
    path.resize(n - 1);
    auto percent = path.find(L'%');
    if (percent != path.npos && path.find(L'%', percent + 1) != path.npos)
        return {C::Skipped, {}, L"An environment variable could not be expanded."};
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\' ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) ||
        path.find_first_of(L"*?\"<>|:", 2) != path.npos)
        return {C::Skipped, {}, L"Only absolute local drive paths can be checked."};
    // Query the DOS mapping itself. Asking a disconnected network volume
    // for attributes, or even its drive type, can start a reconnect.
    wchar_t mapping[2048]{};
    if (!QueryDosDeviceW(path.substr(0, 2).c_str(), mapping, DWORD(std::size(mapping))))
        return {C::Skipped, {}, L"Drive unavailable. No target check performed."};
    constexpr std::wstring_view volume = L"\\Device\\HarddiskVolume";
    std::wstring_view mapped(mapping);
    if (!mapped.starts_with(volume) || mapped.size() == volume.size() ||
        mapped.find_first_not_of(L"0123456789", volume.size()) != mapped.npos)
        return {C::Skipped, {}, L"Mapped and remote drives are not checked."};
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    for (size_t i = 3; i <= path.size();) {
        if (job.Cancelled()) return {};
        size_t end = path.find(L'\\', i);
        if (end == path.npos) end = path.size();
        auto part = std::wstring_view(path).substr(i, end - i);
        if (path.size() > 3 && (part.empty() || part.back() == L' ' || part.back() == L'.'))
            return {C::Skipped, {}, L"Use a complete path without relative components."};
        DWORD attr = GetFileAttributesW(path.substr(0, end).c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                return {C::Missing, path, L"Target missing. Browse for its new location."};
            return {C::Unavailable, path, L"Could not check this location."};
        }
        if (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
                    FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))
            return {C::Skipped, {}, L"Check stopped at a link or offline item."};
        if (end == path.size()) return attr & FILE_ATTRIBUTE_DIRECTORY
            ? C{C::Folder, path, L"Local folder found."} : C{C::File, path, L"Local file found."};
        i = end + 1;
    }
    return {};
}

// Preserve a leading environment variable when browsing beneath its root.
// Never replace the stored string with the expanded inspection path.
std::wstring RetainPrefix(const std::wstring& old, const std::wstring& path) {
    if (old.empty() || old.front() != L'%') return path;
    auto last = old.find(L'%', 1);
    if (last == old.npos) return path;
    auto prefix = old.substr(0, last + 1);
    std::wstring expanded(32768, L'\0');
    DWORD n = ExpandEnvironmentStringsW(prefix.c_str(), expanded.data(), DWORD(expanded.size()));
    if (n <= 1 || n > expanded.size()) return path;
    expanded.resize(n - 1);
    size_t len = expanded.size();
    if (path.size() < len || _wcsnicmp(expanded.c_str(), path.c_str(), len) ||
        (expanded.back() != L'\\' && path.size() > len && path[len] != L'\\')) return path;
    return prefix + path.substr(len);
}

struct Link {
    // .lnk
    std::wstring target, args, dir, comment, icon;
    int iconIndex = 0, show = SW_SHOWNORMAL;
    bool runAs = false;
    WORD hotkey = 0;
    // .url
    std::wstring url;
    bool operator==(const Link& o) const {
        return target == o.target && args == o.args && dir == o.dir && comment == o.comment && icon == o.icon &&
               hotkey == o.hotkey && iconIndex == o.iconIndex && show == o.show && runAs == o.runAs && url == o.url;
    }
};

struct ComScope {
    bool init;
    ComScope() { init = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~ComScope() { if (init) CoUninitialize(); }
};

bool LoadLnk(const std::wstring& path, Link& l, std::wstring& err) {
    ComScope com;
    ComPtr<IShellLinkW> sl;
    ComPtr<IPersistFile> pf;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) || FAILED(sl.As(&pf)) ||
        FAILED(pf->Load(path.c_str(), STGM_READ))) { err = L"not a readable shortcut"; return false; }
    std::vector<wchar_t> buf(32768);
    if (SUCCEEDED(sl->GetPath(buf.data(), (int)buf.size(), nullptr, SLGP_RAWPATH))) l.target = buf.data();
    // Shell-only items may not have a path. Asking for a parsing name
    // would bind the item, including network providers, just by opening it.
    sl->GetHotkey(&l.hotkey);
    if (SUCCEEDED(sl->GetArguments(buf.data(), (int)buf.size()))) l.args = buf.data();
    if (SUCCEEDED(sl->GetWorkingDirectory(buf.data(), (int)buf.size()))) l.dir = buf.data();
    if (SUCCEEDED(sl->GetDescription(buf.data(), (int)buf.size()))) l.comment = buf.data();
    int idx = 0;
    if (SUCCEEDED(sl->GetIconLocation(buf.data(), (int)buf.size(), &idx))) { l.icon = buf.data(); l.iconIndex = idx; }
    int show = SW_SHOWNORMAL;
    if (SUCCEEDED(sl->GetShowCmd(&show))) l.show = show;
    ComPtr<IShellLinkDataList> dl;
    DWORD flags = 0;
    if (SUCCEEDED(sl.As(&dl)) && SUCCEEDED(dl->GetFlags(&flags))) {
        l.runAs = (flags & SLDF_RUNAS_USER) != 0;
        // GetPath may give us expanded text even with SLGP_RAWPATH.
        if (flags & SLDF_HAS_EXP_SZ) {
            void* data = nullptr;
            if (SUCCEEDED(dl->CopyDataBlock(EXP_SZ_LINK_SIG, &data)) && data) {
                auto block = static_cast<const EXP_SZ_LINK*>(data);
                if (block->cbSize >= sizeof(EXP_SZ_LINK) && block->dwSignature == EXP_SZ_LINK_SIG) {
                    size_t n = wcsnlen_s(block->swzTarget, MAX_PATH);
                    if (n && n < MAX_PATH) l.target.assign(block->swzTarget, n);
                }
                LocalFree(data);
            }
        }
    }
    return true;
}

bool SaveLnk(const std::wstring& src, const std::wstring& out, const Link& l, const Link& old, Job& job, std::wstring& err) {
    if (l == old) {
        if (CopyFileW(src.c_str(), out.c_str(), FALSE)) return true;
        err = L"Cannot copy the original shortcut.";
        return false;
    }
    ComScope com;
    ComPtr<IShellLinkW> sl;
    ComPtr<IPersistFile> pf;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) || FAILED(sl.As(&pf))) {
        err = L"the shell link object isn't available";
        return false;
    }
    if (FAILED(pf->Load(src.c_str(), STGM_READ))) { err = L"Cannot read the original shortcut."; return false; }
    HRESULT hr = S_OK;
    if (l.target != old.target) {
        auto check = InspectLocal(l.target, job);
        if (job.Cancelled()) return false;
        if (!check.Exists() && check.state != TargetCheck::Missing) { err = check.message; return false; }
        hr = sl->SetPath(l.target.c_str());
        if (FAILED(hr)) { err = L"the target isn't valid"; return false; }
    }
    if ((l.args != old.args && FAILED(sl->SetArguments(l.args.c_str()))) ||
        (l.dir != old.dir && FAILED(sl->SetWorkingDirectory(l.dir.c_str()))) ||
        (l.comment != old.comment && FAILED(sl->SetDescription(l.comment.c_str()))) ||
        ((l.icon != old.icon || l.iconIndex != old.iconIndex) && FAILED(sl->SetIconLocation(l.icon.c_str(), l.iconIndex))) ||
        (l.show != old.show && FAILED(sl->SetShowCmd(l.show)))) {
        err = L"Windows could not update the shortcut properties.";
        return false;
    }
    if (l.runAs != old.runAs) {
        ComPtr<IShellLinkDataList> dl;
        DWORD flags = 0;
        if (FAILED(sl.As(&dl)) || FAILED(dl->GetFlags(&flags)) ||
            FAILED(dl->SetFlags(l.runAs ? flags | SLDF_RUNAS_USER : flags & ~SLDF_RUNAS_USER))) {
            err = L"Cannot update the administrator setting.";
            return false;
        }
    }
    if (FAILED(hr = pf->Save(out.c_str(), TRUE))) { Log(L"edit.shortcut: save 0x%08X", hr); err = L"Windows couldn't write the shortcut"; return false; }
    // SetPath can change related fields. Verify the staged link before
    // publication and refuse any silent change to the stored properties.
    Link actual;
    if (!LoadLnk(out, actual, err)) return false;
    if (actual != l) {
        err = L"Windows could not preserve all shortcut fields. No file was replaced.";
        return false;
    }
    return true;
}

bool LoadUrl(const std::wstring& path, Link& l, std::wstring& err) {
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { err = L"Cannot read the internet shortcut."; return false; }
    std::vector<wchar_t> buf(32768);
    GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", buf.data(), (DWORD)buf.size(), path.c_str());
    l.url = buf.data();
    if (l.url.empty()) { err = L"The shortcut has no readable URL."; return false; }
    GetPrivateProfileStringW(L"InternetShortcut", L"IconFile", L"", buf.data(), (DWORD)buf.size(), path.c_str());
    l.icon = buf.data();
    l.iconIndex = (int)GetPrivateProfileIntW(L"InternetShortcut", L"IconIndex", 0, path.c_str());
    return true;
}

bool SaveUrl(const std::wstring& src, const std::wstring& out, const Link& l, const Link& old, std::wstring& err) {
    if (!CopyFileW(src.c_str(), out.c_str(), FALSE)) {   // keeps every other section and key
        err = L"Cannot copy the original internet shortcut.";
        return false;
    }
    SetFileAttributesW(out.c_str(), FILE_ATTRIBUTE_NORMAL);
    auto write = [&](const wchar_t* key, const wchar_t* value) {
        return WritePrivateProfileStringW(L"InternetShortcut", key, value, out.c_str()) != FALSE;
    };
    bool ok = (l.url == old.url || write(L"URL", l.url.c_str())) &&
              (l.icon == old.icon || write(L"IconFile", l.icon.empty() ? nullptr : l.icon.c_str())) &&
              ((l.iconIndex == old.iconIndex && l.icon.empty() == old.icon.empty()) ||
               write(L"IconIndex", l.icon.empty() ? nullptr : std::to_wstring(l.iconIndex).c_str()));
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, out.c_str());   // flush the INI cache
    Link verified;
    if (ok && (!LoadUrl(out, verified, err) || verified.url != l.url || verified.icon != l.icon ||
               (!l.icon.empty() && verified.iconIndex != l.iconIndex))) {
        err = L"The shortcut format cannot preserve these field values.";
        return false;
    }
    if (!ok) err = L"couldn't write the shortcut";
    return ok;
}

constexpr float kPad = ui::Tok::S4, kFieldH = ui::Tok::Ctl, kGap = 58.f;

class ShortcutEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Open; }
    bool IsUrl() const { return Ext() == L"url"; }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        auto l = std::make_shared<Link>();
        std::wstring path = Path();
        bool url = IsUrl();
        RunJob(L"Opening", [l, path, url](Job&, std::wstring& e) { return url ? LoadUrl(path, *l, e) : LoadLnk(path, *l, e); },
            [this, l](bool ok, bool, const std::wstring& e) {
                if (!ok) { OpenFailed(e); failed_ = true; }
                original_ = l_ = *l;
                loaded_ = true;
                SyncFields();
                Check();
                RebuildPanel();
                ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
        return true;
    }

    // fields: .lnk = target, arguments, start in, comment, icon, icon index; .url = URL, icon, icon index
    int FieldCount() const { return IsUrl() ? 3 : 6; }
    std::wstring* FieldValue(Link& l, int i) {
        if (IsUrl()) { std::wstring* v[] = {&l.url, &l.icon, nullptr}; return v[i]; }
        std::wstring* v[] = {&l.target, &l.args, &l.dir, &l.comment, &l.icon, nullptr};
        return v[i];
    }
    const wchar_t* FieldLabel(int i) const {
        static const wchar_t* lnk[] = {L"Target", L"Arguments", L"Start in", L"Comment", L"Icon file", L"Icon index"};
        static const wchar_t* url[] = {L"Web address (URL)", L"Icon file", L"Icon index"};
        return IsUrl() ? url[i] : lnk[i];
    }
    void SyncFields() {
        for (int i = 0; i < FieldCount(); ++i) {
            std::wstring* v = FieldValue(l_, i);
            std::wstring s = v ? *v : std::to_wstring(l_.iconIndex);
            fields_[i].maxLen = 32767;
            if (fields_[i].text != s) fields_[i].Set(s);
            fields_[i].digitsOnly = v == nullptr;
        }
    }

    void Change(const std::wstring& label, const std::function<void(Link&)>& f, const std::wstring& mergeKey = {}) {
        Link before = l_;
        f(l_);
        if (l_ == before) return;
        Link after = l_;
        Check();
        PushUndo(label, [this, before] { l_ = before; SyncFields(); Check(); }, [this, after] { l_ = after; SyncFields(); Check(); }, mergeKey);
        RebuildPanel();
        Invalidate();
    }
    void FieldChanged(int i) {
        std::wstring t = fields_[i].text;
        bool url = IsUrl();
        Change(FieldLabel(i), [i, t, url](Link& l) {
            std::wstring* lnk[] = {&l.target, &l.args, &l.dir, &l.comment, &l.icon, nullptr};
            std::wstring* u[] = {&l.url, &l.icon, nullptr};
            std::wstring* v = url ? u[i] : lnk[i];
            if (v) *v = t; else l.iconIndex = _wtoi(t.c_str());
        }, L"field" + std::to_wstring(i));
    }

    // Validate the stored fields without probing a potentially remote target.
    void Check() {
        if (checkedTarget_ != l_.target) {
            ++revision_;
            checkedTarget_ = l_.target;
            check_ = {};
        }
        warn_.clear();
        if (IsUrl()) {
            if (!l_.url.empty() && !PathIsURLW(l_.url.c_str())) warn_ = L"That doesn't look like a web address (https://…)";
            return;
        }
        if (l_.target.empty()) warn_ = original_.target.empty() ? L"No file path stored. Shell item left unchanged." : L"No target is specified";
    }

    void CheckTarget() {
        if (failed_ || IsUrl() || JobRunning()) return;
        auto result = std::make_shared<TargetCheck>();
        checking_ = true;
        check_ = {};
        RebuildPanel(); Invalidate();
        RunJob(L"Checking local target", [result, target = l_.target](Job& j, std::wstring&) {
            *result = InspectLocal(target, j);
            return !j.Cancelled();
        }, [this, result, revision = revision_](bool ok, bool cancelled, const std::wstring& e) {
            checking_ = false;
            if (revision == revision_ && !cancelled) {
                if (ok) check_ = std::move(*result);
                else Note(e, true);
            }
            RebuildPanel(); Invalidate();
        }, JobFlags::Quiet);
    }
    void ChooseTarget(const std::wstring& path) {
        Change(L"Target", [&](Link& l) { l.target = RetainPrefix(original_.target, path); });
        SyncFields();
    }
    void TargetPanel(Panel& p) {
        p.Section(L"Target");
        p.Buttons({{ui::Icon::Folder, L"Browse…", [this] { BrowseTarget(); }},
                   {0, L"Check locally", [this] { CheckTarget(); }, false, !checking_ && !l_.target.empty()}});
        if (checking_) p.Label(L"Checking…");
        else if (check_.message.empty()) p.Label(L"Checks local paths on request. Never opens the target.");
        else {
            p.Label(check_.message, check_.Exists());
            if (!check_.path.empty() && check_.path != l_.target) p.Label(check_.path);
        }
        if (l_.target != original_.target) {
            p.Label(L"Previous target", false);
            p.Label(original_.target.empty() ? L"Shell item" : original_.target);
            p.Label(L"New target", false);
            p.Label(l_.target.empty() ? L"Empty" : l_.target);
            p.Buttons({{ui::Icon::Undo, L"Restore target", [this] {
                Change(L"Restore target", [this](Link& l) { l.target = original_.target; });
                SyncFields();
            }}});
        }
        p.Buttons({{ui::Icon::Open, L"Show in folder", [this] { ShowTarget(); }, false, check_.Exists()}});
    }
    std::wstring PanelTitle() override { return IsUrl() ? L"Internet shortcut" : L"Shortcut"; }
    void BuildPanel(Panel& p) override {
        if (!loaded_) return;
        if (failed_) { p.Label(L"Could not read this shortcut.", false); return; }
        if (!IsUrl()) {
            TargetPanel(p);
            p.Section(L"Launch settings");
            int sel = l_.show == SW_SHOWMINNOACTIVE || l_.show == SW_SHOWMINIMIZED ? 1 : l_.show == SW_SHOWMAXIMIZED ? 2 : 0;
            p.Dropdown(L"Window", {L"Normal window", L"Minimized", L"Maximized"}, sel, [this](int i) {
                int v = i == 1 ? SW_SHOWMINNOACTIVE : i == 2 ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
                Change(L"Window", [v](Link& l) { l.show = v; });
            });
            p.Toggle(L"Run as administrator", l_.runAs, [this](bool on) { Change(L"Run as administrator", [on](Link& l) { l.runAs = on; }); });
        }
        if (!warn_.empty()) p.Label(warn_, false);
        if (!IsUrl()) p.Label(L"Arguments are passed to the program. Start in sets its working folder. You can use %USERPROFILE% in a path.");
        p.Section(L"Custom icon");
        p.Label(L"Leave the icon file blank for the default icon. The first icon in a file has index 0.");
        p.Section(L"Saving");
        p.Label(IsUrl() ? L"Replace original updates this shortcut’s address and icon. It keeps other settings."
                        : L"Saving changes the shortcut only. The target file, hotkey and compatibility settings stay intact.");
    }

    void BrowseTarget() {
        if (TestMode()) return;
        ComPtr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
        d->SetTitle(L"Shortcut target");
        FILEOPENDIALOGOPTIONS options{};
        if (SUCCEEDED(d->GetOptions(&options))) d->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_NODEREFERENCELINKS);
        if (d->Show(Hwnd()) != S_OK) return;
        ComPtr<IShellItem> it;
        PWSTR p = nullptr;
        if (SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            std::wstring t = p;
            CoTaskMemFree(p);
            ChooseTarget(t);
        }
    }
    void ShowTarget() {
        if (TestMode() || !check_.Exists()) return;
        RunJob(L"Showing target", [target = l_.target](Job& job, std::wstring& err) {
            auto checked = InspectLocal(target, job);
            if (!checked.Exists() || job.Cancelled()) { err = checked.message; return false; }
            ComScope com;
            PIDLIST_ABSOLUTE item = ILCreateFromPathW(checked.path.c_str());
            bool ok = item && SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, nullptr, 0));
            if (item) ILFree(item);
            if (!ok) err = L"The target cannot be shown in Explorer.";
            return ok;
        }, [this](bool ok, bool, const std::wstring& err) { if (!ok) Note(err, true); }, JobFlags::Quiet);
    }

    float fieldScroll_ = 0, lastFormHeight_ = 0;
    // This canvas is a form. Keep labels, field values and their hit targets
    // together, leaving room for both icon fields even in a narrow window.
    float FieldScale() const {
        return std::min(ControlScale(), std::max(1.f, CanvasSize().width / 268.f));
    }
    float FormHeight() const { return CanvasSize().height / FieldScale(); }
    D2D1_POINT_2F FormPoint(D2D1_POINT_2F pt) const {
        float s = FieldScale();
        return {pt.x / s, pt.y / s};
    }
    void RevealField(int i) {
        if (i < 0 || i >= FieldCount()) return;
        const auto r = FieldRect(i);
        fieldScroll_ += std::max(0.f, r.bottom + 6 - FormHeight()) + std::min(0.f, r.top - 24);
        fieldScroll_ = std::max(0.f, fieldScroll_);
    }
    void DescribeCanvas(std::vector<ui::Node>& out) override {
        if (!loaded_ || failed_) return;
        for (int i = 0; i < FieldCount(); ++i) {
            const auto r = FieldRect(i);
            const float s = FieldScale();
            auto& n = CanvasNode(out, 20 + i, ui::NodeRole::Edit, FieldLabel(i),
                                 {r.left * s, r.top * s, r.right * s, r.bottom * s});
            n.value = fields_[i].text;
            n.help = i == FieldCount() - 1 ? L"Icon number" : L"Tab moves to the next field";
        }
    }
    void CanvasFocus(int id) override {
        int i = id - 20;
        if (i < 0 || i >= FieldCount()) i = -1;
        if (focus_ != i) Focus(i);
        RevealField(i);
    }
    bool CanvasEditing() const override { return focus_ >= 0; }
    void CanvasValue(int id, double, const std::wstring& text) override {
        int i = id - 20;
        if (i < 0 || i >= FieldCount() || text.size() > 32767 || text.find_first_of(L"\r\n") != std::wstring::npos) return;
        if (fields_[i].digitsOnly && text.find_first_not_of(L"0123456789") != std::wstring::npos) return;
        fields_[i].Set(text); FieldChanged(i);
    }
    D2D1_RECT_F FieldRect(int i) const {
        float w = std::min(CanvasSize().width / FieldScale() - kPad * 2, 820.f);
        const int icon = FieldCount() - 2;
        float y = 34.f + std::min(i, icon) * kGap;
        // Both icon fields share the same row and the same geometry for drawing and input.
        if (i >= icon) y += 18.f;
        if (i > icon + 1) y += kGap;
        float left = i == icon + 1 ? kPad + w - 100.f : kPad;
        float right = i == icon ? kPad + w - 100.f - kPad : kPad + w;
        return D2D1::RectF(left, y - fieldScroll_, right, y + kFieldH - fieldScroll_);
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        const float scale = FieldScale();
        D2D1_MATRIX_3X2_F transform;
        dc->GetTransform(&transform);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * transform);
        if (lastFormHeight_ != FormHeight()) {
            lastFormHeight_ = FormHeight();
            fieldScroll_ = std::min(fieldScroll_, std::max(0.f, FieldRect(FieldCount()).bottom + fieldScroll_ + kPad - lastFormHeight_));
            RevealField(focus_);
        }
        for (int i = 0; i < FieldCount(); ++i) {
            D2D1_RECT_F r = FieldRect(i);
            if (i == FieldCount() - 2)
                p.FillRound({r.left, r.top - 34, FieldRect(i + 1).right, r.top - 33}, 0, th.border);
            auto label = i == FieldCount() - 2 ? L"Icon file (optional)" : FieldLabel(i);
            p.Text(label, D2D1::RectF(r.left, r.top - 21, r.right, r.top - 2), ui::Tok::Caption,
                   i == 0 ? th.text : th.textDim, 0, i == 0 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
            fields_[i].Draw(p, dc, DWrite(), r, i == 0 && !IsUrl() ? L"C:\\path\\to\\program.exe" : L"");
        }
        if (!warn_.empty()) {
            D2D1_RECT_F r = FieldRect(FieldCount());
            p.Glyph(ui::Icon::StatusCaution, {r.left, r.top, r.left + 20, r.bottom}, ui::Tok::Icon, th.caution);
            p.Text(warn_, {r.left + 28, r.top, r.right, r.bottom}, ui::Tok::Body, th.text);
        }
        dc->SetTransform(transform);
    }

    int FieldAt(D2D1_POINT_2F pt) const {
        for (int i = 0; i < FieldCount(); ++i) {
            D2D1_RECT_F r = FieldRect(i);
            if (ui::InRect(r, pt)) return i;
        }
        return -1;
    }
    void Focus(int i) { for (int k = 0; k < 6; ++k) fields_[k].focused = k == i; focus_ = i; Invalidate(); }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_ || failed_) return false;
        if (msg == WM_MOUSEWHEEL) {
            float bottom = FieldRect(FieldCount()).bottom + fieldScroll_ + kPad;
            fieldScroll_ = std::clamp(fieldScroll_ - GET_WHEEL_DELTA_WPARAM(wp) * (kGap / WHEEL_DELTA), 0.f,
                                      std::max(0.f, bottom - FormHeight()));
            Invalidate(); return true;
        }
        if (msg == WM_LBUTTONDOWN) {
            int f = FieldAt(FormPoint(pt));
            FocusCanvas(f < 0 ? 0 : 20 + f);
            if (f >= 0) { fields_[f].MouseAt(FormPoint(pt), true, (wp & MK_SHIFT) != 0); drag_ = f; }
            return true;
        }
        if (msg == WM_MOUSEMOVE && drag_ >= 0 && (wp & MK_LBUTTON)) { fields_[drag_].MouseAt(FormPoint(pt), false, true); Invalidate(); return true; }
        if (msg == WM_LBUTTONUP) { drag_ = -1; return true; }
        return false;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        static HCURSOR beam = LoadCursorW(nullptr, IDC_IBEAM);
        return FieldAt(FormPoint(pt)) >= 0 ? beam : nullptr;
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (focus_ < 0) return false;
        if (vk == VK_ESCAPE) { Focus(-1); return true; }
        if (ctrl && (vk == 'Z' || vk == 'Y' || vk == 'S')) return false;
        bool changed = false;
        bool used = fields_[focus_].Key(vk, ctrl, shift, Hwnd(), &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }
    bool OnChar(wchar_t ch) override {
        if (focus_ < 0) return false;
        bool changed = false;
        bool used = fields_[focus_].Char(ch, &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }

    std::vector<SaveFormat> SaveFormats() override {
        return IsUrl() ? std::vector<SaveFormat>{{L"Internet shortcut", L"url"}} : std::vector<SaveFormat>{{L"Shortcut", L"lnk"}};
    }
    int FormatForExt(const std::wstring& ext) override { return !failed_ && ext == Ext() ? 0 : -1; }
    SaveWork PrepareSave(const SaveRequest&, std::wstring& err) override {
        if (!loaded_ || failed_) { err = L"nothing to save"; return {}; }
        Link l = saving_ = l_;
        Link old = original_;
        std::wstring src = Path();
        bool url = IsUrl();
        if (!url && l.target != old.target) {
            if (l.target.empty()) { err = L"Enter a shortcut target."; return {}; }
            if (Ask(L"Change shortcut target?", L"From\n" + old.target + L"\n\nTo\n" + l.target +
                    L"\n\nOnly the shortcut will be saved.", {L"&Save shortcut"}, L"", nullptr, -1) != 0) {
                err = L"Target change cancelled."; return {};
            }
        }
        return [l, old, src, url](const std::wstring& tmp, Job& job, std::wstring& e) {
            return url ? SaveUrl(src, tmp, l, old, e) : SaveLnk(src, tmp, l, old, job, e);
        };
    }

    void OnSaved(const SaveRequest&) override { original_ = saving_; Check(); RebuildPanel(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"target_check") return Format(L"checked=%d state=%d %s", int(!checking_ && !check_.message.empty()),
                                                   int(check_.state), check_.message.c_str());
        if (cmd.rfind(L"choose_target=", 0) == 0) { ChooseTarget(cmd.substr(14)); return Info(); }
        size_t eq = cmd.find(L'=');
        if (eq != std::wstring::npos) {
            std::wstring k = cmd.substr(0, eq), v = cmd.substr(eq + 1);
            for (int i = 0; i < FieldCount(); ++i) {
                std::wstring lab = FieldLabel(i);
                if (_wcsnicmp(lab.c_str(), k.c_str(), k.size()) == 0) { fields_[i].Set(v); FieldChanged(i); return Info(); }
            }
            if (k == L"runas") { Change(L"Run as administrator", [v](Link& l) { l.runAs = v == L"1"; }); return Info(); }
        }
        if (cmd == L"info") return Info();
        return L"unknown command " + cmd;
    }
    std::wstring Info() {
        return Format(L"target \"%s\" args \"%s\" dir \"%s\" comment \"%s\" icon \"%s\",%d show %d runas %d url \"%s\" warn \"%s\"",
                      l_.target.c_str(), l_.args.c_str(), l_.dir.c_str(), l_.comment.c_str(), l_.icon.c_str(), l_.iconIndex, l_.show,
                      l_.runAs, l_.url.c_str(), warn_.c_str());
    }

private:
    Link l_, original_, saving_;
    TextField fields_[6];
    int focus_ = -1, drag_ = -1;
    bool loaded_ = false, failed_ = false;
    std::wstring warn_, checkedTarget_;
    TargetCheck check_;
    uint64_t revision_ = 0;
    bool checking_ = false;
};

bool MatchShortcut(const FileInfo& f) { return !f.isDir && (f.ext == L"lnk" || f.ext == L"url"); }

} // namespace

void RegisterShortcutEditor() {
    RegisterEditor({L"edit.shortcut", L"Folders & shortcuts", L"lnk url",
                    L"Shortcuts: target, arguments, start-in folder, comment, icon file + index, window state (normal / "
                    L"minimized / maximized) and Run as administrator; internet shortcuts: the web address and icon. Other "
                    L"settings stored in the shortcut are kept.",
                    MatchShortcut, [](const EditorContext& c) { return Launch(std::make_unique<ShortcutEditor>(), c); }});
}

} // namespace glimpse::edit
