// Pluto "files" module - paragraphs, lists, tables and pictures as DirectWrite layouts.
#include "fil_flow.h"
#include "fil_package.h"
#include "docs/doc_common.h"
#include "ui/ui.h"
#include <cmath>

namespace glimpse::fil::page {

// ---------------------------------------------------------------- colours
double Lum(D2D1_COLOR_F c) {
    auto f = [](float v) { return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
    return 0.2126 * f(c.r) + 0.7152 * f(c.g) + 0.0722 * f(c.b);
}
double Contrast(D2D1_COLOR_F a, D2D1_COLOR_F b) { const double x = Lum(a), y = Lum(b); return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05); }
bool Grey(uint32_t c) { const int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255; return std::max({r, g, b}) - std::min({r, g, b}) < 14; }
uint32_t FillOn(const Theme& th, uint32_t fill) {
    if (fill == kGround) return th.dark ? 0x2B2B2B : 0xF3F3F3;
    if (fill == kAlarm) return th.dark ? 0x3B2727 : 0xFBEAEA;
    return fill == kNone || (th.dark && fill >= 0xEEEEEE && Grey(fill)) ? kNone : fill;
}
D2D1_COLOR_F InkOn(const Theme& th, uint32_t color, uint32_t fill) {
    if (color != kNone && (color >> 24) == (kToken >> 24)) return docs::TokenColor(docs::TokKind(color & 0xFF), th.dark);
    const D2D1_COLOR_F back = fill == kNone ? th.bg : D2D1::ColorF(fill);
    if (color == kNone || (fill == kNone && Grey(color) && th.dark && color < 0x505050)) {
        if (fill == kNone) return th.text;
        return Lum(back) > 0.3 ? D2D1::ColorF(0x111111) : D2D1::ColorF(0xFFFFFF);
    }
    D2D1_COLOR_F c = D2D1::ColorF(color);
    const D2D1_COLOR_F to = Lum(back) > 0.3 ? D2D1::ColorF(0x000000) : D2D1::ColorF(0xFFFFFF);
    // The file's own fill is the author's choice; on our page the colour has to stay readable.
    for (int i = 0; fill == kNone && i < 8 && Contrast(c, back) < 3.2; ++i) c = ui::Mix(c, to, 0.2f);
    return c;
}
D2D1_COLOR_F LineOn(const Theme& th, uint32_t c) {
    if (!th.dark) return D2D1::ColorF(c);
    return Grey(c) ? ui::Mix(th.bg, th.text, c < 0x909090 ? 0.5f : 0.2f) : D2D1::ColorF(c);
}
bool TestDump() {
    static const bool on = [] { wchar_t v[4] = {}; return GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) && v[0] == L'1'; }();
    return on;
}
bool WebLink(const std::wstring& l) { const auto s = ToLower(l.substr(0, 8)); return s.starts_with(L"http://") || s.starts_with(L"https://") || s.starts_with(L"mailto:"); }

// ---------------------------------------------------------------- pictures
bool DecodeAny(IWICImagingFactory* wic, const std::string& data, int px, thumbs::Pixels& out) {
    const auto* p = reinterpret_cast<const uint8_t*>(data.data());
    const size_t n = data.size();
    if (n < 32) return false;
    if (p[0] == 0x1F && p[1] == 0x8B && p[2] == 8) {   // .emz, .wmz: packed metafiles
        size_t at = 10;
        const uint8_t f = p[3];
        if (f & 4) { if (at + 2 > n) return false; at += 2 + Le16(p + at); }
        for (int s : {8, 16}) if (f & s) { while (at < n && p[at]) ++at; ++at; }
        if (f & 2) at += 2;
        std::string raw;
        if (at >= n || !zip::Inflate(p + at, n - at, raw, kMaxPicture) || (raw.size() > 2 && uint8_t(raw[0]) == 0x1F && uint8_t(raw[1]) == 0x8B)) return false;
        return DecodeAny(wic, raw, px, out);
    }
    if (n > 44 && Le32(p) == 1 && !memcmp(p + 40, " EMF", 4)) return DrawMetafile(data, true, px, out);
    if (Le32(p) == 0x9AC6CDD7 || (Le16(p) <= 2 && Le16(p + 2) == 9 && Le16(p + 4) >= 0x100)) return DrawMetafile(data, false, px, out);
    if (const std::string_view head(data.data(), std::min<size_t>(n, 4096)); (p[0] == '<' || p[0] == 0xEF || p[0] <= ' ') && head.find("<svg") != std::string_view::npos) return img::SvgPicture(wic, data, px, out);
    return Decode(wic, p, n, px, out);
}

