// Fonts (ttf otf ttc otc woff woff2): DirectWrite specimen from an in-memory font set, so the
// font is never installed and nothing is locked. WOFF/WOFF2 are unpacked by DirectWrite itself.
#include "fil_common.h"
#include "core/menu.h"
#include "core/thumbs.h"
#include "ui/ui.h"
#include "ui/flyout.h"
#include <dwrite_3.h>
#include <cmath>
#include <iterator>

namespace glimpse {
namespace {

constexpr int kMaxFaces = 24;
constexpr UINT32 kGridGlyphs = 200;
const wchar_t kPangram[] = L"The quick brown fox jumps over the lazy dog";
const wchar_t kAlphabet[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZ\nabcdefghijklmnopqrstuvwxyz";
const wchar_t kDigits[] = L"0123456789  !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~  ¡¿€£¥©®™…–—«»";
const float kSizes[] = {12, 18, 24, 36, 48, 72};

struct Face {
    ComPtr<IDWriteFontFace3> face;
    std::wstring family, style, version;
    std::wstring designer, manufacturer, copyright, license, axes;   // info panel
    std::vector<InfoRow> details;                                    // 2.2 advanced: tables, vendor, embedding ...
    DWRITE_FONT_WEIGHT weight;
    DWRITE_FONT_STYLE fstyle;
    DWRITE_FONT_STRETCH stretch;
    UINT32 glyphs = 0;
};

// Everything that references the in-memory font data. The loader is private to this preview and
// unregistered when the last reference goes, which frees the font bytes.
struct FontSet {
    ComPtr<IDWriteFactory5> dw;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    ComPtr<IDWriteFontCollection1> collection;
    std::vector<Face> faces;
    std::wstring format;
    ~FontSet() {
        faces.clear();
        collection.Reset();
        if (dw && loader) dw->UnregisterFontFileLoader(loader.Get());
    }
};

std::wstring GetLocalized(IDWriteLocalizedStrings* s) {
    if (!s || !s->GetCount()) return {};
    UINT32 i = 0;
    BOOL exists = FALSE;
    s->FindLocaleName(L"en-us", &i, &exists);
    if (!exists) i = 0;
    UINT32 len = 0;
    s->GetStringLength(i, &len);
    std::wstring r(len + 1, L'\0');
    s->GetString(i, r.data(), len + 1);
    r.resize(len);
    return r;
}

std::wstring Info(IDWriteFontFace3* f, DWRITE_INFORMATIONAL_STRING_ID id) {
    ComPtr<IDWriteLocalizedStrings> s;
    BOOL exists = FALSE;
    if (FAILED(f->GetInformationalStrings(id, &s, &exists)) || !exists) return {};
    return GetLocalized(s.Get());
}

bool ReadAll(const std::wstring& path, std::vector<uint8_t>& out, size_t cap) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    bool ok = sz.QuadPart > 12 && uint64_t(sz.QuadPart) <= cap;
    if (ok) {
        out.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}

// 2.2 advanced rows of one face, from its sfnt tables (DirectWrite hands them out without parsing the file ourselves).
std::vector<InfoRow> FaceDetails(IDWriteFontFace3* f) {
    std::vector<InfoRow> rows;
    auto tag = [](const char* t) { return DWRITE_MAKE_OPENTYPE_TAG(t[0], t[1], t[2], t[3]); };
    struct Tbl { const void* data = nullptr; UINT32 size = 0; void* ctx = nullptr; BOOL exists = FALSE; };
    auto get = [&](const char* t, Tbl& x) { return SUCCEEDED(f->TryGetFontTable(tag(t), &x.data, &x.size, &x.ctx, &x.exists)) && x.exists; };
    auto release = [&](Tbl& x) { if (x.ctx) f->ReleaseFontTable(x.ctx); x = {}; };
    auto u16 = [](const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); };
    static const char* known[] = {"cmap", "head", "hhea", "hmtx", "maxp", "name", "OS/2", "post", "glyf", "loca", "CFF ", "CFF2",
                                  "GSUB", "GPOS", "GDEF", "BASE", "JSTF", "MATH", "kern", "fpgm", "prep", "cvt ", "gasp", "hdmx",
                                  "fvar", "gvar", "avar", "HVAR", "MVAR", "STAT", "COLR", "CPAL", "SVG ", "sbix", "CBDT", "EBDT",
                                  "vhea", "vmtx", "VORG", "DSIG", "meta", "LTSH", "VDMX", "PCLT"};
    std::wstring list;
    int n = 0;
    bool color = false, hinted = false, cff = false;
    for (const char* t : known) {
        Tbl x;
        if (!get(t, x)) continue;
        std::string s(t);
        while (!s.empty() && s.back() == ' ') s.pop_back();
        list += (list.empty() ? L"" : L" ") + Utf8ToWide(s.c_str());
        ++n;
        color |= !strcmp(t, "COLR") || !strcmp(t, "SVG ") || !strcmp(t, "sbix") || !strcmp(t, "CBDT");
        hinted |= !strcmp(t, "fpgm") || !strcmp(t, "prep");
        cff |= !strcmp(t, "CFF ") || !strcmp(t, "CFF2");
        release(x);
    }
    rows.push_back({L"Tables", Format(L"%d: ", n) + list, true});
    Tbl os2;
    if (get("OS/2", os2) && os2.size >= 62) {
        const uint8_t* p = (const uint8_t*)os2.data;
        char v[5] = {(char)p[58], (char)p[59], (char)p[60], (char)p[61], 0};
        std::wstring vendor = Utf8ToWide(v);
        while (!vendor.empty() && (vendor.back() == L' ' || vendor.back() == 0)) vendor.pop_back();
        if (!vendor.empty()) rows.push_back({L"Vendor ID", vendor, true});
        uint16_t fs = u16(p + 8);
        std::wstring emb = (fs & 0xF) == 0 ? L"Installable (no restrictions)" : (fs & 2) ? L"Restricted (may not be embedded)"
                         : (fs & 4) ? L"Preview & print" : (fs & 8) ? L"Editable" : Format(L"0x%04X", fs);
        if (fs & 0x100) emb += L", no subsetting";
        if (fs & 0x200) emb += L", bitmap only";
        rows.push_back({L"Embedding", emb});
        rows.push_back({L"Weight class", Format(L"%u (OS/2 version %u)", u16(p + 4), u16(p))});
        release(os2);
    }
    Tbl head;
    if (get("head", head) && head.size >= 54) {
        const uint8_t* p = (const uint8_t*)head.data;
        rows.push_back({L"Units per em", Format(L"%u", u16(p + 18))});
        uint32_t rev = (uint32_t(p[4]) << 24) | (uint32_t(p[5]) << 16) | (uint32_t(p[6]) << 8) | p[7];
        rows.push_back({L"Font revision", Format(L"%.3f", rev / 65536.0)});
        // LONGDATETIME: seconds since 1904-01-01
        auto date = [&](const uint8_t* q) -> std::wstring {
            uint64_t s = 0;
            for (int i = 0; i < 8; ++i) s = (s << 8) | q[i];
            if (!s || s > 0x7FFFFFFFFFull) return L"";
            ULARGE_INTEGER u;
            u.QuadPart = (s + 9561628800ull) * 10000000ull;   // 1904-based -> 1601-based (FILETIME)
            FILETIME ft{u.LowPart, u.HighPart};
            return FormatFileTime(ft);
        };
        std::wstring c = date(p + 20), m = date(p + 28);
        if (!c.empty()) rows.push_back({L"Created", c});
        if (!m.empty()) rows.push_back({L"Modified", m});
        release(head);
    }
    rows.push_back({L"Outlines", cff ? L"PostScript (CFF)" : L"TrueType"});
    rows.push_back({L"Hinting", hinted ? L"TrueType instructions" : L"None"});
    if (color) rows.push_back({L"Colour glyphs", L"Yes"});
    rows.push_back({L"Symbol font", f->IsSymbolFont() ? L"Yes" : L"No"});
    return rows;
}

std::shared_ptr<FontSet> LoadFonts(IDWriteFactory* base, const std::wstring& path, std::wstring& err) {
    auto fs = std::make_shared<FontSet>();
    if (FAILED(base->QueryInterface(IID_PPV_ARGS(&fs->dw)))) { err = L"DirectWrite 5 unavailable"; return nullptr; }
    std::vector<uint8_t> data;
    if (!ReadAll(path, data, 64u << 20)) { err = L"cannot read font file"; return nullptr; }

    uint32_t tag = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) | data[3];
    std::wstring prefix;
    if (tag == 0x774F4646 /*wOFF*/ || tag == 0x774F4632 /*wOF2*/) {
        bool w2 = tag == 0x774F4632;
        ComPtr<IDWriteFontFileStream> st;
        if (FAILED(fs->dw->UnpackFontFile(w2 ? DWRITE_CONTAINER_TYPE_WOFF2 : DWRITE_CONTAINER_TYPE_WOFF, data.data(),
                                          UINT32(data.size()), &st))) {
            err = L"cannot unpack WOFF";
            return nullptr;
        }
        UINT64 size = 0;
        st->GetFileSize(&size);
        const void* frag = nullptr;
        void* ctx = nullptr;
        if (FAILED(st->ReadFileFragment(&frag, 0, size, &ctx))) { err = L"cannot read WOFF stream"; return nullptr; }
        std::vector<uint8_t> raw((const uint8_t*)frag, (const uint8_t*)frag + size);
        st->ReleaseFileFragment(ctx);
        data.swap(raw);
        prefix = w2 ? L"WOFF2 · " : L"WOFF · ";
        if (data.size() >= 4) tag = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) | data[3];
    }
    std::wstring fmt = tag == 0x4F54544F /*OTTO*/ ? L"OpenType (CFF)"
                     : tag == 0x74746366 /*ttcf*/ ? L"Font collection"
                     : tag == 0x00010000 || tag == 0x74727565 /*true*/ ? L"TrueType"
                     : L"Font";
    fs->format = prefix + fmt;

