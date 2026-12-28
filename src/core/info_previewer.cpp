// Generic info card - the last fallback for any file: big thumbnail/icon, name, type, size, dates.
#include "ui/ui.h"
#include "registry.h"
#include "util.h"
#include <shobjidl.h>
#include <algorithm>

namespace glimpse {
namespace {

class InfoPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        file_ = f;
        exists_ = f.attrs != 0;
        summary_ = KeptClosed(host.FallbackIssue()) ? PreviewIssueText(host.FallbackIssue()) : !exists_ ? L"File unavailable" : OnlineOnly(f) ? L"File is offline" :
            host.FallbackIssue() != PreviewIssue::None ? PreviewIssueText(host.FallbackIssue()) : L"File details";
        host.SetStatus(summary_);
        float s = host.Scale();
        host.SetContentSize(int(600 * s), int(440 * s));
        SetReady();   // text is available right away; the image follows
        if (!exists_ || OnlineOnly(f) || KeptClosed(host.FallbackIssue())) return;
        int px = int(256 * s);
        std::wstring path = f.path;
        struct Result { std::wstring type; ComPtr<IWICBitmap> bmp; };
        auto res = std::make_shared<Result>();
        AsyncSta(
            [res, path, px] {
                res->type = ShellTypeName(path);
                // Full thumbnail extraction is fine here: nothing better is coming.
                if (FAILED(GetShellImage(path, px, SIIGBF_BIGGERSIZEOK, &res->bmp)))
                    GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &res->bmp);
            },
            [this, res] { type_ = res->type; wic_ = res->bmp; bmp_.Reset(); host.Invalidate(); });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        if (!fmtTitle_) {
            auto* dw = host.DWrite();
            dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, ui::Tok::Subtitle, L"", &fmtTitle_);
            dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, ui::Tok::Body, L"", &fmtBody_);
            fmtTitle_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmtBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmtTitle_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        }
        if (wic_ && !bmp_) dc->CreateBitmapFromWicBitmap(wic_.Get(), nullptr, &bmp_);
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(th.text, &br);

        float W = rc.right - rc.left, cx = rc.left + W / 2;
        float imgH = std::min(160.f, (rc.bottom - rc.top) * 0.4f);
        float y = rc.top + std::max(24.f, (rc.bottom - rc.top - imgH - 190) / 2);
        if (bmp_) {
            D2D1_SIZE_F s = bmp_->GetSize();
            float k = std::min(imgH / s.height, (W - 40) / s.width);
            float scale = host.Scale();
            if (s.width / scale < imgH) k = std::min(k, 1.0f); // small icons: don't blow up
            float w = s.width * k, h = s.height * k;
            dc->DrawBitmap(bmp_.Get(), D2D1::RectF(cx - w / 2, y + (imgH - h) / 2, cx + w / 2, y + (imgH + h) / 2), 1.f,
                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        y += imgH + 16;
        dc->DrawText(file_.name.c_str(), (UINT32)file_.name.size(), fmtTitle_.Get(),
                     D2D1::RectF(rc.left + 24, y, rc.right - 24, y + 56), br.Get());
        y += 60;

        std::wstring lines;
        if (!exists_) {
            lines = KeptClosed(host.FallbackIssue()) ? summary_ : L"Windows could not read this file.";
        } else {
            std::wstring type = !type_.empty() ? type_ : file_.isDir ? L"Folder" : (file_.ext.empty() ? L"File" : ToLower(file_.ext) + L" file");
            lines = summary_ + L"\n" + type;
            if (!file_.isDir) lines += L"  ·  " + FormatSize(file_.size);
            lines += L"\nModified  " + FormatFileTime(file_.modified);
            lines += L"\nCreated  " + FormatFileTime(file_.created);
            size_t slash = file_.path.find_last_of(L'\\');
            if (slash != std::wstring::npos) lines += L"\n" + file_.path.substr(0, slash);
        }
        br->SetColor(th.textDim);
        dc->DrawText(lines.c_str(), (UINT32)lines.size(), fmtBody_.Get(), D2D1::RectF(rc.left + 24, y, rc.right - 24, rc.bottom),
                     br.Get());
    }

    void OnDeviceLost() override { bmp_.Reset(); }

private:
    FileInfo file_;
    bool exists_ = true;
    std::wstring type_, summary_;
    ComPtr<IWICBitmap> wic_;
    ComPtr<ID2D1Bitmap> bmp_;
    ComPtr<IDWriteTextFormat> fmtTitle_, fmtBody_;
};

} // namespace

void RegisterCorePreviewers() {
    AddPreviewer({L"core.info", kPrioInfo, [](const FileInfo&) { return true; },
                  [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<InfoPreviewer>(h); }});
}

} // namespace glimpse