void Gallery::Open(const std::wstring& path, const std::vector<Picture>* pictures) {
    Close();
    path_ = path;
    all_ = pictures;
    zip_ = std::make_shared<zip::Archive>();
}
void Gallery::Kick() {
    if (busy_ || queue_.empty() || !all_) return;
    struct Job { int i, px; Picture pic; thumbs::Pixels out; bool ok = false; };
    auto jobs = std::make_shared<std::vector<Job>>();
    for (size_t k = 0; k < queue_.size() && k < 4; ++k) jobs->push_back({queue_[k], items_[queue_[k]].size, (*all_)[size_t(queue_[k])], {}});
    queue_.erase(queue_.begin(), queue_.begin() + ptrdiff_t(jobs->size()));
    busy_ = true;
    async_([jobs, z = zip_, path = path_, wic = host_.WIC()] {
            const bool inside = std::any_of(jobs->begin(), jobs->end(), [](const Job& j) { return !j.pic.data && !j.pic.size; });   // of the package
            if (inside && z->Entries().empty() && !z->Open(path, 100000)) return;
            for (auto& j : *jobs) {
                if (j.pic.data) { try { j.ok = DecodeAny(wic, *j.pic.data, j.px, j.out); } catch (const std::exception&) {} continue; }
                if (j.pic.size) { try { j.ok = j.pic.size <= kMaxPicture && DecodeAny(wic, package::File(path).At(j.pic.at, j.pic.size), j.px, j.out); } catch (const std::exception&) {} continue; }
                std::string raw;
                const zip::Entry* e = z->Find(j.pic.part.c_str());
                try { j.ok = e && e->usize <= kMaxPicture && z->Extract(*e, raw, kMaxPicture) && DecodeAny(wic, raw, j.px, j.out); } catch (const std::exception&) { j.ok = false; }
            }
        },
        [this, jobs, gen = gen_] {
            busy_ = false;
            if (gen == gen_)
                for (auto& j : *jobs) {
                    Item& it = items_[j.i];
                    it.asked = false;
                    it.failed = !j.ok;
                    if (TestDump()) Out(L"doc picture = %s %d x %d", j.pic.part.c_str(), j.out.w, j.out.h);
                    if (!j.ok) { Log(L"document picture %s can't be shown", j.pic.part.c_str()); continue; }
                    it.alpha = j.out.alpha;
                    it.px = std::move(j.out);
                    it.bmp.Reset();
                }
            Kick();
            host_.Invalidate();
        });
}
ID2D1Bitmap* Gallery::Get(ID2D1DeviceContext* dc, int i, int px) {
    if (!all_ || i < 0 || size_t(i) >= all_->size()) return nullptr;
    Item& it = items_[i];
    it.used = ++tick_;
    if (it.failed) return nullptr;
    px = std::clamp((px + 127) / 128 * 128, 128, 4096);
    if (auto& decoded = (*all_)[size_t(i)].pixels; decoded && !it.bmp) {
        const auto pr = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
            decoded->alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
        dc->CreateBitmap(D2D1::SizeU(decoded->w, decoded->h), decoded->bgra.data(), decoded->w * 4, pr, &it.bmp);
        it.size = 4096;
        return it.bmp.Get();
    }
    const bool have = it.bmp || !it.px.bgra.empty();
    // A picture that lost its pixels with the device, or is now shown much larger, is read again.
    if (!it.asked && (!have || px > it.size * 5 / 4)) {
        it.size = px;
        it.asked = true;
        queue_.push_back(i);
        Kick();
    }
    if (!it.bmp && !it.px.bgra.empty()) {
        const auto pr = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, it.px.alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(UINT32(it.px.w), UINT32(it.px.h)), it.px.bgra.data(), UINT32(it.px.w) * 4, pr, &it.bmp))) it.px = {};
        size_t all = 0;
        for (auto& [k, v] : items_) all += v.Bytes();
        while (all > 384u << 20) {
            Item* old = nullptr;
            for (auto& [k, v] : items_) if (v.Bytes() && v.used + 60 < tick_ && (!old || v.used < old->used)) old = &v;
            if (!old) break;
            all -= old->Bytes();
            old->bmp.Reset();
            old->px = {};
            old->size = 0;
        }
    }
    return it.bmp.Get();
}
void Gallery::Draw(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, int i, const D2D1_RECT_F& r, float scale, float opacity) {
    if (!all_ || i < 0 || size_t(i) >= all_->size()) return;
    const Picture& p = (*all_)[size_t(i)];
    const float cw = std::max(0.05f, 1 - p.crop[0] - p.crop[2]), ch = std::max(0.05f, 1 - p.crop[1] - p.crop[3]);
    const float need = std::max((r.right - r.left) / cw, (r.bottom - r.top) / ch) * scale;
    if (ID2D1Bitmap* b = Get(dc, i, int(need))) {
        const auto s = b->GetSize();
        if (paper && items_[i].alpha && host_.GetTheme().dark) { br->SetColor(D2D1::ColorF(0xF2F2F2)); dc->FillRectangle(r, br); }
        const D2D1_RECT_F src = D2D1::RectF(s.width * p.crop[0], s.height * p.crop[1], s.width * (p.crop[0] + cw), s.height * (p.crop[1] + ch));
        dc->DrawBitmap(b, r, opacity, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, src);
        return;
    }
    const Theme& th = host_.GetTheme();
    br->SetColor(ui::WithAlpha(th.textDim, 0.12f));
    dc->FillRectangle(r, br);
    if (!Failed(i)) return;
    br->SetColor(ui::WithAlpha(th.textDim, 0.6f));
    dc->DrawRectangle(D2D1::RectF(r.left + .5f, r.top + .5f, r.right - .5f, r.bottom - .5f), br, 1);
    if (r.right - r.left > 150 && r.bottom - r.top > 24) ui::Painter(dc, th, host_.DWrite()).Text(L"Picture not readable", r, 12, th.textDim, 1);
}