    if (FAILED(fs->dw->CreateInMemoryFontFileLoader(&fs->loader)) ||
        FAILED(fs->dw->RegisterFontFileLoader(fs->loader.Get()))) {
        fs->loader.Reset();
        err = L"cannot create font loader";
        return nullptr;
    }
    ComPtr<IDWriteFontFile> file;
    // ownerObject == nullptr: DirectWrite copies the bytes; ours are freed when this returns.
    if (FAILED(fs->loader->CreateInMemoryFontFileReference(fs->dw.Get(), data.data(), UINT32(data.size()), nullptr, &file))) {
        err = L"cannot reference font data";
        return nullptr;
    }
    BOOL supported = FALSE;
    DWRITE_FONT_FILE_TYPE ft;
    DWRITE_FONT_FACE_TYPE fft;
    UINT32 nfaces = 0;
    if (FAILED(file->Analyze(&supported, &ft, &fft, &nfaces)) || !supported) { err = L"unsupported font format"; return nullptr; }

    ComPtr<IDWriteFontSetBuilder1> b;
    ComPtr<IDWriteFontSet> set;
    if (FAILED(fs->dw->CreateFontSetBuilder(&b)) || FAILED(b->AddFontFile(file.Get())) || FAILED(b->CreateFontSet(&set))) {
        err = L"cannot build font set";
        return nullptr;
    }
    if (FAILED(fs->dw->CreateFontCollectionFromFontSet(set.Get(), &fs->collection))) { err = L"no font collection"; return nullptr; }
    UINT32 n = std::min<UINT32>(set->GetFontCount(), kMaxFaces);
    for (UINT32 i = 0; i < n; ++i) {
        ComPtr<IDWriteFontFaceReference> ref;
        Face f;
        if (FAILED(set->GetFontFaceReference(i, &ref)) || FAILED(ref->CreateFontFace(&f.face))) continue;
        ComPtr<IDWriteLocalizedStrings> fam, sty;
        f.face->GetFamilyNames(&fam);
        f.face->GetFaceNames(&sty);
        f.family = GetLocalized(fam.Get());
        f.style = GetLocalized(sty.Get());
        f.version = Info(f.face.Get(), DWRITE_INFORMATIONAL_STRING_VERSION_STRINGS);
        f.weight = f.face->GetWeight();
        f.fstyle = f.face->GetStyle();
        f.stretch = f.face->GetStretch();
        f.glyphs = f.face->GetGlyphCount();
        f.designer = Info(f.face.Get(), DWRITE_INFORMATIONAL_STRING_DESIGNER);
        f.manufacturer = Info(f.face.Get(), DWRITE_INFORMATIONAL_STRING_MANUFACTURER);
        f.copyright = Info(f.face.Get(), DWRITE_INFORMATIONAL_STRING_COPYRIGHT_NOTICE);
        f.license = Info(f.face.Get(), DWRITE_INFORMATIONAL_STRING_LICENSE_DESCRIPTION);
        // Variable fonts: axis tags with their ranges ("wght 100-900, wdth 75-100").
        ComPtr<IDWriteFontFace5> f5;
        ComPtr<IDWriteFontResource> res;
        if (SUCCEEDED(f.face.As(&f5)) && f5->HasVariations() && SUCCEEDED(f5->GetFontResource(&res))) {
            UINT32 n = res->GetFontAxisCount();
            std::vector<DWRITE_FONT_AXIS_RANGE> ranges(n);
            if (n && SUCCEEDED(res->GetFontAxisRanges(ranges.data(), n)))
                for (auto& r : ranges) {
                    char tag[5] = {char(r.axisTag & 0xFF), char((r.axisTag >> 8) & 0xFF), char((r.axisTag >> 16) & 0xFF),
                                   char((r.axisTag >> 24) & 0xFF), 0};
                    if (!f.axes.empty()) f.axes += L", ";
                    f.axes += Utf8ToWide(tag) + Format(L" %g–%g", r.minValue, r.maxValue);
                }
        }
        if (fs->faces.size() < 4) f.details = FaceDetails(f.face.Get());
        fs->faces.push_back(std::move(f));
    }
    if (fs->faces.empty()) { err = L"font has no faces"; return nullptr; }
    return fs;
}

