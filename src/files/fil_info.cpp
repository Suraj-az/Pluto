// Info card with actions - the last fallback for any file when the files module is compiled in:
// big thumbnail/icon, name, type, size, dates, and real buttons (Open / Open with… / Show in
// folder). Programs use the same card with facts read from the file (fil_card.h). Registered one notch above core's plain card (kPrioInfo + 1), which stays as the
// fallback for builds without this module.
#include "fil_card.h"
#include "core/menu.h"
#include "ui/ui.h"
#include <shobjidl.h>
#include <oleacc.h>
#include <commctrl.h>
#include "ui/ui_accessible.h"
namespace glimpse {
namespace {

class InfoCardPreviewer final : public Previewer {
public:
    explicit InfoCardPreviewer(IHost& h, fil::card::Reader reader = nullptr) : Previewer(h), reader_(reader) {}

    void Open(const FileInfo& f) override {
        file_ = f;
        exists_ = f.attrs != 0;  // already queried by the selection worker
        offline_ = OnlineOnly(f);
        outcome_ = !exists_ ? L"File unavailable" : offline_ ? L"File is offline" : L"File details";
        const wchar_t* off = exists_ && !offline_ ? SwitchedOff(f) : nullptr;
        explained_ = off || host.FallbackIssue() != PreviewIssue::None;
        if (off) outcome_ = std::wstring(off) + L" previews are off. Turn them on in Settings > File types";
        else if (explained_) outcome_ = PreviewIssueText(host.FallbackIssue());
        float s = host.Scale();
        host.SetContentSize(int((reader_ ? 640 : 600) * s), int((reader_ ? 640 : 470) * s));
        for (auto& b : btn_) b.enabled = exists_;
        canvas_ = FindWindowExW(host.Window(), nullptr, L"PlutoCanvas", nullptr);
        AnnounceOutcome();
        if (canvas_ && SetWindowSubclass(canvas_, CanvasProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
            for (int i = 0; i < 3; ++i) {
                controls_[i] = ui::CreateAccessibleButton(canvas_, labels_[i], i + 1);
                if (controls_[i]) EnableWindow(controls_[i], exists_);
            }
        }
        if (reader_) { Read(); return; }
        SetReady();   // text is available right away; the image follows
        LoadImage(f);
    }

    // What the file says about itself, before anything is shown.
    void Read() {
        struct Result { bool ok = false; std::wstring err; fil::card::Facts facts; ComPtr<IWICBitmap> icon; };
        auto r = std::make_shared<Result>();
        if (!exists_ || offline_) { host.Fail(L"not readable now"); return; }
        Async(
            [this, r, f = file_] {
                r->ok = reader_(f.path, f.ext, r->facts, r->err, [this] { return Cancelled(); });
                if (r->ok && !r->facts.icon.empty()) r->icon = DecodeIcon(r->facts.icon);
            },
            [this, r] {
                if (!r->ok) { host.Fail(r->err); return; }
                facts_ = std::move(r->facts);
                facts_.icon.clear();
                wic_ = r->icon;
                outcome_ = facts_.status;
                AnnounceOutcome();
                Dump();
                SetReady();
                host.InfoChanged();
                LoadImage(file_);
                if (facts_.verifyProgram) CheckPublisher();

            });
    }
    void CheckPublisher() {
        auto result = std::make_shared<std::wstring>();
        facts_.rows.emplace_back(L"Windows signature", L"Checking offline…");
        Async([this, result, file = file_] {
            *result = fil::card::OfflineSignature(file, [this] { return Cancelled(); });
        }, [this, result] {
            if (result->empty()) return;
            facts_.rows.back().second = *result;
            rows_.clear();
            rowsFor_ = -1;
            facts_.info.push_back({L"Windows signature", {
                {L"Offline check", *result},
                {L"Limits", L"Uses local certificates and catalogs. No online revocation check or malware scan."}
            }});
            wchar_t v[4]{};
            if (GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) && v[0] == L'1') Out(L"doc row = Windows signature | %s | ", result->c_str());
            host.InfoChanged();
            host.Invalidate();
        });
    }
    ComPtr<IWICBitmap> DecodeIcon(const std::string& ico) {
        ComPtr<IWICStream> s;
        ComPtr<IWICBitmapDecoder> d;
        ComPtr<IWICBitmapFrameDecode> f;
        ComPtr<IWICFormatConverter> c;
        ComPtr<IWICBitmap> b;
        IWICImagingFactory* w = host.WIC();
        UINT x = 0, y = 0;
        if (FAILED(w->CreateStream(&s)) || FAILED(s->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(ico.data())), DWORD(ico.size()))) ||
            FAILED(w->CreateDecoderFromStream(s.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &d)) || FAILED(d->GetFrame(0, &f)) ||
            FAILED(f->GetSize(&x, &y)) || !x || !y || x > 1024 || y > 1024 || FAILED(w->CreateFormatConverter(&c)) ||
            FAILED(c->Initialize(f.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(w->CreateBitmapFromSource(c.Get(), WICBitmapCacheOnLoad, &b))) return {};
        return b;
    }