void Gallery::Tile(ID2D1DeviceContext* dc, int i, const D2D1_RECT_F& r, float size, float opacity) {
    ID2D1Bitmap* b = Get(dc, i, 2048);
    ComPtr<ID2D1BitmapBrush1> brush;
    if (!b || FAILED(dc->CreateBitmapBrush(b, D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_INTERPOLATION_MODE_LINEAR), D2D1::BrushProperties(opacity, D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(r.left, r.top)), &brush))) return;
    dc->FillRectangle(r, brush.Get());
}

// ---------------------------------------------------------------- what stands in a line without being text: pictures, raised and lowered letters, the first indent
class Inset final : public IDWriteInlineObject {
public:
    Inset(Flow* f, float w, float h, int picture) : f_(f), picture_(picture), w_(w), h_(h), base_(h) {}
    Inset(Flow* f, ComPtr<IDWriteTextLayout> tl, float w, float h, float base, uint32_t color, uint32_t back) : f_(f), tl_(std::move(tl)), color_(color), back_(back), w_(w), h_(h), base_(base) {}
    STDMETHODIMP QueryInterface(REFIID id, void** v) override { if (id == __uuidof(IUnknown) || id == __uuidof(IDWriteInlineObject)) { *v = this; AddRef(); return S_OK; } *v = nullptr; return E_NOINTERFACE; }
    STDMETHODIMP_(ULONG) AddRef() override { return ++n_; }
    STDMETHODIMP_(ULONG) Release() override { const ULONG n = --n_; if (!n) delete this; return n; }
    STDMETHODIMP Draw(void*, IDWriteTextRenderer*, FLOAT x, FLOAT y, BOOL, BOOL, IUnknown*) override {
        if (!f_->dc_) return S_OK;
        if (tl_) f_->dc_->DrawTextLayout(D2D1::Point2F(x, y), tl_.Get(), f_->Brush(f_->dc_, f_->Ink(color_, back_)), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        else if (picture_ >= 0) f_->gallery_.Draw(f_->dc_, f_->br_.Get(), picture_, D2D1::RectF(x, y, x + w_, y + h_), f_->host_.Scale());
        return S_OK;
    }
    STDMETHODIMP GetMetrics(DWRITE_INLINE_OBJECT_METRICS* m) override { *m = {w_, h_, base_, FALSE}; return S_OK; }
    STDMETHODIMP GetOverhangMetrics(DWRITE_OVERHANG_METRICS* m) override { *m = {}; return S_OK; }
    STDMETHODIMP GetBreakConditions(DWRITE_BREAK_CONDITION* a, DWRITE_BREAK_CONDITION* b) override { *a = *b = picture_ >= 0 ? DWRITE_BREAK_CONDITION_NEUTRAL : DWRITE_BREAK_CONDITION_MAY_NOT_BREAK; return S_OK; }

private:
    std::atomic<ULONG> n_{0};
    Flow* f_;
    ComPtr<IDWriteTextLayout> tl_;
    int picture_ = -1;
    uint32_t color_ = kNone, back_ = kNone;
    float w_, h_, base_;
};

// ---------------------------------------------------------------- layout
std::wstring Flow::Font(const std::wstring& want) {
    if (want.empty()) return host_.GetTheme().uiFont;
    auto [it, fresh] = fonts_.try_emplace(want, L"");
    if (!fresh) return it->second;
    ComPtr<IDWriteFontCollection> all;
    host_.DWrite()->GetSystemFontCollection(&all);
    for (const std::wstring& f : {want, std::wstring(L"Aptos"), std::wstring(L"Calibri"), std::wstring(L"Segoe UI")}) {
        UINT32 i = 0;
        BOOL has = FALSE;
        if (all && SUCCEEDED(all->FindFamilyName(f.c_str(), &i, &has)) && has) return it->second = f;
    }
    return it->second = host_.GetTheme().uiFont;
}

void Flow::Text(Laid& to, const Block& b, float x, float& y, float width, uint32_t back, bool wrap) {
    const float z = zoom;
    static const Look plain;
    const Look& first = b.runs.empty() ? plain : b.runs[0].look;
    auto px = [&](const Look& l) { return std::clamp(l.size * 96 / 72 * z, 1.f, 1200.f); };
    ComPtr<IDWriteTextFormat> f;
    host_.DWrite()->CreateTextFormat(Font(first.font).c_str(), nullptr, first.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, first.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px(first), L"", &f);
    if (!f) return;
    f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (b.pictures.empty()) {
        if (b.line < 0) f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, -b.line * z, -b.line * z * 0.8f);
        else if (b.line != 1) f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, b.line, b.line < 1 ? b.line : 1.f);
    }
    if (b.rtl) f->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
    static const DWRITE_TEXT_ALIGNMENT al[] = {DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_TEXT_ALIGNMENT_JUSTIFIED};
    f->SetTextAlignment(al[b.align & 3]);
    f->SetIncrementalTabStop(std::max(1.f, 48 * z));

    Piece p;
    p.block = &b;
    p.back = back;
    float left = x + b.left * z;
    const float avail = std::max(24.f, x + width - left - b.right * z);
    const float top = y + b.before * z;
    // The number or bullet hangs before the text.
    if (!b.label.empty()) {
        const Look& l = b.labelLook;
        ComPtr<IDWriteTextFormat> lf;
        host_.DWrite()->CreateTextFormat(Font(l.font).c_str(), nullptr, l.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, l.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px(l), L"", &lf);
        if (lf) { lf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); host_.DWrite()->CreateTextLayout(b.label.c_str(), UINT32(b.label.size()), lf.Get(), 10000, 1000, &p.label); }
        if (p.label) {
            DWRITE_TEXT_METRICS m{};
            p.label->GetMetrics(&m);
            p.labelX = std::max(x, left + b.first * z);
            if (b.first < 0) left = std::max(left, p.labelX + m.width + 4 * z);
            else left = p.labelX + m.width + 8 * z;
        }
    }
    std::wstring s;
    float indent = b.label.empty() && b.align != 1 && b.align != 2 ? b.first * z : 0;
    if (indent < 0) { left = std::max(x, left + indent); indent = 0; }
    if (indent > 0) { s = L"\xFFFC"; p.lead = 1; }
    s += b.text;
    const float w = std::max(24.f, std::min(avail, x + width - left));
    host_.DWrite()->CreateTextLayout(s.c_str(), UINT32(s.size()), f.Get(), wrap ? w : w, 1000000, &p.tl);
    if (!p.tl) return;
    if (p.lead) p.tl->SetInlineObject(ComPtr<IDWriteInlineObject>(new Inset(this, indent, 1, -1)).Get(), {0, 1});
    for (const Run& r : b.runs) {
        const DWRITE_TEXT_RANGE at{r.start + p.lead, r.len};
        const Look& l = r.look;
        if (!r.len) continue;
        if (l.script) {
            // Smaller, and off the line. As one object it can't break, which letters like these don't anyway.
            ComPtr<IDWriteTextFormat> sf;
            ComPtr<IDWriteTextLayout> sl;
            const float size = px(l) * 0.66f;
            host_.DWrite()->CreateTextFormat(Font(l.font).c_str(), nullptr, l.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, l.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &sf);
            if (sf && r.len < 200) { sf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); host_.DWrite()->CreateTextLayout(b.text.c_str() + r.start, r.len, sf.Get(), 10000, 1000, &sl); }
            DWRITE_TEXT_METRICS m{};
            DWRITE_LINE_METRICS lm{};
            UINT32 lines = 0;
            if (sl && SUCCEEDED(sl->GetMetrics(&m)) && SUCCEEDED(sl->GetLineMetrics(&lm, 1, &lines))) {
                const float base = lm.baseline + (l.script > 0 ? size * 0.5f : -size * 0.2f);
                p.tl->SetInlineObject(ComPtr<IDWriteInlineObject>(new Inset(this, sl, m.widthIncludingTrailingWhitespace, m.height, base, l.link >= 0 && l.color == kNone ? 0x0563C1 : l.color, l.back != kNone ? l.back : back)).Get(), at);
                p.tl->SetFontSize(size, at);
                continue;
            }
        }
        p.tl->SetFontFamilyName(Font(l.font).c_str(), at);
        p.tl->SetFontSize(px(l), at);
        p.tl->SetFontWeight(l.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, at);
        p.tl->SetFontStyle(l.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, at);
        if (l.underline) p.tl->SetUnderline(TRUE, at);
        if (l.strike) p.tl->SetStrikethrough(TRUE, at);
    }
    for (const Inline& i : b.pictures) {
        if (i.at >= b.text.size()) continue;
        const float k = std::min(1.f, w / std::max(1.f, i.w * z));
        p.tl->SetInlineObject(ComPtr<IDWriteInlineObject>(new Inset(this, i.w * z * k, i.h * z * k, i.picture)).Get(), {i.at + p.lead, 1});
    }
    DWRITE_TEXT_METRICS m{};
    p.tl->GetMetrics(&m);
    if (!wrap) {   // the box is as wide as its words; keep the alignment about the given width
        p.tl->SetMaxWidth(std::max(w, m.widthIncludingTrailingWhitespace));
        if (m.widthIncludingTrailingWhitespace > w) left -= b.align == 1 ? (m.widthIncludingTrailingWhitespace - w) / 2 : b.align == 2 ? m.widthIncludingTrailingWhitespace - w : 0;
    }
    p.x = left;
    p.y = top;
    p.w = w;
    p.h = m.height;
    if (p.label) {
        DWRITE_LINE_METRICS a{}, c{};
        UINT32 n = 0;
        std::vector<DWRITE_LINE_METRICS> lm(std::max<UINT32>(1, m.lineCount));
        if (SUCCEEDED(p.tl->GetLineMetrics(lm.data(), UINT32(lm.size()), &n))) a = lm[0];
        p.label->GetLineMetrics(&c, 1, &n);
        p.labelY = a.baseline - c.baseline;
    }
    y = top + p.h + b.after * z;
    const uint32_t fill = faithful ? b.fill : FillOn(host_.GetTheme(), b.fill);
    if (fill != kNone) { to.marks.push_back({D2D1::RectF(x + b.left * z - 4 * z, top, x + width, top + p.h), fill, false}); p.back = fill; }
    if (b.under != kNone) to.marks.push_back({D2D1::RectF(x + b.left * z, top + p.h + 1, x + width, top + p.h + 2), b.under, true});
    to.pieces.push_back(std::move(p));
}