// ---------------------------------------------------------------- previewer
// Layout: a fixed toolbar (sample text field + size slider) above a scrolling specimen. The typed
// sample text drives the big sample line and the size waterfall of every face.
// the toolbar is one pill (Tok::PillH) with Tok::S2 above and below.
constexpr float kBarH = ui::Tok::S2 + ui::Tok::PillH + ui::Tok::S2;
constexpr float kMinSize = 8.f, kMaxSize = 200.f;
constexpr size_t kMaxSample = 300;
enum : UINT { kMiEdit = 1, kMiReset, kMiCopyName, kMiInstall, kMiSizeBase = 100 };
const int kMenuSizes[] = {12, 18, 24, 36, 48, 64, 72, 96, 128, 160};

class FontPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        file_ = f;
        float s = host.Scale();
        host.SetContentSize(int(900 * s), int(760 * s));
        slider_.value = SizeToValue(sampleSize_);
        auto res = std::make_shared<std::shared_ptr<FontSet>>();
        auto err = std::make_shared<std::wstring>();
        std::wstring path = f.path;
        IDWriteFactory* dw = host.DWrite();
        Async([res, err, path, dw] { *res = LoadFonts(dw, path, *err); },
              [this, res, err] {
                  if (!*res) { host.Fail(*err); return; }
                  fonts_ = *res;
                  const Face& f0 = fonts_->faces[0];
                  std::wstring st = fonts_->format;
                  if (fonts_->faces.size() > 1) st += L"  ·  " + fil::Group(fonts_->faces.size()) + L" faces";
                  st += L"  ·  " + fil::Group(f0.glyphs) + L" glyphs";
                  st += ExtIn(file_.ext, {L"ttc", L"otc", L"woff2"}) ? L"  ·  Preview only" : L"  ·  Editable font names";
                  host.SetStatus(st);
                  SetReady();
                  fil::DumpInfoForTest(*this);
              });
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!fonts_) return;
        for (size_t i = 0; i < fonts_->faces.size() && i < 8; ++i) {
            const Face& f = fonts_->faces[i];
            InfoSection s;
            s.title = fonts_->faces.size() > 1 ? Format(L"Face %zu", i + 1) : std::wstring(L"Font");
            s.rows.push_back({L"Family", f.family});
            s.rows.push_back({L"Style", f.style});
            if (!f.version.empty()) s.rows.push_back({L"Version", f.version});
            if (!f.designer.empty()) s.rows.push_back({L"Designer", f.designer});
            if (!f.manufacturer.empty()) s.rows.push_back({L"Manufacturer", f.manufacturer});
            s.rows.push_back({L"Glyphs", fil::Group(f.glyphs)});
            s.rows.push_back({L"Weight", Format(L"%d", int(f.weight))});
            if (i == 0) {
                s.rows.push_back({L"Format", fonts_->format});
                if (fonts_->faces.size() > 1) s.rows.push_back({L"Faces", fil::Group(fonts_->faces.size())});
            }
            s.rows.push_back({L"Variable axes", f.axes.empty() ? std::wstring(L"none (static font)") : f.axes});
            if (!f.copyright.empty()) s.rows.push_back({L"Copyright", f.copyright});
            if (!f.license.empty()) s.rows.push_back({L"License", f.license.size() > 300 ? f.license.substr(0, 300) + L"…" : f.license});
            out.push_back(std::move(s));
            if (!f.details.empty())
                out.push_back({fonts_->faces.size() > 1 ? Format(L"Face %zu details", i + 1) : std::wstring(L"Font details"), f.details, true});
        }
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!fonts_ || !ui_.Ensure(host, dc)) return;
        const Theme& th = host.GetTheme();
        float W = rc.right - rc.left;
        if (W != layoutW_) Layout(W);
        scroll_.view = rc.bottom - rc.top - kBarH;
        scroll_.content = contentH_;
        scroll_.Clamp();

        // Specimen, clipped below the toolbar.
        D2D1_RECT_F body = D2D1::RectF(rc.left, rc.top + kBarH, rc.right, rc.bottom);
        dc->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_ALIASED);
        float oy = body.top - scroll_.y;
        for (auto& b : blocks_) {
            float y = oy + b.y;
            if (y > rc.bottom || y + b.h < body.top) continue;
            switch (b.kind) {
            case Block::Text:
                ui_.br->SetColor(b.dimmed ? th.textDim : th.text);
                dc->DrawTextLayout(D2D1::Point2F(b.x, y), b.tl.Get(), ui_.br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                break;
            case Block::Rule:
                ui_.br->SetColor(th.border);
                dc->DrawLine(D2D1::Point2F(b.x, y), D2D1::Point2F(b.x + b.w, y), ui_.br.Get(), 1.f);
                break;
            case Block::Grid:
                DrawGrid(dc, b, y, body, th);
                break;
            }
        }
        scroll_.DrawBar(dc, body, ui_.br.Get(), th);
        dc->PopAxisAlignedClip();

        DrawToolbar(dc, rc, th);
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_MOUSEWHEEL) {
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {   // Ctrl+wheel: sample size
                SetSize(sampleSize_ * (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1.1f : 1.f / 1.1f));
                return true;
            }
            if (scroll_.Wheel(wp)) host.Invalidate();
            return true;
        }
        {
            bool h = sizeBtn_.hover, pr = sizeBtn_.pressed;
            if (sizeBtn_.Track(msg, pt)) { OpenSizeFlyout(); return true; }
            if (sizeBtn_.hover != h || sizeBtn_.pressed != pr) host.Invalidate();
            if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && sizeBtn_.pressed) return true;
        }
        float oldV = slider_.value;
        bool wasHover = slider_.hover, wasDrag = slider_.dragging;
        if (slider_.Track(msg, pt)) {
            if (slider_.value != oldV) SetSize(ValueToSize(slider_.value));
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) StopEditing();
            host.Invalidate();
            return true;
        }
        if (slider_.hover != wasHover || slider_.dragging != wasDrag) host.Invalidate();
        bool inField = ui::InRect(field_, pt);
        if (msg == WM_MOUSEMOVE && inField != fieldHover_) { fieldHover_ = inField; host.Invalidate(); }
        if (msg == WM_MOUSELEAVE && fieldHover_) { fieldHover_ = false; host.Invalidate(); }
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            if (inField) {
                StartEditing();
                caret_ = CaretFromX(pt.x);
                if (msg == WM_LBUTTONDBLCLK) caret_ = sample_.size();
                host.Invalidate();
                return true;
            }
            if (editing_) StopEditing();
            return pt.y < kBarH;   // toolbar background: swallow (no fullscreen on dbl-click there)
        }
        return false;
    }

    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        if (ui::InRect(field_, pt)) return LoadCursorW(nullptr, IDC_IBEAM);
        return nullptr;
    }

    bool WantsKey(UINT) override { return editing_; }

    bool OnKey(UINT vk, bool ctrl, bool) override {
        if (!editing_) {
            if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
            if (ctrl && (vk == VK_OEM_PLUS || vk == VK_ADD)) { SetSize(sampleSize_ * 1.1f); return true; }
            if (ctrl && (vk == VK_OEM_MINUS || vk == VK_SUBTRACT)) { SetSize(sampleSize_ / 1.1f); return true; }
            return false;
        }
        switch (vk) {
        case VK_ESCAPE: case VK_RETURN: case VK_TAB: StopEditing(); return true;
        case VK_BACK:
            if (caret_ > 0) {
                size_t from = ctrl ? WordStart(caret_) : PrevChar(caret_);
                sample_.erase(from, caret_ - from);
                caret_ = from;
                TextChanged();
            }
            return true;
        case VK_DELETE:
            if (caret_ < sample_.size()) { sample_.erase(caret_, NextChar(caret_) - caret_); TextChanged(); }
            return true;
        case VK_LEFT: if (caret_ > 0) caret_ = PrevChar(caret_); Blink(); return true;
        case VK_RIGHT: if (caret_ < sample_.size()) caret_ = NextChar(caret_); Blink(); return true;
        case VK_HOME: caret_ = 0; Blink(); return true;
        case VK_END: caret_ = sample_.size(); Blink(); return true;
        case 'V': if (ctrl) { Paste(); return true; } break;
        case 'C': if (ctrl) { fil::CopyText(host.Window(), SampleText()); return true; } break;
        }
        // Everything else is typing (arrives as WM_CHAR -> OnChar); keep it away from the host's
        // shortcuts (Space closes, F = fullscreen, arrows navigate). Function keys still pass.
        return !(vk >= VK_F1 && vk <= VK_F24);
    }

    bool OnChar(wchar_t ch) override {
        if (!editing_) return false;
        if (ch < 0x20 || ch == 0x7F) return true;   // control chars (Backspace, Ctrl+letters) are handled in OnKey
        if (sample_.size() >= kMaxSample) return true;
        sample_.insert(sample_.begin() + ptrdiff_t(caret_), ch);
        ++caret_;
        TextChanged();
        return true;
    }

    void OnTimer() override {   // caret blink
        if (!editing_) { host.StopTimer(); return; }
        caretOn_ = !caretOn_;
        host.Invalidate();
    }

    void BuildMenu(Menu& m) override {
        m.Add(kMiEdit, L"Edit sample text");
        m.Add(kMiReset, L"Reset sample text", nullptr, !sample_.empty());
        Menu& sz = m.Sub(L"Sample size");
        for (int i = 0; i < int(std::size(kMenuSizes)); ++i)
            sz.Radio(kMiSizeBase + UINT(i), Format(L"%d px", kMenuSizes[i]), int(sampleSize_ + 0.5f) == kMenuSizes[i]);
        m.Separator();
        m.Add(kMiCopyName, L"Copy font name");
        m.Add(kMiInstall, L"Install", nullptr, ExtIn(file_.ext, {L"ttf", L"otf", L"ttc"}));
    }

    void OnMenu(UINT id) override {
        if (id >= kMiSizeBase && id < kMiSizeBase + std::size(kMenuSizes)) { SetSize(float(kMenuSizes[id - kMiSizeBase])); return; }
        switch (id) {
        case kMiEdit: StartEditing(); caret_ = sample_.size(); host.Invalidate(); break;
        case kMiReset: sample_.clear(); caret_ = 0; TextChanged(); break;
        case kMiCopyName: if (fonts_) fil::CopyText(host.Window(), FontName()); break;
        case kMiInstall: {
            std::wstring path = file_.path;
            if (fil::DryRun(L"install font " + path)) { host.SetStatus(L"Would install " + FontName()); break; }
            // The shell's "install" verb on a font file (same as Explorer's Install): may show UAC /
            // progress UI, so run it off the UI thread.
            HWND owner = host.Window();
            AsyncSta([path, owner] { ShellExecuteW(owner, L"install", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); });
            break;
        }
        }
    }

    void OnDeviceLost() override { ui_.DropDevice(); }
    void Close() override {
        host.StopTimer();
        blocks_.clear();
        fonts_.reset();
    }

