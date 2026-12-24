// Project files previewer: Premiere Pro (.prproj), After Effects (.aep, .aepx) and Motion Graphics templates (.mogrt)
// shown as one scrollable report - header tile, summary chips, then sections (key/value lists and tables, the
// project panel as an indented tree). Media paths are links (click = show in Explorer, double-click the row =
// preview the file in Pluto); files that don't exist are red and counted in the title status.
#include "proj_doc.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/registry.h"
#include "core/util.h"
#include "ui/ui.h"
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace glimpse {
namespace {

using namespace proj;
namespace Tok = ui::Tok;

constexpr float kTile = 48, kChipH = 26, kHeadH = 28, kRowH = Tok::RowH, kKvH = 28, kSecTitleH = 24, kIndent = 18;

D2D1_COLOR_F Rgb(uint32_t c, float a = 1.f) {
    return D2D1::ColorF(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, a);
}
D2D1_COLOR_F Bad(const Theme& th) { return th.critical; }

bool DryRun(const std::wstring& what) {
    wchar_t v[8] = {};
    if (GetEnvironmentVariableW(L"PLUTO_FILES_DRYRUN", v, 8) && v[0] == L'1') { Out(L"project: would %s", what.c_str()); return true; }
    Log(L"project: %s", what.c_str());
    return false;
}

bool CopyText(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (g) {
        if (void* p = GlobalLock(g)) { memcpy(p, text.c_str(), bytes); GlobalUnlock(g); ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr; }
        if (!ok) GlobalFree(g);
    }
    CloseClipboard();
    Log(L"project: copied %zu chars%s", text.size(), ok ? L"" : L" (FAILED)");
    return ok;
}

// Explorer with the file selected; for a missing file the nearest folder that still exists.
void Reveal(const std::wstring& path, bool exists) {
    if (exists) {
        if (DryRun(L"reveal in Explorer: " + path)) return;
        if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str())) { SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0); ILFree(pidl); }
        return;
    }
    std::wstring d = DirOf(path);
    while (!d.empty() && GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES) d = DirOf(d);
    if (d.empty() || DryRun(L"open nearest folder: " + d)) return;
    ShellExecuteW(nullptr, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

enum Kind { kPremiere, kAfterEffects, kMogrt, kHip };
enum : UINT { kMiPreview = 1, kMiReveal, kMiCopyPath, kMiCopyMissing, kMiCopyReport };

class ProjectPreviewer final : public Previewer {
public:
    ProjectPreviewer(IHost& h, Kind k) : Previewer(h), kind_(k) {}

    void Open(const FileInfo& f) override {
        file_ = f;
        float s = host.Scale();
        host.SetContentSize(int(960 * s), int(740 * s));
        struct R { Doc doc; std::wstring err; bool ok = false; ComPtr<IWICBitmap> thumb; };
        auto r = std::make_shared<R>();
        std::wstring path = f.path;
        Kind kind = kind_;
        IWICImagingFactory* wic = host.WIC();
        int thumbPx = int(480 * s);
        Async(
            [this, r, path, kind, wic, thumbPx] {
                auto cancelled = [this] { return Cancelled(); };
                r->ok = kind == kPremiere ? ParsePremiere(path, r->doc, cancelled, r->err)
                      : kind == kAfterEffects ? ParseAfterEffects(path, r->doc, cancelled, r->err)
                      : kind == kHip ? ParseHip(path, r->doc, cancelled, r->err)
                      : ParseMogrt(path, r->doc, cancelled, r->err);
                if (r->ok && !r->doc.thumb.empty()) r->thumb = DecodeThumb(wic, r->doc.thumb, thumbPx);
                r->doc.thumb.clear();
                r->doc.thumb.shrink_to_fit();
            },
            [this, r] {
                if (!r->ok) { host.Fail(r->err.empty() ? L"unreadable project" : r->err); return; }
                doc_ = std::move(r->doc);
                thumbWic_ = r->thumb;
                checking_ = !doc_.media.empty();
                UpdateStatus();
                SetReady();
                DumpInfoForTest();
                if (checking_) StartCheck();
            });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        if (!Ensure(dc)) return;
        if (thumbWic_ && !thumb_) dc->CreateBitmapFromWicBitmap(thumbWic_.Get(), nullptr, &thumb_);
        ui::Painter p(dc, th, host.DWrite());
        float W = rc.right - rc.left, H = rc.bottom - rc.top;
        float m = W > 640 ? Tok::S5 : Tok::S4;
        hits_.clear();
        links_.clear();
        view_ = H;
        float y = rc.top + Tok::S5 - scroll_;

        // ---- header: tile + title + subtitle
        D2D1_RECT_F tile = D2D1::RectF(m, y, m + kTile, y + kTile);
        p.FillRound(tile, Tok::Radius, th.selection);
        DrawStr(dc, doc_.badge, fTile_.Get(), tile, th.accent);
        float tx = m + kTile + Tok::S3;
        DrawStr(dc, doc_.title, fTitle_.Get(), D2D1::RectF(tx, y - 2, rc.right - m, y + 26), th.text);
        DrawStr(dc, doc_.subtitle, fCell_.Get(), D2D1::RectF(tx, y + 26, rc.right - m, y + 48), th.textDim);
        y += kTile + Tok::S4;

        if (thumb_) {
            D2D1_SIZE_F s = thumb_->GetSize();
            float maxW = std::min(W - 2 * m, 480.f), k = std::min(maxW / s.width, 270.f / s.height);
            k = std::min(k, 1.f / host.Scale() * 2);   // never blow a small thumbnail up more than 2x
            float w = s.width * k, h = s.height * k;
            D2D1_RECT_F r = D2D1::RectF(m, y, m + w, y + h);
            p.FillRound(r, Tok::Radius, th.canvas);
            dc->DrawBitmap(thumb_.Get(), r, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            p.StrokeRound(r, Tok::Radius, th.border);
            y += h + Tok::S4;
        }
        if (!doc_.warning.empty()) {
            DrawStr(dc, doc_.warning, fCell_.Get(), D2D1::RectF(m, y, rc.right - m, y + 22), th.caution);
            y += 22 + Tok::S2;
        }

        // ---- chips
        float cx = m;
        for (auto& c : doc_.chips) {
            float w = p.MeasureText(c.text, Tok::TextSm) + 2 * Tok::S3;
            if (cx + w > rc.right - m && cx > m) { cx = m; y += kChipH + Tok::S2; }
            D2D1_RECT_F r = D2D1::RectF(cx, y, cx + w, y + kChipH);
            p.FillRound(r, kChipH / 2, c.bad ? ui::WithAlpha(Bad(th), 0.16f) : ui::WithAlpha(th.subtleHover, th.subtleHover.a * 1.5f));
            DrawStr(dc, c.text, fChip_.Get(), r, c.bad ? Bad(th) : th.text);
            cx += w + Tok::S2;
        }
        y += kChipH + Tok::S5;

        // ---- sections
        for (size_t si = 0; si < doc_.sections.size(); ++si) {
            Section& sec = doc_.sections[si];
            float secH = SectionHeight(sec);
            if (y > rc.bottom || y + secH < rc.top) { y += secH + Tok::S5; continue; }
            DrawSection(dc, p, th, sec, int(si), m, rc, y);
            y += secH + Tok::S5;
        }
        content_ = y + scroll_ - rc.top;
        float maxS = std::max(0.f, content_ - view_);
        if (scroll_ > maxS) { scroll_ = maxS; host.Invalidate(); }
        // scroll bar
        if (content_ > view_ + 1) {
            float h = std::max(28.f, H * view_ / content_);
            float t = rc.top + (H - h) * (scroll_ / std::max(1.f, maxS));
            p.FillRound(D2D1::RectF(rc.right - 7, t + 2, rc.right - 3, t + h - 2), 2, ui::WithAlpha(th.textDim, 0.45f));
        }
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        switch (msg) {
        case WM_MOUSEWHEEL: {
            UINT lines = 3;
            SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
            float step = lines == WHEEL_PAGESCROLL ? view_ * 0.9f : std::max(1u, lines) * 32.f;
            ScrollBy(-GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA) * step);
            return true;
        }
        case WM_MOUSEMOVE: {
            int hs = -1, hr = -1, ls = -1, lr = -1;
            if (const Hit* h = HitAt(pt)) { hs = h->sec; hr = h->row; }
            if (const Hit* l = LinkAt(pt)) { ls = l->sec; lr = l->row; }
            if (hs != hoverSec_ || hr != hoverRow_ || ls != linkSec_ || lr != linkRow_) {
                hoverSec_ = hs; hoverRow_ = hr; linkSec_ = ls; linkRow_ = lr;
                host.Invalidate();
            }
            return false;
        }
        case WM_MOUSELEAVE:
            hoverSec_ = hoverRow_ = linkSec_ = linkRow_ = -1;
            host.Invalidate();
            return false;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            const Hit* h = HitAt(pt);
            selSec_ = h ? h->sec : -1;
            selRow_ = h ? h->row : -1;
            LogDebug(L"project: button at %.0f,%.0f -> section %d row %d", pt.x, pt.y, selSec_, selRow_);
            host.Invalidate();
            if (msg == WM_LBUTTONDOWN)
                if (const Hit* l = LinkAt(pt)) { RevealRow(l->sec, l->row); return true; }
            return h != nullptr;
        }
        case WM_LBUTTONDBLCLK: {
            const Hit* h = HitAt(pt);
            if (!h) return false;   // empty area: host toggles fullscreen
            PreviewRow(h->sec, h->row);
            return true;
        }
        }
        return false;
    }

    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return LinkAt(pt) ? LoadCursorW(nullptr, IDC_HAND) : nullptr; }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (keys::Is(L"doc.copy", vk, ctrl, shift)) {
            if (const Row* r = SelRow()) CopyText(host.Window(), r->path.empty() ? RowText(*r) : r->path);
            return SelRow() != nullptr;
        }
        if (keys::Is(L"doc.page_down", vk, ctrl, shift)) { ScrollBy(view_ * 0.9f); return true; }
        if (keys::Is(L"doc.page_up", vk, ctrl, shift)) { ScrollBy(-view_ * 0.9f); return true; }
        if (keys::Is(L"doc.top", vk, ctrl, shift)) { ScrollBy(-1e9f); return true; }
        if (keys::Is(L"doc.bottom", vk, ctrl, shift)) { ScrollBy(1e9f); return true; }
        if (ctrl && vk == VK_DOWN) { ScrollBy(64); return true; }   // Ctrl+arrows reach previewers (host keeps plain arrows)
        if (ctrl && vk == VK_UP) { ScrollBy(-64); return true; }
        return false;
    }

    void BuildMenu(Menu& m) override {
        const Row* r = SelRow();
        bool hasPath = r && !r->path.empty();
        bool exists = hasPath && Exists(*r, false);
        if (hasPath) {
            m.Add(kMiPreview, L"Preview " + BaseNameOf(r->path), nullptr, exists);
            m.Add(kMiReveal, exists ? L"Show in Explorer" : L"Open nearest folder");
        }
        // "Copy media path": the host appends its own "Copy path" (the project file's) right below.
        m.Add(kMiCopyPath, hasPath ? L"Copy media path" : L"Copy row", keys::First(L"doc.copy"), r != nullptr);
        m.Separator();
        m.Add(kMiCopyReport, L"Copy list as text");
        if (missing_) m.Add(kMiCopyMissing, Format(L"Copy missing media (%d)", missing_));
    }
    void OnMenu(UINT id) override {
        const Row* r = SelRow();
        switch (id) {
        case kMiPreview: if (r) PreviewRow(selSec_, selRow_); break;
        case kMiReveal: if (r) RevealRow(selSec_, selRow_); break;
        case kMiCopyPath: if (r) CopyText(host.Window(), r->path.empty() ? RowText(*r) : r->path); break;
        case kMiCopyReport: CopyText(host.Window(), ReportText()); break;
        case kMiCopyMissing: CopyText(host.Window(), MissingText()); break;
        }
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        InfoSection coverage{L"Inspection", {}};
        coverage.rows.push_back({L"Coverage", doc_.warning.empty() ? L"Project metadata inspected" : doc_.warning});
        out.push_back(std::move(coverage));
        for (auto& s : doc_.info) out.push_back(s);
        if (doc_.media.empty()) return;
        InfoSection ms;
        ms.title = L"Media check";
        ms.rows.push_back({L"Referenced files", Group(doc_.media.size())});
        if (checking_) { ms.rows.push_back({L"Status", L"checking…"}); out.push_back(std::move(ms)); return; }
        ms.rows.push_back({L"Missing", Group(uint64_t(missing_))});
        if (unchecked_) ms.rows.push_back({L"Not checked", Group(uint64_t(unchecked_)) + L" (remote, inaccessible or check limit)"});
        int n = 0;
        for (auto& m : doc_.media)
            if (m.state == MediaRef::Missing && n++ < 30) ms.rows.push_back({L"Missing", m.path, true, DirOf(m.path)});
        out.push_back(std::move(ms));
        // ---- 2.2 advanced: the media by type and by where it lives, relinked copies, the report's sections
        InfoSection ad{L"Media details", {}, true};
        std::map<std::wstring, int> exts, roots;
        int moved = 0;
        for (auto& m : doc_.media) {
            size_t slash = m.path.find_last_of(L"\\/"), dot = m.path.find_last_of(L'.');
            std::wstring e = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? ToLower(m.path.substr(dot + 1)) : L"(none)";
            if (e.size() <= 8) ++exts[e];
            // root: the drive / share plus the first folder ("D:\Footage", "\\nas\media")
            std::wstring r = m.path;
            size_t start = r.rfind(L"\\\\", 0) == 0 ? r.find(L'\\', 2) : r.find(L'\\');
            size_t cut = start == std::wstring::npos ? std::wstring::npos : r.find(L'\\', start + 1);
            if (cut != std::wstring::npos) r.resize(cut);
            ++roots[r];
            if (m.state == MediaRef::Found && !m.foundAt.empty() && m.foundAt != m.path) ++moved;
        }
        auto top = [](const std::map<std::wstring, int>& mp, size_t k) {
            std::vector<std::pair<int, std::wstring>> v;
            for (auto& [s, c] : mp) v.push_back({c, s});
            std::sort(v.rbegin(), v.rend());
            std::wstring o;
            for (size_t i = 0; i < v.size() && i < k; ++i) o += (o.empty() ? L"" : L", ") + v[i].second + L" " + Group(uint64_t(v[i].first));
            if (v.size() > k) o += Format(L", %zu more", v.size() - k);
            return o;
        };
        ad.rows.push_back({L"File types", top(exts, 8)});
        ad.rows.push_back({L"Locations", top(roots, 5)});
        if (moved) ad.rows.push_back({L"Found elsewhere", Group(uint64_t(moved)) + L" (next to the project, not at the stored path)"});
        std::wstring secs;
        for (auto& s : doc_.sections) secs += (secs.empty() ? L"" : L", ") + s.title + Format(L" %zu", s.rows.size() + s.hiddenRows + s.kv.size());
        if (!secs.empty()) ad.rows.push_back({L"Report", secs});
        out.push_back(std::move(ad));
    }

    void OnDeviceLost() override { br_.Reset(); thumb_.Reset(); }
    void Close() override {
        doc_ = Doc{};
        thumb_.Reset();
        thumbWic_.Reset();
    }

