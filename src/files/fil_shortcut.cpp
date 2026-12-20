// Shortcuts: .lnk read with IShellLinkW (no UI, no search, never rewritten) and .url files
// (shows the URL, never opens it).
#include "fil_common.h"
#include "core/menu.h"
#include "ui/ui.h"
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

namespace glimpse {
namespace {

struct Info {
    bool isUrl = false, isFs = false;
    std::wstring title, target, args, startIn, comment, run, url, host;
    ComPtr<IWICBitmap> icon;   // the target's icon, only for targets on a local fixed drive
};

// Only a target on a local fixed drive is asked for its icon: network, removable and cloud paths can stall
// the shell for seconds, and the preview must never wait on them.
bool LocalFixedPath(const std::wstring& p) {
    if (p.size() < 3 || !iswalpha(p[0]) || p[1] != L':' || p[2] != L'\\') return false;
    if (GetDriveTypeW(p.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES &&
           !(a & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS));
}

std::wstring HostOf(const std::wstring& url) {
    size_t s = url.find(L"://");
    if (s == std::wstring::npos) return {};
    s += 3;
    size_t e = url.find_first_of(L"/?#", s);
    std::wstring h = url.substr(s, e == std::wstring::npos ? std::wstring::npos : e - s);
    size_t at = h.find(L'@');
    if (at != std::wstring::npos) h = h.substr(at + 1);
    return h;
}

std::wstring FileName(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    std::wstring n = s == std::wstring::npos ? p : p.substr(s + 1);
    return n.empty() ? p : n;
}

void LoadLnk(const std::wstring& path, int px, Info& in) {
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> pf;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) ||
        FAILED(link.As(&pf)) || FAILED(pf->Load(path.c_str(), STGM_READ))) {
        in.title = L"Unreadable shortcut";
        return;
    }
    wchar_t buf[32768] = {};
    if (SUCCEEDED(link->GetPath(buf, int(std::size(buf)), nullptr, SLGP_RAWPATH)) && buf[0]) in.target = buf;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (in.target.empty() && SUCCEEDED(link->GetIDList(&pidl)) && pidl) {
        // Shell namespace targets (Control Panel items, This PC, ...).
        PWSTR name = nullptr;
        if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &name)) && name) {
            in.target = name;
            CoTaskMemFree(name);
        }
        CoTaskMemFree(pidl);
    }
    buf[0] = 0;
    if (SUCCEEDED(link->GetArguments(buf, int(std::size(buf))))) in.args = buf;
    buf[0] = 0;
    if (SUCCEEDED(link->GetWorkingDirectory(buf, int(std::size(buf))))) in.startIn = buf;
    buf[0] = 0;
    if (SUCCEEDED(link->GetDescription(buf, int(std::size(buf))))) in.comment = buf;
    int show = SW_SHOWNORMAL;
    link->GetShowCmd(&show);
    in.run = show == SW_SHOWMINNOACTIVE || show == SW_SHOWMINIMIZED ? L"Minimized"
           : show == SW_SHOWMAXIMIZED ? L"Maximized" : L"Normal window";
    bool isFsPath = in.target.size() > 2 && (in.target[1] == L':' || in.target.rfind(L"\\\\", 0) == 0);
    in.isFs = isFsPath;
    if (isFsPath && in.target.find(L'%') == std::wstring::npos && LocalFixedPath(in.target))
        GetShellImage(in.target, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &in.icon);
    in.title = L"Shortcut to " + (in.target.empty() ? std::wstring(L"(unknown)") : FileName(in.target));
}

void LoadUrl(const std::wstring& path, Info& in) {
    in.isUrl = true;
    std::vector<wchar_t> buf(32768);
    GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", buf.data(), DWORD(buf.size()), path.c_str());
    in.url = buf.data();
    in.host = HostOf(in.url);
    in.title = in.host.empty() ? (in.url.empty() ? L"Internet shortcut" : in.url) : in.host;
}

class ShortcutPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        float s = host.Scale();
        host.SetContentSize(int(680 * s), int(460 * s));
        iconBmp_.Reset();
        auto in = std::make_shared<Info>();
        std::wstring path = f.path;
        bool url = f.ext == L"url";
        int px = int(96 * s);
        AsyncSta([in, path, url, px] { url ? LoadUrl(path, *in) : LoadLnk(path, px, *in); },
                 [this, in] {
                     info_ = std::move(*in);
                     host.SetStatus(info_.isUrl ? L"Internet shortcut" : L"Shortcut properties");
                     SetReady();
                     fil::DumpInfoForTest(*this);
                 });
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!IsReady()) return;
        InfoSection s;
        s.title = info_.isUrl ? L"Internet shortcut" : L"Shortcut";
        if (info_.isUrl) {
            s.rows.push_back({L"URL", info_.url, true, info_.url.empty() ? std::wstring() : info_.url});
            if (!info_.host.empty()) s.rows.push_back({L"Site", info_.host});
        } else {
            s.rows.push_back({L"Target", info_.target, true});
            if (!info_.args.empty()) s.rows.push_back({L"Arguments", info_.args, true});
            if (!info_.startIn.empty()) s.rows.push_back({L"Start in", info_.startIn, true});
            if (!info_.comment.empty()) s.rows.push_back({L"Comment", info_.comment});
            s.rows.push_back({L"Run", info_.run});
        }
        out.push_back(std::move(s));
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!ui_.Ensure(host, dc)) return;
        const Theme& th = host.GetTheme();
        if (!fmtCenter_) {
            fmtCenter_ = fil::MakeFormat(host, th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            fmtUrl_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        }
        float W = rc.right - rc.left, cx = rc.left + W / 2;
        float icon = 96;
        // Rows (label, value) under the title.
        std::vector<std::pair<const wchar_t*, std::wstring>> rows;
        if (!info_.isUrl) {
            rows.push_back({L"Target", info_.target});
            if (!info_.args.empty()) rows.push_back({L"Arguments", info_.args});
            if (!info_.startIn.empty()) rows.push_back({L"Start in", info_.startIn});
            if (!info_.comment.empty()) rows.push_back({L"Comment", info_.comment});
            rows.push_back({L"Run", info_.run});
        }
        float blockH = icon + ui::Tok::S4 + 38 + (info_.isUrl ? 48 : rows.size() * 28.f) + ui::Tok::S5 + ui::Tok::Btn;
        float y = rc.top + std::max(24.f, (rc.bottom - rc.top - blockH) / 2);
        ui::Painter painter(dc, th, host.DWrite());
        if (info_.icon && !iconBmp_) dc->CreateBitmapFromWicBitmap(info_.icon.Get(), nullptr, &iconBmp_);
        if (iconBmp_) dc->DrawBitmap(iconBmp_.Get(), D2D1::RectF(cx - icon / 2, y, cx + icon / 2, y + icon));
        else painter.Glyph(ui::Icon::Open, D2D1::RectF(cx - icon / 2, y, cx + icon / 2, y + icon), 44.f, th.accent);
        y += icon + ui::Tok::S4;
        fil::DrawStr(dc, info_.title, fmtCenter_.Get(), D2D1::RectF(rc.left + 24, y, rc.right - 24, y + 30), ui_.br.Get(), th.text);
        y += 38;
        if (info_.isUrl) {
            fil::DrawStr(dc, info_.url.empty() ? L"(no URL)" : info_.url, fmtUrl_.Get(),
                         D2D1::RectF(rc.left + 32, y, rc.right - 32, y + 40), ui_.br.Get(), th.accent);
            y += 44;
            DrawButtons(dc, th, cx, y + ui::Tok::S5 - ui::Tok::S1);
            return;
        }
        float labelW = 96, colW = std::min(W - 48, 600.f), x0 = cx - colW / 2;
        for (auto& r : rows) {
            fil::DrawStr(dc, r.first, ui_.note.Get(), D2D1::RectF(x0, y, x0 + labelW - 10, y + 24), ui_.br.Get(), th.textDim);
            fil::DrawStr(dc, r.second, ui_.cell.Get(), D2D1::RectF(x0 + labelW, y, x0 + colW, y + 24), ui_.br.Get(), th.text);
            y += 28;
        }
        DrawButtons(dc, th, cx, y + ui::Tok::S5);
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM) override {
        bool handled = false;
        for (int i = 0; i < nBtn_; ++i) {
            bool h = btn_[i].hover, pr = btn_[i].pressed;
            if (btn_[i].Track(msg, pt)) { Act(BtnAction(i)); handled = true; }
            if (btn_[i].hover != h || btn_[i].pressed != pr) host.Invalidate();
            if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && btn_[i].pressed) handled = true;
        }
        return handled;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        for (int i = 0; i < nBtn_; ++i) if (btn_[i].Hit(pt)) return LoadCursorW(nullptr, IDC_HAND);
        return nullptr;
    }

    void BuildMenu(Menu& m) override {
        if (!IsReady()) return;
        if (info_.isUrl) {
            m.Add(kOpenBrowser, L"Open in browser", nullptr, !info_.url.empty());
            m.Add(kCopyTarget, L"Copy URL", nullptr, !info_.url.empty());
            return;
        }
        bool fsOk = info_.isFs;
        m.Add(kPreviewTarget, L"Preview target", nullptr, fsOk);
        m.Add(kOpenFolder, L"Open target folder", nullptr, fsOk);
        m.Add(kCopyTarget, L"Copy target path", nullptr, !info_.target.empty());
    }
    void OnMenu(UINT id) override { Act(id); }

    void OnDeviceLost() override { ui_.DropDevice(); iconBmp_.Reset(); }