private:
    struct Block {
        enum Kind { Text, Rule, Grid } kind = Text;
        ComPtr<IDWriteTextLayout> tl;
        float x = 0, y = 0, w = 0, h = 0;
        bool dimmed = false;
        int face = 0;
        float cell = 0;
        int cols = 0;
    };

    static float SizeToValue(float s) { return std::sqrt((s - kMinSize) / (kMaxSize - kMinSize)); }
    static float ValueToSize(float v) { return kMinSize + (kMaxSize - kMinSize) * v * v; }   // finer steps at small sizes

    std::wstring SampleText() const { return sample_.empty() ? std::wstring(kPangram) : sample_; }
    std::wstring FontName() const {
        if (!fonts_) return {};
        const Face& f = fonts_->faces[0];
        std::wstring n = f.family;
        if (!f.style.empty() && _wcsicmp(f.style.c_str(), L"Regular") != 0) n += L" " + f.style;
        return n;
    }

    void SetSize(float s) {
        s = std::clamp(std::round(s), kMinSize, kMaxSize);
        if (s == sampleSize_) { host.Invalidate(); return; }
        sampleSize_ = s;
        slider_.value = slider_.dragging ? slider_.value : SizeToValue(s);
        layoutW_ = -1;
        host.Invalidate();
    }
    void StartEditing() {
        if (!editing_) { editing_ = true; host.StartTimer(530); }
        Blink();
    }
    void StopEditing() {
        if (!editing_) return;
        editing_ = false;
        host.StopTimer();
        host.Invalidate();
    }
    void Blink() { caretOn_ = true; if (editing_) host.StartTimer(530); host.Invalidate(); }
    void TextChanged() { layoutW_ = -1; Blink(); }
    void Paste() {
        if (!OpenClipboard(host.Window())) return;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                std::wstring t = p;
                GlobalUnlock(h);
                for (auto& c : t) if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
                t = t.substr(0, kMaxSample - std::min(kMaxSample, sample_.size()));
                sample_.insert(caret_, t);
                caret_ += t.size();
            }
        }
        CloseClipboard();
        TextChanged();
    }
    size_t PrevChar(size_t i) const {
        if (i == 0) return 0;
        --i;
        if (i > 0 && IS_LOW_SURROGATE(sample_[i]) && IS_HIGH_SURROGATE(sample_[i - 1])) --i;
        return i;
    }
    size_t NextChar(size_t i) const {
        if (i >= sample_.size()) return sample_.size();
        ++i;
        if (i < sample_.size() && IS_LOW_SURROGATE(sample_[i])) ++i;
        return i;
    }
    size_t WordStart(size_t i) const {
        while (i > 0 && iswspace(sample_[i - 1])) --i;
        while (i > 0 && !iswspace(sample_[i - 1])) --i;
        return i;
    }

    // ---- toolbar: [ sample text field ............ ]  Size ----o------  64 px
    ComPtr<IDWriteTextLayout> FieldLayout() {
        const Theme& th = host.GetTheme();
        if (!fieldFmt_) fieldFmt_ = fil::MakeFormat(host, th.uiFont, 14.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        if (fieldFmt_) fieldFmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ComPtr<IDWriteTextLayout> tl;
        if (fieldFmt_)
            host.DWrite()->CreateTextLayout(sample_.c_str(), UINT32(sample_.size()), fieldFmt_.Get(), 100000.f,
                                            field_.bottom - field_.top, &tl);
        return tl;
    }
    float CaretX(IDWriteTextLayout* tl, size_t pos) {
        if (!tl || sample_.empty()) return 0;
        FLOAT x = 0, y = 0;
        DWRITE_HIT_TEST_METRICS m{};
        tl->HitTestTextPosition(UINT32(pos), FALSE, &x, &y, &m);
        return x;
    }
    size_t CaretFromX(float x) {
        auto tl = FieldLayout();
        if (!tl || sample_.empty()) return sample_.size();
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        tl->HitTestPoint(x - (field_.left + 12) + fieldScroll_, 4, &trailing, &inside, &m);
        return std::min<size_t>(sample_.size(), m.textPosition + (trailing ? m.length : 0));
    }

    // Sample size dropdown (the pill's "64 px" button): a flyout like every other bar dropdown.
    void OpenSizeFlyout() {
        std::vector<ui::FlyoutItem> items;
        items.push_back({0, L"Sample size", 0, false, false, false, L"", nullptr, true});
        for (int sz : kMenuSizes) items.push_back({sz, Format(L"%d px", sz), 0, int(sampleSize_ + 0.5f) == sz});
        auto self = std::static_pointer_cast<FontPreviewer>(shared_from_this());
        ui::Flyout::Show(host, host.Window(), fil::ScreenRect(host, sizeBtn_.rect), std::move(items),
                         [self](int id) { if (!self->Cancelled() && id > 0) self->SetSize(float(id)); });
    }

    // ---- toolbar pill: [ sample text field ............ ] | Aa  ----o------  [ 64 px v ]
    void DrawToolbar(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, const Theme& th) {
        namespace Tok = ui::Tok;
        ui::Painter p(dc, th, host.DWrite());
        float W = rc.right - rc.left, m = fil::PageMargin(W);
        p.FillRound(D2D1::RectF(rc.left, rc.top, rc.right, rc.top + kBarH), 0, th.bg);   // opaque strip: the specimen scrolls under it
        D2D1_RECT_F pill = D2D1::RectF(rc.left + m, rc.top + Tok::S2, rc.right - m, rc.top + Tok::S2 + Tok::PillH);
        p.Panel(pill, Tok::Radius);
        D2D1_RECT_F pin = D2D1::RectF(pill.left + Tok::PillPad, pill.top + Tok::PillPad, pill.right - Tok::PillPad, pill.bottom - Tok::PillPad);
        std::wstring sizeText = Format(L"%.0f px", sampleSize_);
        float sizeW = std::max(72.f, p.MeasureText(sizeText, Tok::Text) + Tok::S3 * 2 + Tok::Icon);
        float sliderW = std::clamp(W * 0.2f, 96.f, 200.f);
        float rightW = Tok::Btn + Tok::BtnGap + sliderW + Tok::BtnGap + sizeW;
        float fieldW = std::max(80.f, (pin.right - pin.left) - rightW - 2 * Tok::GroupGap);
        ui::Row row(pin);
        int fieldSlot = row.Left(fieldW);
        row.SepRight();
        int glyphSlot = row.Right(Tok::Btn);
        int sliderSlot = row.Right(sliderW);
        int sizeSlot = row.Right(sizeW);
        row.Layout();
        for (auto& sep : row.Separators()) p.FillRound(sep, 0, th.border);
        field_ = row.Rect(fieldSlot);
        slider_.rect = row.Rect(sliderSlot);
        sizeBtn_.rect = row.Rect(sizeSlot);
        p.Glyph(ui::Icon::Font, row.Rect(glyphSlot), Tok::Icon, th.textDim);

        // Win11 text box: soft fill, hairline border, accent underline when focused.
        p.TextField(field_, fieldHover_, editing_);

        D2D1_RECT_F inner = D2D1::RectF(field_.left + 12, field_.top, field_.right - 12, field_.bottom);
        if (sample_.empty()) {
            p.Text(L"Type here to preview", inner, 14.f, th.textDim);
            if (editing_ && caretOn_)
                p.FillRound(D2D1::RectF(inner.left, inner.top + 9, inner.left + 1, inner.bottom - 9), 0, th.text);
        } else {
            auto tl = FieldLayout();
            float cx = CaretX(tl.Get(), caret_);
            float vis = inner.right - inner.left;
            if (cx - fieldScroll_ > vis - 2) fieldScroll_ = cx - vis + 2;   // keep the caret in view
            if (cx - fieldScroll_ < 0) fieldScroll_ = cx;
            dc->PushAxisAlignedClip(inner, D2D1_ANTIALIAS_MODE_ALIASED);
            if (tl) dc->DrawTextLayout(D2D1::Point2F(inner.left - fieldScroll_, inner.top), tl.Get(), p.Brush(th.text));
            if (editing_ && caretOn_)
                p.FillRound(D2D1::RectF(inner.left + cx - fieldScroll_, inner.top + 9, inner.left + cx - fieldScroll_ + 1,
                                        inner.bottom - 9), 0, th.text);
            dc->PopAxisAlignedClip();
        }

        p.Slider(slider_);
        // Dropdown button: label + chevron (the chevron is a Fluent glyph, so it is drawn separately).
        p.TextButton(sizeBtn_, L"");
        D2D1_RECT_F sr = sizeBtn_.rect;
        float lh = Tok::Text * 1.4f, ty = (sr.top + sr.bottom - lh) / 2;
        p.Text(sizeText, D2D1::RectF(sr.left + Tok::S3, ty, sr.right - Tok::S3 - Tok::Icon, ty + lh), Tok::Text, th.text);
        p.Glyph(ui::Icon::ChevronDown, D2D1::RectF(sr.right - Tok::S3 - Tok::Icon, sr.top, sr.right - Tok::S3, sr.bottom), 10.f, th.textDim);
        if (slider_.hoverAnim.Running() || sizeBtn_.hoverAnim.Running()) host.Invalidate();
    }

    ComPtr<IDWriteTextFormat> FaceFormat(const Face& f, float size, bool wrap) {
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(host.DWrite()->CreateTextFormat(f.family.c_str(), fonts_->collection.Get(), f.weight, f.fstyle,
                                                   f.stretch, size, L"en-us", &fmt)))
            return nullptr;
        if (!wrap) {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            // Waterfall lines wider than the page end in an ellipsis instead of half a glyph.
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            host.DWrite()->CreateEllipsisTrimmingSign(fmt.Get(), &ell);
            fmt->SetTrimming(&tr, ell.Get());
        }
        else fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        return fmt;
    }

    float AddText(const std::wstring& s, IDWriteTextFormat* fmt, float x, float y, float w, bool dimmed) {
        if (!fmt) return 0;
        Block b;
        b.kind = Block::Text;
        if (FAILED(host.DWrite()->CreateTextLayout(s.c_str(), UINT32(s.size()), fmt, w, 10000.f, &b.tl))) return 0;
        DWRITE_TEXT_METRICS m{};
        b.tl->GetMetrics(&m);
        b.x = x;
        b.y = y;
        b.w = w;
        b.h = m.height;
        b.dimmed = dimmed;
        blocks_.push_back(b);
        return m.height;
    }

    void Layout(float W) {
        layoutW_ = W;
        blocks_.clear();
        float m = fil::PageMargin(W), cw = std::max(120.f, W - 2 * m);
        std::wstring sample = SampleText();
        float y = 22;
        for (size_t i = 0; i < fonts_->faces.size(); ++i) {
            const Face& f = fonts_->faces[i];
            if (i) {
                y += 28;
                Block r;
                r.kind = Block::Rule;
                r.x = m; r.y = y; r.w = cw;
                blocks_.push_back(r);
                y += 28;
            }
            auto name = FaceFormat(f, 30.f, true);
            y += AddText(f.family.empty() ? L"(unnamed)" : f.family, name.Get(), m, y, cw, false) + 2;
            std::wstring meta = f.style;
            if (!f.version.empty()) meta += L"  ·  " + f.version;
            meta += L"  ·  " + fil::Group(f.glyphs) + L" glyphs";
            y += AddText(meta, ui_.dim.Get(), m, y, cw, true) + 18;
            // The sample at the chosen size (wraps).
            auto big = FaceFormat(f, sampleSize_, true);
            y += AddText(sample, big.Get(), m, y, cw, false) + 22;
            for (float sz : kSizes) {
                auto fmt = FaceFormat(f, sz, false);
                float label = 34;
                AddText(Format(L"%.0f", sz), ui_.dim.Get(), m, y + std::max(0.f, sz * 0.9f - 14.f), label, true);
                y += AddText(sample, fmt.Get(), m + label, y, cw - label, false) + std::max(6.f, sz * 0.18f);
            }
            y += 18;
            auto mid = FaceFormat(f, 28.f, true);
            y += AddText(kAlphabet, mid.Get(), m, y, cw, false) + 10;
            y += AddText(kDigits, mid.Get(), m, y, cw, false) + 24;
            // Glyph grid (first glyphs by index - shows symbol fonts too).
            Block g;
            g.kind = Block::Grid;
            g.face = int(i);
            g.cell = 52;
            g.cols = std::max(1, int(cw / g.cell));
            UINT32 n = std::min(f.glyphs, kGridGlyphs);
            int rows = int((n + UINT32(g.cols) - 1) / UINT32(g.cols));
            g.x = m; g.y = y; g.w = g.cols * g.cell; g.h = rows * g.cell;
            blocks_.push_back(g);
            y += g.h;
        }
        contentH_ = y + 32;
    }

    void DrawGrid(ID2D1DeviceContext* dc, const Block& b, float y0, const D2D1_RECT_F& rc, const Theme& th) {
        const Face& f = fonts_->faces[size_t(b.face)];
        DWRITE_FONT_METRICS fm{};
        f.face->GetMetrics(&fm);
        float em = 28.f, k = em / fm.designUnitsPerEm;
        float asc = fm.ascent * k, desc = fm.descent * k;
        UINT32 n = std::min(f.glyphs, kGridGlyphs);
        D2D1_COLOR_F cellBg = th.subtleHover;
        for (UINT32 i = 0; i < n; ++i) {
            int r = int(i) / b.cols, c = int(i) % b.cols;
            float x = b.x + c * b.cell, y = y0 + r * b.cell;
            if (y > rc.bottom) break;
            if (y + b.cell < rc.top) continue;
            ui_.br->SetColor(cellBg);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 2, y + 2, x + b.cell - 2, y + b.cell - 2), 4, 4),
                                     ui_.br.Get());
            UINT16 gi = UINT16(i);
            DWRITE_GLYPH_METRICS gm{};
            f.face->GetDesignGlyphMetrics(&gi, 1, &gm, FALSE);
            float adv = gm.advanceWidth * k;
            float scaleDown = adv > b.cell - 8 ? (b.cell - 8) / adv : 1.f;
            FLOAT advance = 0;
            DWRITE_GLYPH_OFFSET off{};
            DWRITE_GLYPH_RUN run{};
            run.fontFace = f.face.Get();
            run.fontEmSize = em * scaleDown;
            run.glyphCount = 1;
            run.glyphIndices = &gi;
            run.glyphAdvances = &advance;
            run.glyphOffsets = &off;
            float gx = x + (b.cell - adv * scaleDown) / 2;
            float base = y + (b.cell - (asc + desc) * scaleDown) / 2 + asc * scaleDown;
            ui_.br->SetColor(th.text);
            dc->DrawGlyphRun(D2D1::Point2F(gx, base), &run, ui_.br.Get());
        }
    }

    FileInfo file_;
    std::shared_ptr<FontSet> fonts_;
    std::vector<Block> blocks_;
    float layoutW_ = -1, contentH_ = 0;
    fil::Ui ui_;
    fil::Scroller scroll_;
    // sample text field + size slider
    std::wstring sample_;
    size_t caret_ = 0;
    bool editing_ = false, caretOn_ = true, fieldHover_ = false;
    float fieldScroll_ = 0, sampleSize_ = 64;
    D2D1_RECT_F field_{};
    ui::Slider slider_;
    ui::Button sizeBtn_;
    ComPtr<IDWriteTextFormat> fieldFmt_;
};

} // namespace