private:
    struct Hit { int sec, row; D2D1_RECT_F rc; };

    static ComPtr<IWICBitmap> DecodeThumb(IWICImagingFactory* wic, const std::string& bytes, int maxPx) {
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        if (FAILED(wic->CreateStream(&st)) ||
            FAILED(st->InitializeFromMemory((BYTE*)bytes.data(), DWORD(bytes.size()))) ||
            FAILED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) ||
            FAILED(dec->GetFrame(0, &fr)))
            return nullptr;
        UINT w = 0, h = 0;
        fr->GetSize(&w, &h);
        if (!w || !h) return nullptr;
        double k = std::min(1.0, double(maxPx) / w);   // decode at display size
        ComPtr<IWICBitmapScaler> sc;
        ComPtr<IWICFormatConverter> cv;
        ComPtr<IWICBitmap> bmp;
        if (FAILED(wic->CreateBitmapScaler(&sc)) ||
            FAILED(sc->Initialize(fr.Get(), std::max(1u, UINT(w * k)), std::max(1u, UINT(h * k)), WICBitmapInterpolationModeFant)) ||
            FAILED(wic->CreateFormatConverter(&cv)) ||
            FAILED(cv->Initialize(sc.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(wic->CreateBitmapFromSource(cv.Get(), WICBitmapCacheOnLoad, &bmp)))
            return nullptr;
        return bmp;
    }

    bool Ensure(ID2D1DeviceContext* dc) {
        const Theme& th = host.GetTheme();
        auto mk = [&](const wchar_t* fam, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT al) {
            ComPtr<IDWriteTextFormat> f;
            if (FAILED(host.DWrite()->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, L"", &f)))
                return f;
            f->SetTextAlignment(al);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            host.DWrite()->CreateEllipsisTrimmingSign(f.Get(), &ell);
            f->SetTrimming(&tr, ell.Get());
            return f;
        };
        if (!fCell_) {
            auto L = DWRITE_TEXT_ALIGNMENT_LEADING;
            fTitle_ = mk(th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, L);
            fTile_ = mk(th.uiFont, 18.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            fSec_ = mk(th.uiFont, Tok::TextTitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, L);
            fCell_ = mk(th.uiFont, Tok::Text, DWRITE_FONT_WEIGHT_NORMAL, L);
            fCellB_ = mk(th.uiFont, Tok::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, L);
            fCellR_ = mk(th.uiFont, Tok::Text, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
            fMono_ = mk(th.monoFont, Tok::TextSm, th.monoWeight, L);
            fMonoR_ = mk(th.monoFont, Tok::TextSm, th.monoWeight, DWRITE_TEXT_ALIGNMENT_TRAILING);
            fHead_ = mk(th.uiFont, Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, L);
            fHeadR_ = mk(th.uiFont, Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
            fChip_ = mk(th.uiFont, Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
            fIcon_ = mk(th.iconFont, 14.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        dc_ = dc;
        return fCell_ && br_;
    }

    void DrawStr(ID2D1DeviceContext* dc, const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& r, D2D1_COLOR_F c) {
        if (s.empty() || !f || r.right <= r.left) return;
        br_->SetColor(c);
        dc->DrawText(s.c_str(), UINT32(s.size()), f, r, br_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // Column x ranges for a table at [x0, x1]; optional columns are dropped when the flexible one gets too narrow.
    std::vector<std::pair<float, float>> ColumnsFor(const Section& s, float x0, float x1) const {
        size_t n = s.cols.size();
        std::vector<bool> on(n, true);
        auto flexW = [&] {
            float fixed = 0;
            int flex = 0, shown = 0;
            for (size_t i = 0; i < n; ++i) if (on[i]) { ++shown; if (s.cols[i].width > 0) fixed += s.cols[i].width; else ++flex; }
            float avail = (x1 - x0) - fixed - Tok::S3 * std::max(0, shown - 1);
            return flex ? avail / flex : avail;
        };
        for (size_t i = n; i-- > 0 && flexW() < 180;) if (s.cols[i].optional) on[i] = false;
        float fw = std::max(90.f, flexW());
        std::vector<std::pair<float, float>> out(n, {0.f, 0.f});
        float x = x0;
        for (size_t i = 0; i < n; ++i) {
            if (!on[i]) continue;
            float w = s.cols[i].width > 0 ? s.cols[i].width : fw;
            out[i] = {x, std::min(x + w, x1)};
            x += w + Tok::S3;
        }
        return out;
    }

    float SectionHeight(const Section& s) const {
        float h = kSecTitleH + Tok::S2;
        if (s.cols.empty()) return h + s.kv.size() * kKvH;
        h += kHeadH + s.rows.size() * kRowH;
        if (s.hiddenRows) h += kRowH;
        return h;
    }

    void DrawSection(ID2D1DeviceContext* dc, ui::Painter& p, const Theme& th, Section& s, int si, float m,
                     const D2D1_RECT_F& rc, float y) {
        float x1 = rc.right - m;
        DrawStr(dc, s.title, fSec_.Get(), D2D1::RectF(m, y, x1, y + kSecTitleH), th.text);
        if (!s.badge.empty()) {
            float tw = p.MeasureText(s.title, Tok::TextTitle, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            DrawStr(dc, s.badge, fHead_.Get(), D2D1::RectF(m + tw + Tok::S2, y, x1, y + kSecTitleH), s.badBadge ? Bad(th) : th.textDim);
        }
        y += kSecTitleH + Tok::S2;
        if (s.cols.empty()) {
            for (auto& kv : s.kv) {
                if (y + kKvH >= rc.top && y <= rc.bottom) {
                    DrawStr(dc, kv.first, fCell_.Get(), D2D1::RectF(m, y, m + 150, y + kKvH), th.textDim);
                    DrawStr(dc, kv.second, fCell_.Get(), D2D1::RectF(m + 150 + Tok::S3, y, x1, y + kKvH), th.text);
                }
                y += kKvH;
            }
            return;
        }
        auto cols = ColumnsFor(s, m, x1);
        // header
        if (y + kHeadH >= rc.top) {
            for (size_t c = 0; c < s.cols.size(); ++c) {
                if (cols[c].second <= cols[c].first) continue;
                float l = cols[c].first + (c == 0 ? 26.f : 0.f);
                DrawStr(dc, s.cols[c].title, s.cols[c].right ? fHeadR_.Get() : fHead_.Get(), D2D1::RectF(l, y, cols[c].second, y + kHeadH), th.textDim);
            }
            p.FillRound(D2D1::RectF(m, y + kHeadH - 1, x1, y + kHeadH), 0, th.border);
        }
        y += kHeadH;
        size_t first = y < rc.top ? size_t((rc.top - y) / kRowH) : 0;
        for (size_t i = first; i < s.rows.size(); ++i) {
            float ry = y + i * kRowH;
            if (ry > rc.bottom) break;
            Row& r = s.rows[i];
            D2D1_RECT_F rr = D2D1::RectF(m - Tok::S2, ry + 1, x1 + Tok::S2, ry + kRowH - 1);
            bool hover = hoverSec_ == si && hoverRow_ == int(i), sel = selSec_ == si && selRow_ == int(i);
            if (!r.header) {
                hits_.push_back({si, int(i), rr});
                p.ListRow(rr, hover, sel);
            }
            bool missing = r.media >= 0 && size_t(r.media) < doc_.media.size() && doc_.media[size_t(r.media)].state == MediaRef::Missing;
            for (size_t c = 0; c < r.cells.size() && c < s.cols.size(); ++c) {
                float l = cols[c].first, rgt = cols[c].second;
                if (rgt <= l) continue;
                const Cell& cell = r.cells[c];
                if (c == 0) {
                    l += std::min(r.indent, 16) * kIndent;
                    if (r.icon) {
                        D2D1_COLOR_F ic = missing ? Bad(th) : r.iconColor ? Rgb(r.iconColor) : th.textDim;
                        wchar_t g[2] = {r.icon, 0};
                        DrawStr(dc, g, fIcon_.Get(), D2D1::RectF(l, ry, l + 20, ry + kRowH), ic);
                    }
                    l += 26;
                }
                if (cell.swatch) {
                    D2D1_RECT_F sw = D2D1::RectF(l, ry + kRowH / 2 - 7, l + 14, ry + kRowH / 2 + 7);
                    p.FillRound(sw, 3, Rgb(cell.swatch & 0xFFFFFF));
                    p.StrokeRound(sw, 3, th.border);
                    l += 14 + Tok::S2;
                }
                D2D1_COLOR_F col = (cell.style & kBad) || (missing && (c == 0 || cell.link)) ? Bad(th)
                                 : (cell.style & kDim) ? th.textDim : th.text;
                bool right = s.cols[c].right;
                IDWriteTextFormat* f = (cell.style & kMono) ? (right ? fMonoR_.Get() : fMono_.Get())
                                     : (cell.style & kBold) || r.header ? fCellB_.Get() : right ? fCellR_.Get() : fCell_.Get();
                D2D1_RECT_F tr = D2D1::RectF(l, ry, rgt, ry + kRowH);
                std::wstring text = cell.text;
                if (cell.link && missing) text = L"Missing  ·  " + text;
                if (cell.link && !text.empty()) {
                    links_.push_back({si, int(i), tr});
                    if (linkSec_ == si && linkRow_ == int(i)) {
                        // hovered link: accent + underline
                        ComPtr<IDWriteTextLayout> tl;
                        host.DWrite()->CreateTextLayout(text.c_str(), UINT32(text.size()), f, rgt - l, kRowH, &tl);
                        if (tl) {
                            tl->SetUnderline(TRUE, DWRITE_TEXT_RANGE{0, UINT32(text.size())});
                            br_->SetColor(missing ? Bad(th) : th.accent);
                            dc->DrawTextLayout(D2D1::Point2F(l, ry), tl.Get(), br_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                            continue;
                        }
                    }
                }
                DrawStr(dc, text, f, tr, col);
            }
        }
        if (s.hiddenRows) {
            float ry = y + s.rows.size() * kRowH;
            DrawStr(dc, L"… and " + Group(s.hiddenRows) + L" more", fCell_.Get(), D2D1::RectF(m + 26, ry, x1, ry + kRowH), th.textDim);
        }
    }

    const Hit* HitAt(D2D1_POINT_2F pt) const {
        for (auto& h : hits_) if (ui::InRect(h.rc, pt)) return &h;
        return nullptr;
    }
    const Hit* LinkAt(D2D1_POINT_2F pt) const {
        for (auto& h : links_) if (ui::InRect(h.rc, pt)) return &h;
        return nullptr;
    }
    const Row* RowOf(int s, int r) const {
        if (s < 0 || size_t(s) >= doc_.sections.size()) return nullptr;
        auto& rows = doc_.sections[size_t(s)].rows;
        return r >= 0 && size_t(r) < rows.size() ? &rows[size_t(r)] : nullptr;
    }
    const Row* SelRow() const { return RowOf(selSec_, selRow_); }
    // askOthers: false for the menu. A path on another computer counts as there, and is looked at once a command is chosen.
    bool Exists(const Row& r, bool askOthers = true) const {
        if (r.media >= 0 && size_t(r.media) < doc_.media.size()) {
            const MediaRef& m = doc_.media[size_t(r.media)];
            if (m.state == MediaRef::Found) return true;
            if (m.state == MediaRef::Missing) return false;
        }
        if (!askOthers && !OnLocalDrive(r.path)) return !RootOf(r.path).empty();
        return GetFileAttributesW(r.path.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    std::wstring ExistingPath(const Row& r) const {
        if (r.media >= 0 && size_t(r.media) < doc_.media.size() && !doc_.media[size_t(r.media)].foundAt.empty())
            return doc_.media[size_t(r.media)].foundAt;
        return r.path;
    }
    void RevealRow(int s, int row) {
        const Row* r = RowOf(s, row);
        if (!r || r->path.empty()) return;
        bool ex = Exists(*r);
        Reveal(ex ? ExistingPath(*r) : r->path, ex);
    }
    void PreviewRow(int s, int row) {
        const Row* r = RowOf(s, row);
        if (!r || r->path.empty() || !Exists(*r)) return;
        std::wstring path = ExistingPath(*r);
        Log(L"project: sub-preview %s", path.c_str());
        auto self = std::static_pointer_cast<ProjectPreviewer>(shared_from_this());
        host.Post([self, path] { if (!self->Cancelled()) self->host.PreviewPath(path); });   // replaces this previewer
    }
    void ScrollBy(float d) {
        float maxS = std::max(0.f, content_ - view_);
        float n = std::clamp(scroll_ + d, 0.f, maxS);
        if (n != scroll_) { scroll_ = n; host.Invalidate(); }
    }

    std::wstring RowText(const Row& r) const {
        std::wstring t;
        for (auto& c : r.cells) { if (!t.empty()) t += L'\t'; t += c.text; }
        if (r.media >= 0 && size_t(r.media) < doc_.media.size() && doc_.media[size_t(r.media)].state == MediaRef::Missing) t += L"\tMISSING";
        return t;
    }
    std::wstring ReportText() const {
        std::wstring t = doc_.title + L"\r\n" + doc_.subtitle + L"\r\n";
        for (auto& c : doc_.chips) t += L"  " + c.text + L"\r\n";
        for (auto& s : doc_.sections) {
            t += L"\r\n" + s.title + (s.badge.empty() ? L"" : L" (" + s.badge + L")") + L"\r\n";
            for (auto& kv : s.kv) t += kv.first + L":\t" + kv.second + L"\r\n";
            if (!s.cols.empty()) {
                std::wstring h;
                for (auto& c : s.cols) { if (!h.empty()) h += L'\t'; h += c.title; }
                t += h + L"\r\n";
            }
            for (auto& r : s.rows) t += std::wstring(size_t(std::min(r.indent, 16)) * 2, L' ') + RowText(r) + L"\r\n";
        }
        return t;
    }
    std::wstring MissingText() const {
        std::wstring t;
        for (auto& m : doc_.media) if (m.state == MediaRef::Missing) t += m.path + L"\r\n";
        return t;
    }

    void UpdateStatus() {
        std::wstring st = doc_.app;
        if (!doc_.countsStatus.empty()) st += L"  ·  " + doc_.countsStatus;
        st += doc_.warning.empty() ? L"  ·  Metadata inspected" : L"  ·  Partial inspection";
        if (checking_) st += L"  ·  checking media…";
        else if (missing_) st += L"  ·  " + Group(uint64_t(missing_)) + L" missing";
        if (!checking_ && unchecked_) st += L"  ·  " + Group(unchecked_) + L" unchecked";
        host.SetStatus(st);
    }

    void StartCheck() {
        auto refs = std::make_shared<std::vector<MediaRef>>(doc_.media);
        Async([this, refs] { CheckMedia(*refs, [this] { return Cancelled(); }); },
              [this, refs] {
                  doc_.media = std::move(*refs);
                  checking_ = false;
                  missing_ = 0;
                  unchecked_ = 0;
                  for (auto& m : doc_.media) { missing_ += m.state == MediaRef::Missing; unchecked_ += m.state == MediaRef::Unknown; }
                  ApplyCheck();
                  UpdateStatus();
                  host.InfoChanged();
                  host.Invalidate();
                  DumpInfoForTest();
              });
    }
    void ApplyCheck() {
        auto isMissing = [&](const Row& r) {
            return r.media >= 0 && size_t(r.media) < doc_.media.size() && doc_.media[size_t(r.media)].state == MediaRef::Missing;
        };
        for (auto& s : doc_.sections) {
            bool table = !s.rows.empty() && !s.cols.empty() && s.cols.back().title == L"Path";
            if (!table) continue;
            size_t miss = 0;
            for (auto& r : s.rows) miss += isMissing(r);
            if (!miss) continue;
            // Media tables: missing files first (the tree keeps the project's order).
            std::stable_sort(s.rows.begin(), s.rows.end(), [&](const Row& a, const Row& b) { return isMissing(a) > isMissing(b); });
            s.badge += L"  ·  " + Group(miss) + L" missing";
            s.badBadge = true;
        }
        if (missing_) doc_.chips.insert(doc_.chips.begin(), Chip{Plural(uint64_t(missing_), L"missing file", L"missing files"), true});
        selSec_ = selRow_ = -1;
    }

    // PLUTO_TEST_DUMP_INFO=1: print BuildInfo to the test output (the info panel itself is host UI).
    void DumpInfoForTest() {
        wchar_t v[4] = {};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) || v[0] != L'1') return;
        std::vector<InfoSection> secs;
        BuildInfo(secs);
        for (auto& s : secs) {
            Out(L"info [%s]", s.title.c_str());
            for (auto& r : s.rows) Out(L"info   %s = %s%s", r.key.c_str(), r.value.c_str(), r.link.empty() ? L"" : L"  (link)");
        }
    }

    Kind kind_;
    FileInfo file_;
    Doc doc_;
    bool checking_ = false;
    int missing_ = 0, unchecked_ = 0;
    ComPtr<IWICBitmap> thumbWic_;
    ComPtr<ID2D1Bitmap> thumb_;
    ComPtr<ID2D1SolidColorBrush> br_;
    ComPtr<IDWriteTextFormat> fTitle_, fTile_, fSec_, fCell_, fCellB_, fCellR_, fMono_, fMonoR_, fHead_, fHeadR_, fChip_, fIcon_;
    ID2D1DeviceContext* dc_ = nullptr;
    std::vector<Hit> hits_, links_;
    float scroll_ = 0, content_ = 0, view_ = 0;
    int hoverSec_ = -1, hoverRow_ = -1, selSec_ = -1, selRow_ = -1, linkSec_ = -1, linkRow_ = -1;
};

} // namespace

void RegisterProjectPreviewers() {
    proj::RegisterPureRef();
    PreviewerDesc pr{L"project.premiere", kPrioDocument, [](const FileInfo& f) { return !f.isDir && f.ext == L"prproj"; },
                     [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<ProjectPreviewer>(h, kPremiere); }};
    pr.category = L"Projects";
    pr.exts = L"prproj";
    pr.about = L"Premiere Pro projects, read without Premiere: the version that saved it, every sequence with frame size, "
               L"frame rate, duration, tracks and clip count, all imported media with their paths - files that no longer "
               L"exist are flagged red and counted in the title bar - and the bin tree. The compressed project is "
               L"streamed, so even very large projects open quickly. Click a path to show it in Explorer, double-click "
               L"to preview the file; right-click to copy paths or the whole list.";
    AddPreviewer(pr);
    PreviewerDesc ae{L"project.aftereffects", kPrioDocument,
                     [](const FileInfo& f) { return !f.isDir && (f.ext == L"aep" || f.ext == L"aepx"); },
                     [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<ProjectPreviewer>(h, kAfterEffects); }};
    ae.category = L"Projects";
    ae.exts = L"aep aepx";
    ae.about = L"After Effects projects (.aep and the XML .aepx): the version that saved it, compositions with size, frame "
               L"rate, duration and layer count, footage with paths and a missing-file check, solids and the project "
               L"panel's folders.";
    AddPreviewer(ae);
    PreviewerDesc mg{L"project.mogrt", kPrioDocument, [](const FileInfo& f) { return !f.isDir && f.ext == L"mogrt"; },
                     [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<ProjectPreviewer>(h, kMogrt); }};
    mg.category = L"Projects";
    mg.exts = L"mogrt";
    mg.about = L"Motion Graphics templates: thumbnail, template name, the app it was made in (After Effects or Premiere "
               L"Pro), frame size, frame rate and duration, every editable property in the Essential Graphics panel with "
               L"its default (colours shown as swatches), fonts used, and the compositions of the embedded After "
               L"Effects project.";
    AddPreviewer(mg);
    AddPreviewer({L"project.houdini",kPrioDocument,[](const FileInfo& f) {
        return !f.isDir && ExtIn(f.ext,{L"hip",L"hiplc",L"hipnc"});
    }, [](IHost& h)->std::shared_ptr<Previewer>{ return std::make_shared<ProjectPreviewer>(h,kHip); },
        L"Projects",L"hip hiplc hipnc",L"Saved Houdini scene directory, node types, timeline and version in readable CPIO scenes. No node cooking or script execution."});
}

} // namespace glimpse