    void LoadImage(const FileInfo& f) {
        const float s = host.Scale();
        if (!exists_ || offline_) return;
        const bool closed = KeptClosed(host.FallbackIssue());
        int px = int(256 * s);
        std::wstring path = f.path;
        struct Result { bool thumbnail = false; std::wstring type; ComPtr<IWICBitmap> bmp; };
        auto res = std::make_shared<Result>();
        // The name of the type and, for a file that couldn't be shown, its icon. Asking for a picture of a damaged file can take seconds.
        auto first = std::make_shared<Result>();
        AsyncSta(
            [first, path, px, icon = explained_ && !closed] {
                first->type = ShellTypeName(path);
                if (icon) GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &first->bmp);
            },
            [this, first] {
                type_ = first->type;
                if (!wic_) { wic_ = first->bmp; bmp_.Reset(); }
                host.Invalidate();
            });
        // A known failure already has a reason and an icon. Reopening the
        // same damaged input through a shell provider can stall this queue
        // for tens of seconds. Unrecognized files still get full extraction.
        if (closed || (explained_ && host.FallbackIssue() != PreviewIssue::NotShown)) return;
        AsyncSta(
            [res, path, px, cachedOnly = explained_] {
                int flags = SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK;
                if (cachedOnly) flags |= SIIGBF_INCACHEONLY;
                res->thumbnail = SUCCEEDED(GetShellImage(path, px, flags, &res->bmp)) && res->bmp;
                if (!res->thumbnail && !cachedOnly)
                    GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &res->bmp);
            },
            [this, res] {
                if (!wic_ || (res->thumbnail && !reader_)) { wic_ = res->bmp; bmp_.Reset(); }
                looked_ = true;
                if (res->thumbnail && (!explained_ || host.FallbackIssue() == PreviewIssue::NotShown) && !reader_) {
                    explained_ = false;   // Windows knows a picture of it: that is an answer too
                    outcome_ = L"Thumbnail preview";
                    AnnounceOutcome();
                }
                host.Invalidate();
            });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        if (reader_) MakeRows();
        if (!fmtTitle_) {
            fmtTitle_ = fil::MakeFormat(host, th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            fmtBody_ = fil::MakeFormat(host, th.uiFont, 13.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            if (fmtBody_) fmtBody_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.3f, 1.f);
            fmtRow_ = fil::MakeFormat(host, th.uiFont, 13.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        }
        if (wic_ && !bmp_) dc->CreateBitmapFromWicBitmap(wic_.Get(), nullptr, &bmp_);
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        if (!fmtTitle_ || !fmtBody_ || !br_) return;

        std::wstring lines;
        if (!exists_) {
            lines = KeptClosed(host.FallbackIssue()) ? outcome_ : L"This file is no longer here, or Windows can't reach it.";
        } else if (offline_) {
            lines = L"Make the file available offline in Explorer to preview it.";
        } else {
            std::wstring type = !type_.empty() ? type_ : file_.isDir ? L"Folder" : (file_.ext.empty() ? L"File" : ToLower(file_.ext) + L" file");
            // Windows may still have a picture of a file Pluto couldn't show: say nothing until that is known.
            const bool say = explained_ && (looked_ || host.FallbackIssue() != PreviewIssue::NotShown);
            lines = reader_ ? (facts_.about.empty() ? L"" : facts_.about + L"\n") + type : !say ? type : outcome_ + L"\n" + type;
            if (!file_.isDir) lines += L"  ·  " + FormatSize(file_.size);
            if (!reader_ && rc.bottom - rc.top >= 390.f) {
                lines += L"\nModified  " + FormatFileTime(file_.modified);
                lines += L"\nCreated  " + FormatFileTime(file_.created);
                size_t slash = PreviewIsolated() ? std::wstring::npos : file_.path.find_last_of(L'\\');
                if (slash != std::wstring::npos) lines += L"\n" + file_.path.substr(0, slash);
            }
        }
        float W = rc.right - rc.left, cx = rc.left + W / 2;
        ComPtr<IDWriteTextLayout> title, body;
        host.DWrite()->CreateTextLayout(file_.name.c_str(), UINT32(file_.name.size()), fmtTitle_.Get(), std::max(1.f, W - 48), 80.f, &title);
        host.DWrite()->CreateTextLayout(lines.c_str(), UINT32(lines.size()), fmtBody_.Get(), std::max(1.f, W - 48), 400.f, &body);
        DWRITE_TEXT_METRICS tm{}, bm{};
        if (title) title->GetMetrics(&tm);
        if (body) body->GetMetrics(&bm);

        const float available = std::max(0.f, rc.bottom - rc.top - 2 * ui::Tok::S3 - ui::Tok::Btn -
                                         ui::Tok::S4 - ui::Tok::S2 - ui::Tok::S5);
        const float titleHeight = std::min({tm.height, 80.f, available * 0.55f});
        const float bodyHeight = std::min(bm.height, available - titleHeight);
        const float rowsWanted = LayoutRows(W);
        // Facts first, then a smaller icon; what still doesn't fit is reached with the wheel.
        const float spare = available - titleHeight - bodyHeight - (rowsWanted > 0 ? ui::Tok::S4 : 0.f);
        float imgH = rowsWanted > 0 ? std::clamp(spare - rowsWanted, std::min(56.f, std::max(0.f, spare * .4f)), 128.f) : std::min(150.f, spare);
        if (imgH < 32.f) imgH = 0;   // too small to tell anything
        const float imgGap = imgH > 0 ? ui::Tok::S4 : 0.f;
        const float rowsH = rowsWanted > 0 ? std::max(0.f, std::min(rowsWanted, spare - imgH)) : 0.f;
        float blockH = imgH + imgGap + titleHeight + ui::Tok::S2 + bodyHeight + (rowsH > 0 ? ui::Tok::S4 + rowsH : 0.f) + ui::Tok::S5 + ui::Tok::Btn;
        float y = rc.top + std::max(ui::Tok::S3, (rc.bottom - rc.top - blockH) / 2);
        if (bmp_ && imgH > 0) {
            D2D1_SIZE_F s = bmp_->GetSize();
            float k = std::min(imgH / s.height, (W - 40) / s.width);
            if (s.width / host.Scale() < imgH) k = std::min(k, 1.0f);   // small icons: don't blow up
            float w = s.width * k, h = s.height * k;
            dc->DrawBitmap(bmp_.Get(), D2D1::RectF(cx - w / 2, y + (imgH - h) / 2, cx + w / 2, y + (imgH + h) / 2), 1.f,
                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        y += imgH + imgGap;
        br_->SetColor(th.text);
        dc->PushAxisAlignedClip(D2D1::RectF(rc.left, y, rc.right, y + titleHeight), D2D1_ANTIALIAS_MODE_ALIASED);
        if (title) dc->DrawTextLayout(D2D1::Point2F(rc.left + 24, y), title.Get(), br_.Get());
        dc->PopAxisAlignedClip();
        y += titleHeight + ui::Tok::S2;
        br_->SetColor(th.textDim);
        dc->PushAxisAlignedClip(D2D1::RectF(rc.left, y, rc.right, y + bodyHeight), D2D1_ANTIALIAS_MODE_ALIASED);
        if (body) dc->DrawTextLayout(D2D1::Point2F(rc.left + 24, y), body.Get(), br_.Get());
        dc->PopAxisAlignedClip();
        y += bodyHeight;
        if (rowsH > 0) { y += ui::Tok::S4; DrawRows(dc, D2D1::RectF(rc.left, y, rc.right, y + rowsH), th); y += rowsH; }
        y += ui::Tok::S5;

        // Buttons: [Open] (accent) [Open with…] [Show in folder], centred.
        const int count = W >= 365.f ? 3 : W >= 244.f ? 2 : 1;
        for (int i = count; i < 3; ++i) btn_[i].rect = {};
        if (fil::DrawButtonRow(dc, th, host, btn_, labels_, count, cx, y)) host.Invalidate();
        HWND focus = GetFocus();
        const float scale = host.Scale();
        for (int i = 0; i < 3; ++i) {
            if (!controls_[i]) continue;
            const auto& b = btn_[i].rect;
            RECT r{LONG(b.left * scale), LONG(b.top * scale), LONG(b.right * scale), LONG(b.bottom * scale)};
            if (!EqualRect(&r, &bounds_[i])) {
                bounds_[i] = r;
                SetWindowPos(controls_[i], nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOACTIVATE | SWP_NOZORDER | (IsRectEmpty(&r) ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
            }
            if (focus == controls_[i]) {
                br_->SetColor(th.text);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(b, ui::Tok::RadiusSm, ui::Tok::RadiusSm), br_.Get(), 2.f);
            }
        }
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        bool handled = false;
        if (msg == WM_MOUSEWHEEL && scroll_.Max() > 0) { if (scroll_.Wheel(wp)) host.Invalidate(); return true; }
        for (int i = 0; i < 3; ++i) {
            bool wasHover = btn_[i].hover, wasPressed = btn_[i].pressed;
            if (btn_[i].Track(msg, pt)) { Act(i); handled = true; }
            if (btn_[i].hover != wasHover || btn_[i].pressed != wasPressed) host.Invalidate();
            if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && btn_[i].pressed) handled = true;
        }
        return handled;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        for (auto& b : btn_) if (b.Hit(pt)) return LoadCursorW(nullptr, IDC_HAND);
        return nullptr;
    }
    void OnDeviceLost() override { bmp_.Reset(); br_.Reset(); }
    bool OnKey(UINT vk, bool ctrl, bool) override {
        if (vk == L'C' && ctrl && reader_) return false;
        if (scroll_.Max() <= 0 || !scroll_.Key(vk, ctrl)) return false;
        host.Invalidate();
        return true;
    }
    void BuildMenu(Menu& m) override { if (reader_) m.Add(1, L"Copy details"); }
    void OnMenu(UINT id) override {
        if (id != 1) return;
        std::wstring s = file_.name + L"\r\n" + (facts_.about.empty() ? L"" : facts_.about + L"\r\n");
        for (auto& r : facts_.rows) { std::wstring v = r.second; std::replace(v.begin(), v.end(), L'\n', L' '); s += r.first + L": " + v + L"\r\n"; }
        if (fil::CopyText(host.Window(), s)) host.SetStatusNote(L"Details copied");
    }
    void BuildInfo(std::vector<InfoSection>& out) override { for (auto& s : facts_.info) out.push_back(s); }
    void Close() override {
        if (canvas_) {
            RemoveWindowSubclass(canvas_, CanvasProc, 1);
            for (auto& control : controls_) {
                if (control) DestroyWindow(control);
                control = nullptr;
            }
            SetWindowTextW(canvas_, L"");
        }
        canvas_ = nullptr;
        bmp_.Reset(); wic_.Reset();
    }

private:
    inline static constexpr const wchar_t* labels_[3] = {L"Open", L"Open with…", L"Show in folder"};
    HWND canvas_ = nullptr, controls_[3]{};
    RECT bounds_[3]{};

    static LRESULT CALLBACK CanvasProc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        auto* self = reinterpret_cast<InfoCardPreviewer*>(data);
        if (msg == WM_KEYDOWN && (w == VK_LEFT || w == VK_RIGHT) && IsChild(h, GetFocus()) &&
            GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_SHIFT) >= 0) {
            HWND next = GetNextDlgTabItem(h, GetFocus(), w == VK_LEFT);
            if (next && IsChild(h, next)) SetFocus(next);
            return 0;
        }
        if (msg == WM_KEYDOWN && self->host.HostKey(static_cast<UINT>(w))) return 0;
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && l) {
            for (int i = 0; i < 3; ++i) if (self->controls_[i] == reinterpret_cast<HWND>(l)) {
                if (self->exists_) self->Act(i);
                return 0;
            }
        }
        return DefSubclassProc(h, msg, w, l);
    }

