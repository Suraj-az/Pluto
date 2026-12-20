// Info card with actions - the last fallback for any file when the files module is compiled in:
// big thumbnail/icon, name, type, size, dates, and real buttons (Open / Open with… / Show in
// folder). Registered one notch above core's plain card (kPrioInfo + 1), which stays as the
// fallback for builds without this module.
#include "fil_common.h"
#include "ui/ui.h"
#include <shobjidl.h>
#include <oleacc.h>
#include <commctrl.h>
#include "ui/ui_accessible.h"
namespace glimpse {
namespace {

class InfoCardPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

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
        host.SetContentSize(int(600 * s), int(470 * s));
        for (auto& b : btn_) b.enabled = exists_;
        canvas_ = FindWindowExW(host.Window(), nullptr, L"PlutoCanvas", nullptr);
        AnnounceOutcome();
        if (canvas_ && SetWindowSubclass(canvas_, CanvasProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
            for (int i = 0; i < 3; ++i) {
                controls_[i] = ui::CreateAccessibleButton(canvas_, labels_[i], i + 1);
                if (controls_[i]) EnableWindow(controls_[i], exists_);
            }
        }
        SetReady();   // text is available right away; the image follows
        if (!exists_ || offline_) return;
        int px = int(256 * s);
        std::wstring path = f.path;
        struct Result { bool thumbnail = false; std::wstring type; ComPtr<IWICBitmap> bmp; };
        auto res = std::make_shared<Result>();
        AsyncSta(
            [res, path, px] {
                res->type = ShellTypeName(path);
                // Full thumbnail extraction is fine here: nothing better is coming.
                res->thumbnail = SUCCEEDED(GetShellImage(path, px, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &res->bmp)) && res->bmp;
                if (!res->thumbnail)
                    GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &res->bmp);
            },
            [this, res] {
                type_ = res->type; wic_ = res->bmp; bmp_.Reset();
                if (res->thumbnail && !explained_) { outcome_ = L"Thumbnail preview"; AnnounceOutcome(); }
                host.Invalidate();
            });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        if (!fmtTitle_) {
            fmtTitle_ = fil::MakeFormat(host, th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            fmtBody_ = fil::MakeFormat(host, th.uiFont, 13.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            if (fmtBody_) fmtBody_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.3f, 1.f);
        }
        if (wic_ && !bmp_) dc->CreateBitmapFromWicBitmap(wic_.Get(), nullptr, &bmp_);
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        if (!fmtTitle_ || !fmtBody_ || !br_) return;

        std::wstring lines;
        if (!exists_) {
            lines = L"Windows could not read this file.";
        } else if (offline_) {
            lines = L"Make the file available offline in Explorer to preview it.";
        } else {
            std::wstring type = !type_.empty() ? type_ : file_.isDir ? L"Folder" : (file_.ext.empty() ? L"File" : ToLower(file_.ext) + L" file");
            lines = !explained_ ? type : outcome_ + L"\n" + type;
            if (!file_.isDir) lines += L"  ·  " + FormatSize(file_.size);
            if (rc.bottom - rc.top >= 390.f) {
                lines += L"\nModified  " + FormatFileTime(file_.modified);
                lines += L"\nCreated  " + FormatFileTime(file_.created);
                size_t slash = file_.path.find_last_of(L'\\');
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
        float imgH = std::min(150.f, available - titleHeight - bodyHeight);
        float blockH = imgH + ui::Tok::S4 + titleHeight + ui::Tok::S2 + bodyHeight + ui::Tok::S5 + ui::Tok::Btn;
        float y = rc.top + std::max(ui::Tok::S3, (rc.bottom - rc.top - blockH) / 2);
        if (bmp_) {
            D2D1_SIZE_F s = bmp_->GetSize();
            float k = std::min(imgH / s.height, (W - 40) / s.width);
            if (s.width / host.Scale() < imgH) k = std::min(k, 1.0f);   // small icons: don't blow up
            float w = s.width * k, h = s.height * k;
            dc->DrawBitmap(bmp_.Get(), D2D1::RectF(cx - w / 2, y + (imgH - h) / 2, cx + w / 2, y + (imgH + h) / 2), 1.f,
                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        y += imgH + ui::Tok::S4;
        br_->SetColor(th.text);
        dc->PushAxisAlignedClip(D2D1::RectF(rc.left, y, rc.right, y + titleHeight), D2D1_ANTIALIAS_MODE_ALIASED);
        if (title) dc->DrawTextLayout(D2D1::Point2F(rc.left + 24, y), title.Get(), br_.Get());
        dc->PopAxisAlignedClip();
        y += titleHeight + ui::Tok::S2;
        br_->SetColor(th.textDim);
        dc->PushAxisAlignedClip(D2D1::RectF(rc.left, y, rc.right, y + bodyHeight), D2D1_ANTIALIAS_MODE_ALIASED);
        if (body) dc->DrawTextLayout(D2D1::Point2F(rc.left + 24, y), body.Get(), br_.Get());
        dc->PopAxisAlignedClip();
        y += bodyHeight + ui::Tok::S5;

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

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM) override {
        bool handled = false;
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
        if (i == 2) { fil::RevealInExplorer(path); return; }
        if (fil::DryRun(std::wstring(names[i]) + L": " + path)) {
            host.SetStatus(std::wstring(L"Would ") + names[i] + L" " + file_.name);
            return;
        }
        // Open / Open with hide the preview first (like the title-bar button). Deferred: hiding
        // destroys this previewer, so never from inside our own OnMouse call.
        auto self = std::static_pointer_cast<InfoCardPreviewer>(shared_from_this());
        host.Post([self, i] {
            if (self->Cancelled()) return;
            self->host.HostAction(i == 0 ? L"open_default" : L"open_with");
        });
    }

    FileInfo file_;
    bool exists_ = true, offline_ = false;
    bool explained_ = false;             // outcome_ says why there is no preview
    std::wstring outcome_;
    std::wstring type_;
    ComPtr<IWICBitmap> wic_;
    ComPtr<ID2D1Bitmap> bmp_;
    ComPtr<ID2D1SolidColorBrush> br_;
    ComPtr<IDWriteTextFormat> fmtTitle_, fmtBody_;
    ui::Button btn_[3];
};

} // namespace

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