void Flow::Add(Laid& to, const Block& b, float x, float& y, float width, uint32_t back, bool wrap, int depth) {
    if (b.kind == Block::Rule) { to.marks.push_back({D2D1::RectF(x, y + 12 * zoom, x + width, y + 12 * zoom + 1), 0xA0A0A0, true}); y += 24 * zoom; }
    else if (b.kind != Block::Grid) Text(to, b, x, y, width, back, wrap);
    else if (tables && b.table >= 0 && size_t(b.table) < tables->size() && depth < 12) { const Table& t = (*tables)[size_t(b.table)]; AddRows(to, t, 0, t.rows.size(), x, y, width, depth + 1); }
    to.h = std::max(to.h, y);
}

const std::vector<float>& Flow::Columns(const Table& t, float width) {
    auto& c = cols_[&t];
    if (c.first == width && !c.second.empty()) return c.second;
    c.first = width;
    std::vector<float> w = t.cols;
    if (std::any_of(w.begin(), w.end(), [](float v) { return v <= 0; })) {   // by the words in them
        std::vector<float> want(w.size(), 24);
        for (size_t r = 0; r < t.rows.size() && r < 200; ++r) for (auto& x : t.rows[r].cells) {
            if (x.span != 1 || size_t(x.col) >= w.size()) continue;
            for (auto& b : x.blocks) want[size_t(x.col)] = std::max(want[size_t(x.col)], std::min(b.text.size(), size_t(90)) * (b.runs.empty() ? 7.f : b.runs[0].look.size * 0.72f) + 2 * t.pad + 6);
        }
        // Narrow columns keep what they want; the wide ones share the rest.
        float all = 0, given = 0;
        size_t open = 0;
        for (size_t i = 0; i < w.size(); ++i) if (w[i] > 0) given += w[i]; else { all += want[i]; ++open; }
        const float room = std::max(24.f * open, width / zoom - given);
        if (all > room) {
            float left = room;
            size_t n = open;
            std::vector<size_t> o;
            for (size_t i = 0; i < w.size(); ++i) if (w[i] <= 0) o.push_back(i);
            std::sort(o.begin(), o.end(), [&](size_t a, size_t b) { return want[a] < want[b]; });
            for (size_t i : o) { want[i] = std::min(want[i], left / float(n)); left -= want[i]; --n; }
        }
        for (size_t i = 0; i < w.size(); ++i) if (w[i] <= 0) w[i] = want[i];
    }
    float sum = 0;
    for (float v : w) sum += v;
    const float k = sum > 0 ? std::min(zoom, width / sum) : zoom;
    c.second.assign(1, 0);
    for (float v : w) c.second.push_back(c.second.back() + v * k);
    return c.second;
}