    void AnnounceOutcome() {
        host.SetStatus(outcome_);
        if (canvas_) {
            const auto name = file_.name + L" - " + outcome_;
            SetWindowTextW(canvas_, name.c_str());
            NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, canvas_, OBJID_CLIENT, CHILDID_SELF);
        }
    }
    void Act(int i) {
        std::wstring path = file_.path;
        static const wchar_t* names[3] = {L"open", L"open with", L"show in folder"};
        Log(L"info card: %s %s", names[i], path.c_str());
        // The protected viewer has a copy without the original's path: it asks Pluto, which asks the user before opening.
        if (i == 2 && !PreviewIsolated()) { fil::RevealInExplorer(path); return; }
        if (!PreviewIsolated() && fil::DryRun(std::wstring(names[i]) + L": " + path)) {
            host.SetStatus(std::wstring(L"Would ") + names[i] + L" " + file_.name);
            return;
        }
        // Open / Open with hide the preview first (like the title-bar button). Deferred: hiding
        // destroys this previewer, so never from inside our own OnMouse call.
        auto self = std::static_pointer_cast<InfoCardPreviewer>(shared_from_this());
        host.Post([self, i] {
            if (self->Cancelled()) return;
            self->host.HostAction(i == 0 ? L"open_default" : i == 1 ? L"open_with" : L"show_in_folder");
        });
    }