private:
    enum : UINT { kOpenFolder = 1, kPreviewTarget, kCopyTarget, kOpenBrowser };
    UINT BtnAction(int i) const { return info_.isUrl ? kOpenBrowser : i == 0 ? kOpenFolder : kPreviewTarget; }

    void DrawButtons(ID2D1DeviceContext* dc, const Theme& th, float cx, float y) {
        const wchar_t* labels[2] = {};
        if (info_.isUrl) {
            nBtn_ = 1;
            labels[0] = L"Open in browser";
            btn_[0].enabled = !info_.url.empty();
        } else {
            nBtn_ = 2;
            labels[0] = L"Open target folder";
            labels[1] = L"Preview target";
            btn_[0].enabled = btn_[1].enabled = info_.isFs;
        }
        if (fil::DrawButtonRow(dc, th, host, btn_, labels, nBtn_, cx, y)) host.Invalidate();
    }

    void Act(UINT id) {
        switch (id) {
        case kCopyTarget: fil::CopyText(host.Window(), info_.isUrl ? info_.url : info_.target); break;
        case kOpenFolder: if (info_.isFs) fil::RevealInExplorer(info_.target); break;
        case kPreviewTarget: {
            if (!info_.isFs) break;
            std::wstring t = info_.target;
            Log(L"shortcut: sub-preview %s", t.c_str());
            auto self = std::static_pointer_cast<ShortcutPreviewer>(shared_from_this());
            host.Post([self, t] { if (!self->Cancelled()) self->host.PreviewPath(t); });   // replaces this previewer
            break;
        }
        case kOpenBrowser: {
            if (info_.url.empty() || fil::DryRun(L"open in browser: " + info_.url)) {
                host.SetStatus(L"Would open " + info_.url);
                break;
            }
            auto self = std::static_pointer_cast<ShortcutPreviewer>(shared_from_this());
            host.Post([self] { if (!self->Cancelled()) self->host.HostKey(VK_RETURN); });   // hide + open the .url
            break;
        }
        }
    }

    ui::Button btn_[2];
    int nBtn_ = 0;
    Info info_;
    ComPtr<IDWriteTextFormat> fmtCenter_, fmtUrl_;
    ComPtr<ID2D1Bitmap> iconBmp_;
    fil::Ui ui_;
};

} // namespace

void RegisterShortcutPreviewer() {
    PreviewerDesc d{L"files.shortcut", kPrioDocument, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"lnk", L"url"}); },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<ShortcutPreviewer>(h); }};
    d.category = L"Folders & shortcuts";
    d.exts = L"lnk url";
    d.about = L"Windows shortcuts (.lnk) show their stored fields - target, arguments, start-in folder, comment, "
              L"window mode, with buttons to open the target folder or preview "
              L"the target inside Pluto. Internet shortcuts (.url) show the address; it opens in your browser only "
              L"when you ask.";
    AddPreviewer(d);
}

} // namespace glimpse