std::vector<std::pair<int, int>> Flow::Groups(const Table& t) {
    std::vector<std::pair<int, int>> g;
    const int n = int(t.rows.size());
    for (int r = 0; r < n;) {
        int end = r + 1;
        for (int k = r; k < end; ++k) for (auto& c : t.rows[size_t(k)].cells) end = std::max(end, std::min(n, k + c.rows));
        g.push_back({r, end});
        r = end;
    }
    return g;
}

void Flow::AddRows(Laid& to, const Table& t, size_t r0, size_t r1, float x, float& y, float width, int depth) {
    r1 = std::min(r1, t.rows.size());
    if (r0 >= r1) return;
    const float z = zoom;
    const std::vector<float>& cols = Columns(t, width);
    const float slack = width - cols.back();
    if (slack > 0) x += t.align == 1 ? slack / 2 : t.align == 2 ? slack : std::clamp(t.left * z, 0.f, slack);
    struct Open { size_t row, end; const Cell* c; Laid l; };
    std::vector<Open> cells;
    std::vector<float> h(r1 - r0, 0.f);
    const float pad = std::min(t.pad * z, 24.f), vp = (t.vpad >= 0 ? t.vpad : t.pad >= 7 ? 2.5f : 1.f) * z;
    for (size_t r = r0; r < r1; ++r) {
        h[r - r0] = std::max(4 * z, std::min(t.rows[r].height * z, 3000.f));
        for (auto& c : t.rows[r].cells) {
            Open o{r - r0, std::min(r1, r + size_t(std::max(1, c.rows))) - r0, &c, {}};
            const float w = cols[std::min(size_t(c.col + c.span), cols.size() - 1)] - cols[std::min(size_t(c.col), cols.size() - 1)];
            const uint32_t fill = faithful ? c.fill : FillOn(host_.GetTheme(), c.fill);
            float cy = vp;
            for (auto& b : c.blocks) Add(o.l, b, pad, cy, std::max(12.f, w - 2 * pad), fill, true, depth);
            o.l.h = cy + vp;
            if (o.end == o.row + 1) h[o.row] = std::max(h[o.row], o.l.h);
            cells.push_back(std::move(o));
        }
    }
    for (auto& o : cells) {
        if (o.end == o.row + 1) continue;
        float have = 0;
        for (size_t r = o.row; r < o.end; ++r) have += h[r];
        if (have < o.l.h) h[o.end - 1] += o.l.h - have;
    }
    std::vector<float> top(1, y);
    for (float v : h) top.push_back(top.back() + v);
    // All fills first: a line belongs to two cells.
    for (int pass = 0; pass < 2; ++pass)
        for (auto& o : cells) {
            const Cell& c = *o.c;
            const D2D1_RECT_F r = D2D1::RectF(x + cols[std::min(size_t(c.col), cols.size() - 1)], top[o.row], x + cols[std::min(size_t(c.col + c.span), cols.size() - 1)], top[o.end]);
            if (!pass) { const uint32_t f = faithful ? c.fill : FillOn(host_.GetTheme(), c.fill); if (f != kNone) to.marks.push_back({r, f, false}); continue; }
            const float l = std::round(r.left), u = std::round(r.top), e = std::round(r.right), b = std::round(r.bottom);
            if (c.edge[0] != kNone) to.marks.push_back({D2D1::RectF(l, u, l + 1, b + 1), c.edge[0], true});
            if (c.edge[1] != kNone) to.marks.push_back({D2D1::RectF(l, u, e + 1, u + 1), c.edge[1], true});
            if (c.edge[2] != kNone) to.marks.push_back({D2D1::RectF(e, u, e + 1, b + 1), c.edge[2], true});
            if (c.edge[3] != kNone) to.marks.push_back({D2D1::RectF(l, b, e + 1, b + 1), c.edge[3], true});
            const float free = top[o.end] - top[o.row] - o.l.h, dy = top[o.row] + (c.valign == 1 ? free / 2 : c.valign == 2 ? free : 0);
            for (auto& m : o.l.marks) { m.r.left += r.left; m.r.right += r.left; m.r.top += dy; m.r.bottom += dy; to.marks.push_back(m); }
            for (auto& p : o.l.pieces) { p.x += r.left; p.labelX += r.left; p.y += dy; to.pieces.push_back(std::move(p)); }
        }
    y = top.back();
    to.h = std::max(to.h, y + 1);
}