    // ---- facts under the name: names at the left, what they are at the right, the block in the middle
    struct Row { std::wstring name, value; ComPtr<IDWriteTextLayout> n, v; float y = 0, h = 0; };
    std::vector<Row> rows_;
    float rowsFor_ = -1, rowsHeight_ = 0, nameW_ = 0, valueW_ = 0;
    fil::Scroller scroll_;

    void MakeRows() {
        if (!rows_.empty() || facts_.rows.empty()) return;
        for (auto& [n, v] : facts_.rows) rows_.push_back({n, v, {}, {}});
        if (file_.modified.dwHighDateTime) rows_.push_back({L"Modified", FormatFileTime(file_.modified), {}, {}});
        if (file_.created.dwHighDateTime) rows_.push_back({L"Created", FormatFileTime(file_.created), {}, {}});
        if (const size_t slash = file_.path.find_last_of(L'\\'); slash != std::wstring::npos && !PreviewIsolated()) rows_.push_back({L"Folder", file_.path.substr(0, slash), {}, {}});
    }
    float LayoutRows(float W) {
        if (rows_.empty() || !fmtRow_) return 0;
        if (rowsFor_ == W) return rowsHeight_;
        rowsFor_ = W;
        nameW_ = valueW_ = 0;
        const float room = std::min(W - 48, 640.f);
        auto width = [](IDWriteTextLayout* l) { DWRITE_TEXT_METRICS m{}; if (l) l->GetMetrics(&m); return std::pair{m.widthIncludingTrailingWhitespace, m.height}; };
        for (auto& r : rows_) {
            r.n.Reset(); r.v.Reset();
            host.DWrite()->CreateTextLayout(r.name.c_str(), UINT32(r.name.size()), fmtRow_.Get(), std::max(1.f, room * .4f), 1000.f, &r.n);
            nameW_ = std::max(nameW_, std::ceil(width(r.n.Get()).first));
        }
        float y = 0;
        for (auto& r : rows_) {
            host.DWrite()->CreateTextLayout(r.value.c_str(), UINT32(r.value.size()), fmtRow_.Get(), std::max(1.f, room - nameW_ - kGap), 4000.f, &r.v);
            const auto [w, h] = width(r.v.Get());
            valueW_ = std::max(valueW_, std::ceil(w));
            r.y = y;
            r.h = std::max(h, width(r.n.Get()).second);
            y += r.h + 6;
        }
        return rowsHeight_ = std::max(0.f, y - 6);
    }
    void DrawRows(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, const Theme& th) {
        scroll_.content = rowsHeight_;
        scroll_.view = r.bottom - r.top;
        if (scroll_.Max() < 1) scroll_.content = scroll_.view;
        scroll_.Clamp();
        const float x = std::floor((r.left + r.right - nameW_ - kGap - valueW_) / 2);
        dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
        for (auto& row : rows_) {
            const float y = r.top + row.y - scroll_.y;
            if (y > r.bottom || y + row.h < r.top) continue;
            br_->SetColor(th.textDim);
            if (row.n) dc->DrawTextLayout(D2D1::Point2F(x, y), row.n.Get(), br_.Get());
            br_->SetColor(th.text);
            if (row.v) dc->DrawTextLayout(D2D1::Point2F(x + nameW_ + kGap, y), row.v.Get(), br_.Get());
        }
        dc->PopAxisAlignedClip();
        if (scroll_.Max() > 0) scroll_.DrawBar(dc, r, br_.Get(), th);
    }
    void Dump() {   // PLUTO_TEST_DUMP_INFO=1 (tests), the same lines as document pages write
        wchar_t v[4] = {};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) || v[0] != L'1') return;
        auto flat = [](std::wstring s) { for (wchar_t& c : s) if (c == L'\n') c = L'\u21B5'; return s; };
        Out(L"doc status = %s", facts_.status.c_str());
        Out(L"doc heading = %s", flat(facts_.about.empty() ? file_.name : facts_.about).c_str());
        for (auto& r : facts_.rows) Out(L"doc row = %s | %s | ", r.first.c_str(), flat(r.second).c_str());
        fil::DumpInfoForTest(*this);
    }

    static constexpr float kGap = 20;
    fil::card::Reader reader_ = nullptr;
    fil::card::Facts facts_;
    FileInfo file_;
    bool exists_ = true, offline_ = false;
    bool explained_ = false;             // outcome_ says why there is no preview
    bool looked_ = false;                // Windows was asked for a picture
    std::wstring outcome_;
    std::wstring type_;
    ComPtr<IWICBitmap> wic_;
    ComPtr<ID2D1Bitmap> bmp_;
    ComPtr<ID2D1SolidColorBrush> br_;
    ComPtr<IDWriteTextFormat> fmtTitle_, fmtBody_, fmtRow_;
    ui::Button btn_[3];
};

} // namespace

std::shared_ptr<Previewer> fil::card::Create(IHost& h, Reader reader) { return std::make_shared<InfoCardPreviewer>(h, reader); }

void RegisterInfoPreviewer() {
    PreviewerDesc d{L"files.info", kPrioInfo + 1, [](const FileInfo& f) { return !f.isDir; },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<InfoCardPreviewer>(h); }};
    d.category = nullptr;   // fallback: never switched off
    d.exts = nullptr;
    d.about = L"Any other file: shell thumbnail or icon, name, type, size, dates and folder, with Open, Open with… "
              L"and Show in folder buttons.";
    AddPreviewer(d);
}

} // namespace glimpse