void RegisterFontPreviewer() {
    PreviewerDesc d{L"files.font", kPrioDocument,
                    [](const FileInfo& f) {
                        return !f.isDir && ExtIn(f.ext, {L"ttf", L"otf", L"ttc", L"otc", L"woff", L"woff2"});
                    },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<FontPreviewer>(h); }};
    d.category = L"Fonts";
    d.exts = L"ttf otf ttc otc woff woff2";
    d.about = L"TrueType, OpenType (CFF), collections and WOFF/WOFF2 rendered with DirectWrite from memory - the font "
              L"is never installed or locked. Every face gets its name, version, a sample at any size, a size "
              L"waterfall, the alphabet, digits and punctuation and a glyph grid. Click the sample field to type your "
              L"own text; the slider (or Ctrl+wheel) sets the sample size. Right-click to copy the font name or "
              L"install it.";
    AddPreviewer(d);
}

// Thumbnail: "Ag" in the font on paper, or its first few characters when it has no Latin letters (icons, other scripts).
// Outlines, not a text layout: they fit the box exactly, whatever the font's line metrics say.
bool fil::FontThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out) {
    ComPtr<IDWriteFactory> dw;
    ComPtr<ID2D1Factory> d2d;
    std::wstring err;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()))) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))) return false;
    auto fonts = LoadFonts(dw.Get(), path, err);
    if (!fonts) return false;
    const Face* best = &fonts->faces[0];   // a collection or a variable font: the regular one
    for (auto& f : fonts->faces)
        if (f.fstyle == DWRITE_FONT_STYLE_NORMAL && std::abs(int(f.weight) - 400) < std::abs(int(best->weight) - 400)) best = &f;
    IDWriteFontFace3* face = best->face.Get();
    std::vector<UINT32> text;
    if (face->HasCharacter(L'A') && face->HasCharacter(L'g') && !face->IsSymbolFont()) text = {L'A', L'g'};
    else {
        UINT32 n = 0;
        face->GetUnicodeRanges(0, nullptr, &n);
        std::vector<DWRITE_UNICODE_RANGE> ranges(std::min(n, 4096u));
        if (ranges.empty() || (FAILED(face->GetUnicodeRanges(UINT32(ranges.size()), ranges.data(), &n)) && !n)) return false;
        for (auto& r : ranges)
            for (UINT32 c = r.first; c <= r.last && text.size() < 3; ++c)
                if (c > 0x20 && (c < 0x7F || c > 0xA0) && (c < 0x2000 || c > 0x206F)) text.push_back(c);
    }
    if (text.empty()) return false;
    std::vector<UINT16> glyphs(text.size());
    std::vector<DWRITE_GLYPH_METRICS> m(text.size());
    DWRITE_FONT_METRICS1 fm{};
    face->GetMetrics(&fm);
    if (!fm.designUnitsPerEm || FAILED(face->GetGlyphIndices(text.data(), UINT32(text.size()), glyphs.data())) ||
        FAILED(face->GetDesignGlyphMetrics(glyphs.data(), UINT32(glyphs.size()), m.data()))) return false;
    std::vector<float> adv;
    for (auto& g : m) adv.push_back(100.f * g.advanceWidth / fm.designUnitsPerEm);
    ComPtr<ID2D1PathGeometry> path2;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2d->CreatePathGeometry(&path2)) || FAILED(path2->Open(&sink)) ||
        FAILED(face->GetGlyphRunOutline(100, glyphs.data(), adv.data(), nullptr, UINT32(glyphs.size()), FALSE, FALSE, sink.Get())) ||
        FAILED(sink->Close())) return false;
    D2D1_RECT_F b{};
    if (FAILED(path2->GetBounds(nullptr, &b)) || !(b.right - b.left > .5f) || !(b.bottom - b.top > .5f)) return false;
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> ink;
    if (FAILED(wic->CreateBitmap(UINT(px), UINT(px), GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)) ||
        FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(), &rt)) ||
        FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0x202020), &ink))) return false;
    const float w = b.right - b.left, h = b.bottom - b.top, k = std::min(px * .72f / w, px * .62f / h);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0xFFFFFF));
    rt->SetTransform(D2D1::Matrix3x2F::Translation(-(b.left + b.right) / 2, -(b.top + b.bottom) / 2) * D2D1::Matrix3x2F::Scale(k, k) *
                     D2D1::Matrix3x2F::Translation(px / 2.f, px / 2.f));
    rt->FillGeometry(path2.Get(), ink.Get());
    return SUCCEEDED(rt->EndDraw()) && thumbs::FromBitmap(bmp.Get(), px, wic, out);
}

} // namespace glimpse