// ---------------------------------------------------------------- places in the text
uint32_t Flow::Hit(const Piece& p, float x, float y, bool* in) {
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    p.tl->HitTestPoint(x - p.x, y - p.y, &trailing, &inside, &m);
    if (in) *in = inside != FALSE;
    const uint32_t at = m.textPosition + (trailing ? m.length : 0);
    return std::min<uint32_t>(at > p.lead ? at - p.lead : 0, uint32_t(p.block->text.size()));
}
D2D1_RECT_F Flow::Where(const Piece& p, uint32_t at) {
    DWRITE_HIT_TEST_METRICS m{};
    float x = 0, y = 0;
    p.tl->HitTestTextPosition(at + p.lead, FALSE, &x, &y, &m);
    return D2D1::RectF(p.x + x, p.y + y, p.x + x + m.width, p.y + y + m.height);
}
const Look* Flow::LookAt(const Block& b, uint32_t at) {
    for (auto& r : b.runs) if (at >= r.start && at < r.start + r.len) return &r.look;
    return nullptr;
}

// ---------------------------------------------------------------- drawing
ID2D1SolidColorBrush* Flow::Brush(ID2D1DeviceContext* dc, D2D1_COLOR_F c) {
    const uint32_t k = uint32_t(std::lround(c.r * 255)) << 16 | uint32_t(std::lround(c.g * 255)) << 8 | uint32_t(std::lround(c.b * 255));
    auto& b = inks_[k];
    if (!b) dc->CreateSolidColorBrush(D2D1::ColorF(k), &b);
    return b.Get();
}
void Flow::Paint(ID2D1DeviceContext* dc, Piece& p) {
    p.painted = true;
    for (auto& r : p.block->runs) {
        uint32_t c = r.look.color;
        if (r.look.link >= 0 && c == kNone) c = 0x0563C1;
        if (c == kNone && r.look.back == kNone) continue;
        const uint32_t on = r.look.back != kNone ? r.look.back : p.back;
        p.tl->SetDrawingEffect(Brush(dc, Ink(c, on)), {r.start + p.lead, r.len});
    }
}
void Flow::Draw(ID2D1DeviceContext* dc, Laid& l, float ox, float oy, const D2D1_RECT_F& clip, const Marks& marks) {
    const Theme& th = host_.GetTheme();
    if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
    dc_ = dc;
    for (int pass = 0; pass < 2; ++pass)
        for (auto& m : l.marks) {
            if (m.line != (pass == 1) || m.r.bottom + oy < clip.top || m.r.top + oy > clip.bottom) continue;
            br_->SetColor(m.line && !faithful ? LineOn(th, m.color) : D2D1::ColorF(m.color));
            dc->FillRectangle(D2D1::RectF(m.r.left + ox, m.r.top + oy, m.r.right + ox, m.r.bottom + oy), br_.Get());
        }
    std::vector<DWRITE_HIT_TEST_METRICS> ms;
    auto range = [&](const Piece& p, uint32_t from, uint32_t to, D2D1_COLOR_F c) {
        UINT32 n = 0;
        if (to <= from) return;
        p.tl->HitTestTextRange(from + p.lead, to - from, p.x + ox, p.y + oy, nullptr, 0, &n);
        ms.resize(n);
        if (!n || FAILED(p.tl->HitTestTextRange(from + p.lead, to - from, p.x + ox, p.y + oy, ms.data(), n, &n))) return;
        br_->SetColor(c);
        for (UINT32 i = 0; i < n; ++i) if (ms[i].top < clip.bottom && ms[i].top + ms[i].height > clip.top) dc->FillRectangle(D2D1::RectF(ms[i].left, ms[i].top, ms[i].left + std::max(ms[i].width, 3.f), ms[i].top + ms[i].height), br_.Get());
    };
    std::vector<Span> spans;
    for (auto& p : l.pieces) {
        if (p.y + oy > clip.bottom || p.y + p.h + oy < clip.top) continue;
        if (!p.painted) Paint(dc, p);
        for (auto& r : p.block->runs) if (r.look.back != kNone) range(p, r.start, r.start + r.len, D2D1::ColorF(r.look.back));
        spans.clear();
        if (marks) marks(*p.block, spans);
        std::optional<docs::HitInk> ink;
        for (auto& s : spans) {
            range(p, s.from, s.to, s.color);
            if (s.current) ink.emplace(p.tl.Get(), s.from + p.lead, s.to - s.from, Brush(dc, ui::OnFindCurrent(th)));
        }
        if (p.label) dc->DrawTextLayout(D2D1::Point2F(p.labelX + ox, p.y + p.labelY + oy), p.label.Get(), Brush(dc, Ink(p.block->labelLook.color, p.back)), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        dc->DrawTextLayout(D2D1::Point2F(p.x + ox, p.y + oy), p.tl.Get(), Brush(dc, Ink(kNone, p.back)), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
    dc_ = nullptr;
}

} // namespace glimpse::fil::page
