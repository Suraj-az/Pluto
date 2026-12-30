// Pluto - Quick Edit: fonts (edit.font) - TrueType / OpenType (.ttf .otf) and WOFF.
//   - edit the naming metadata: family, style, full name, PostScript name, version, typographic family / style,
//     copyright, manufacturer, designer, description, license;
//   - convert: save as TTF / OTF or WOFF (either way round);
//   - live sample of the font (DirectWrite, from memory) at several sizes.
// Glyph outlines are never touched. Saving rewrites the 'name' table and rebuilds the table directory with
// fresh checksums and head.checkSumAdjustment. WOFF2 (Brotli) and collections (.ttc / .otc) aren't editable.
#include "edit/edit_doc.h"
#include "edit/edit_zip.h"
#ifdef GLIMPSE_WITH_FILES
#include "files/fil_zip.h"   // raw DEFLATE decoder for WOFF tables
#endif
#include <dwrite_3.h>
#include <algorithm>
#include <map>
#include <tuple>

namespace glimpse::edit {
namespace {
using doc::TextField;

uint16_t BE16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t BE32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void W16(std::string& s, uint16_t v) { s += char(v >> 8); s += char(v & 0xFF); }
void W32(std::string& s, uint32_t v) { for (int i = 3; i >= 0; --i) s += char((v >> (8 * i)) & 0xFF); }
void Put32(std::string& s, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) s[at + i] = char((v >> (8 * (3 - i))) & 0xFF); }

uint32_t TableSum(const std::string& t) {
    uint32_t sum = 0;
    size_t n = (t.size() + 3) & ~size_t(3);
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) v = (v << 8) | (i + k < t.size() ? uint8_t(t[i + k]) : 0);
        sum += v;
    }
    return sum;
}

struct Font {
    std::string metadata, privateData;
    uint32_t metaOriginalSize = 0, version = 0x00010000;
    uint32_t flavor = 0x00010000;               // 0x00010000 TrueType, 'OTTO' CFF
    std::map<uint32_t, std::string> tables;     // tag -> data (uncompressed)
};

uint32_t Tag(const char* t) { return (uint32_t(uint8_t(t[0])) << 24) | (uint32_t(uint8_t(t[1])) << 16) | (uint32_t(uint8_t(t[2])) << 8) | uint8_t(t[3]); }

bool ParseSfnt(const std::string& d, Font& f, std::wstring& err) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(d.data());
    if (d.size() < 12) { err = L"not a font"; return false; }
    f.flavor = BE32(p);
    if (f.flavor == Tag("ttcf")) { err = L"font collections (.ttc) can't be edited"; return false; }
    if (f.flavor != 0x00010000 && f.flavor != Tag("OTTO") && f.flavor != Tag("true")) { err = L"not a TrueType / OpenType font"; return false; }
    uint16_t n = BE16(p + 4);
    if (12 + size_t(n) * 16 > d.size()) { err = L"damaged table directory"; return false; }
    for (uint16_t i = 0; i < n; ++i) {
        const uint8_t* r = p + 12 + i * 16;
        uint32_t off = BE32(r + 8), len = BE32(r + 12);
        if (uint64_t(off) + len > d.size()) { err = L"damaged table"; return false; }
        f.tables[BE32(r)] = d.substr(off, len);
    }
    return true;
}

bool ParseWoff(const std::string& d, Font& f, std::wstring& err) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(d.data());
    if (d.size() < 44 || BE32(p) != Tag("wOFF")) { err = L"not a WOFF font"; return false; }
    f.flavor = BE32(p + 4);
    if (f.flavor != Tag("OTTO") && f.flavor != Tag("true") && f.flavor != 0x00010000) {
        err = L"Unsupported WOFF outlines"; return false;
    }
    auto block = [&](size_t field, std::string& out) {
        uint32_t off = BE32(p + field), len = BE32(p + field + 4);
        if ((off == 0) != (len == 0) || uint64_t(off) + len > d.size()) return false;
        out = d.substr(off, len);
        return true;
    };
    f.version = BE32(p + 20);
    f.metaOriginalSize = BE32(p + 32);
    if (!block(24, f.metadata) || !block(36, f.privateData)) { err = L"Damaged WOFF metadata"; return false; }
    uint16_t n = BE16(p + 12);
    if (44 + size_t(n) * 20 > d.size()) { err = L"damaged WOFF directory"; return false; }
    for (uint16_t i = 0; i < n; ++i) {
        const uint8_t* r = p + 44 + i * 20;
        uint32_t off = BE32(r + 4), comp = BE32(r + 8), orig = BE32(r + 12);
        if (uint64_t(off) + comp > d.size()) { err = L"damaged WOFF table"; return false; }
        std::string t;
        if (comp == orig) t = d.substr(off, comp);
        else {
#ifdef GLIMPSE_WITH_FILES
            if (comp < 2 || !glimpse::zip::Inflate(reinterpret_cast<const uint8_t*>(d.data()) + off + 2, comp - 2, t, orig + 1) || t.size() != orig) {
                err = L"damaged WOFF data";
                return false;
            }
#else
            err = L"this WOFF font couldn't be unpacked";
            return false;
#endif
        }
        f.tables[BE32(r)] = std::move(t);
    }
    return true;
}

// Rebuild an sfnt: directory sorted by tag, 4-byte aligned tables, checksums, head.checkSumAdjustment.
std::string BuildSfnt(Font f) {
    auto head = f.tables.find(Tag("head"));
    if (head != f.tables.end() && head->second.size() >= 12) Put32(head->second, 8, 0);
    uint16_t n = uint16_t(f.tables.size());
    uint16_t es = 0;
    while ((1u << (es + 1)) <= n) ++es;
    std::string o;
    W32(o, f.flavor);
    W16(o, n);
    W16(o, uint16_t(16u << es));
    W16(o, es);
    W16(o, uint16_t(n * 16 - (16u << es)));
    size_t off = 12 + size_t(n) * 16;
    std::string body;
    size_t headAt = 0;
    for (auto& [tag, t] : f.tables) {
        W32(o, tag);
        W32(o, TableSum(t));
        W32(o, uint32_t(off + body.size()));
        W32(o, uint32_t(t.size()));
        if (tag == Tag("head")) headAt = off + body.size();
        body += t;
        while (body.size() % 4) body += '\0';
    }
    o += body;
    if (headAt && headAt + 12 <= o.size()) Put32(o, headAt + 8, 0xB1B0AFBAu - TableSum(o));
    return o;
}

std::string BuildWoff(const Font& f) {
    std::string sfnt = BuildSfnt(f);   // checksums + adjusted head
    Font fixed;
    std::wstring e;
    ParseSfnt(sfnt, fixed, e);
    uint16_t n = uint16_t(fixed.tables.size());
    std::string dir, data;
    size_t off = 44 + size_t(n) * 20;
    for (auto& [tag, t] : fixed.tables) {
        std::string z = "\x78\x9C" + zipw::DeflateRaw(t.data(), t.size());
        uint32_t a = 1, b = 0;   // adler32
        for (unsigned char c : t) { a = (a + c) % 65521; b = (b + a) % 65521; }
        W32(z, (b << 16) | a);
        const std::string& use = z.size() < t.size() ? z : t;
        W32(dir, tag);
        W32(dir, uint32_t(off + data.size()));
        W32(dir, uint32_t(use.size()));
        W32(dir, uint32_t(t.size()));
        W32(dir, TableSum(t));
        data += use;
        while (data.size() % 4) data += '\0';
    }
    std::string o;
    W32(o, Tag("wOFF"));
    W32(o, f.flavor);
    W32(o, uint32_t(44 + dir.size() + data.size()));
    W16(o, n);
    W16(o, 0);
    W32(o, uint32_t(sfnt.size()));
    W32(o, f.version);
    W32(o, f.metadata.empty() ? 0 : uint32_t(off + data.size()));
    W32(o, uint32_t(f.metadata.size())); W32(o, f.metaOriginalSize);
    data += f.metadata;
    while (data.size() % 4) data += char(0);
    W32(o, f.privateData.empty() ? 0 : uint32_t(off + data.size()));
    W32(o, uint32_t(f.privateData.size()));
    data += f.privateData;
    Put32(o, 8, uint32_t(off + data.size()));
    return o + dir + data;
}

// ------------------------------------------------------------------ the name table
struct NameRec { uint16_t platform, encoding, language, id; std::string bytes; };

std::vector<NameRec> ParseName(const std::string& t) {
    std::vector<NameRec> v;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(t.data());
    if (t.size() < 6) return v;
    uint16_t count = BE16(p + 2), storage = BE16(p + 4);
    for (uint16_t i = 0; i < count && 6 + size_t(i + 1) * 12 <= t.size(); ++i) {
        const uint8_t* r = p + 6 + i * 12;
        NameRec n{BE16(r), BE16(r + 2), BE16(r + 4), BE16(r + 6), {}};
        size_t len = BE16(r + 8), off = size_t(storage) + BE16(r + 10);
        if (off + len <= t.size()) n.bytes = t.substr(off, len);
        v.push_back(std::move(n));
    }
    return v;
}

std::wstring Decode(const NameRec& r) {
    std::wstring s;
    if (r.platform == 3 || r.platform == 0) {
        for (size_t i = 0; i + 1 < r.bytes.size(); i += 2) s += wchar_t((uint8_t(r.bytes[i]) << 8) | uint8_t(r.bytes[i + 1]));
    } else {
        int n = MultiByteToWideChar(10000, 0, r.bytes.data(), int(r.bytes.size()), nullptr, 0);   // Mac Roman
        s.assign(size_t(n), L'\0');
        MultiByteToWideChar(10000, 0, r.bytes.data(), int(r.bytes.size()), s.data(), n);
    }
    return s;
}

std::wstring GetName(const std::vector<NameRec>& v, uint16_t id) {
    const NameRec* best = nullptr;
    int bestScore = -1;
    for (auto& r : v) {
        if (r.id != id) continue;
        int sc = r.platform == 3 && r.language == 0x409 ? 4 : r.platform == 3 ? 3 : r.platform == 0 ? 2 : r.platform == 1 && r.language == 0 ? 1 : 0;
        if (sc > bestScore) { bestScore = sc; best = &r; }
    }
    return best ? Decode(*best) : std::wstring();
}

std::string BuildName(const std::string& original, std::vector<NameRec> v, const std::map<uint16_t, std::wstring>& set) {
    // The panel edits the Windows English name. Every other platform, locale and encoding is kept as it was.
    for (auto& [id, val] : set) {
        auto windowsEnglish = [id](const NameRec& r) {
            return r.id == id && r.platform == 3 && r.language == 0x409 && (r.encoding == 1 || r.encoding == 10);
        };
        if (val.empty()) {   // a cleared field removes the Windows English record instead of storing an empty name
            v.erase(std::remove_if(v.begin(), v.end(), windowsEnglish), v.end());
            continue;
        }
        NameRec w{3, 1, 0x409, id, {}};
        for (wchar_t c : val) { w.bytes += char(c >> 8); w.bytes += char(c); }
        bool replaced = false;
        for (auto& r : v) {
            if (windowsEnglish(r)) { r.bytes = w.bytes; replaced = true; }
        }
        if (!replaced) v.push_back(std::move(w));
    }
    const auto* p = reinterpret_cast<const uint8_t*>(original.data());
    uint16_t format = 0;
    std::vector<std::string> tags;
    if (!original.empty()) {
        if (original.size() < 6) return {};
        format = BE16(p);
        size_t count = BE16(p + 2), storage = BE16(p + 4), end = 6 + 12 * count;
        if (format > 1 || end > storage || storage > original.size()) return {};
        for (size_t i = 0; i < count; ++i) {
            const auto* r = p + 6 + 12 * i;
            if (storage + BE16(r + 10) + BE16(r + 8) > original.size()) return {};
        }
        if (format == 1) {
            if (end + 2 > storage) return {};
            size_t n = BE16(p + end);
            if (end + 2 + 4 * n > storage) return {};
            for (size_t i = 0; i < n; ++i) {
                const auto* r = p + end + 2 + 4 * i;
                size_t off = storage + BE16(r + 2), len = BE16(r);
                if (off + len > original.size()) return {};
                tags.push_back(original.substr(off, len));
            }
        }
    }
    std::sort(v.begin(), v.end(), [](const NameRec& a, const NameRec& b) {
        return std::tie(a.platform, a.encoding, a.language, a.id) < std::tie(b.platform, b.encoding, b.language, b.id);
    });
    std::string recs, storage;
    if (6 + 12 * v.size() + (format ? 2 + 4 * tags.size() : 0) > 65535) return {};
    for (auto& r : v) {
        if (storage.size() > 65535 || r.bytes.size() > 65535) return {};
        W16(recs, r.platform); W16(recs, r.encoding); W16(recs, r.language); W16(recs, r.id);
        W16(recs, uint16_t(r.bytes.size()));
        W16(recs, uint16_t(storage.size()));
        storage += r.bytes;
    }
    std::string o;
    if (format) {
        W16(recs, uint16_t(tags.size()));
        for (auto& tag : tags) {
            if (storage.size() > 65535) return {};
            W16(recs, uint16_t(tag.size())); W16(recs, uint16_t(storage.size()));
            storage += tag;
        }
    }
    W16(o, format);
    W16(o, uint16_t(v.size()));
    W16(o, uint16_t(6 + recs.size()));
    return o + recs + storage;
}

struct Field { uint16_t id; const wchar_t* label; };
const Field kFields[] = {
    {1, L"Family"}, {2, L"Style"}, {4, L"Full name"}, {6, L"PostScript name"},
    {16, L"Typographic family"}, {17, L"Typographic style"}, {5, L"Version"}, {8, L"Manufacturer"},
    {9, L"Designer"}, {0, L"Copyright"}, {13, L"License"}, {10, L"Description"},
};
constexpr int kNum = int(std::size(kFields));
constexpr float kPad = ui::Tok::S4, kFieldH = ui::Tok::Ctl, kRowGap = 56.f;

// ------------------------------------------------------------------ DirectWrite sample from memory
// DirectWrite can draw a character by silently substituting a system font.
// Check the source face's nominal character map AND inspect the shaped runs.
// Missing code points and actual fallback are different for combining scripts.
struct Coverage {
    unsigned total = 0, missing = 0;
    bool available = false, fallback = false, tofu = false;
    std::wstring examples;

    std::wstring Summary() const {
        if (!available) return L"Coverage unavailable";
        return Format(L"%u of %u characters mapped · %u missing", total - missing, total, missing);
    }
};

class RunCheck final : public IDWriteTextRenderer {
public:
    RunCheck(IDWriteFontCollection* source, Coverage& result) : source_(source), result_(result) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid != __uuidof(IUnknown) && riid != __uuidof(IDWriteTextRenderer) &&
            riid != __uuidof(IDWritePixelSnapping)) return E_NOINTERFACE;
        *out = static_cast<IDWriteTextRenderer*>(this);
        AddRef();
        return S_OK;
    }
    // Stack object borrowed only by the synchronous layout Draw call.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* v) override { *v = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override { *m = {1, 0, 0, 1, 0, 0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* v) override { *v = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
        ComPtr<IDWriteFont> font;
        HRESULT hr = source_->GetFontFromFontFace(run->fontFace, &font);
        if (hr == DWRITE_E_NOFONT) result_.fallback = true;
        else if (FAILED(hr)) return hr;
        for (UINT32 i = 0; i < run->glyphCount; ++i)
            if (!run->glyphIndices[i]) result_.tofu = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
private:
    IDWriteFontCollection* source_;
    Coverage& result_;
};

// The sliders of a variable font, read from its fvar table.
struct FontAxis { uint32_t tag = 0; float low = 0, start = 0, high = 0; bool hidden = false; std::wstring name; };
struct FontStyle { std::wstring name; std::vector<float> at; };
struct Variations {
    std::vector<FontAxis> axes;
    std::vector<FontStyle> styles;
    std::vector<float> Start() const { std::vector<float> v; for (auto& a : axes) v.push_back(a.start); return v; }
};
std::wstring AxisName(uint32_t tag, const std::wstring& given) {
    if (!given.empty()) return given.substr(0, 60);
    const std::pair<uint32_t, const wchar_t*> known[] = {{Tag("wght"), L"Weight"}, {Tag("wdth"), L"Width"}, {Tag("slnt"), L"Slant"},
                                                         {Tag("ital"), L"Italic"}, {Tag("opsz"), L"Optical size"}};
    for (auto& [t, name] : known) if (t == tag) return name;
    std::wstring s;
    for (int k = 24; k >= 0; k -= 8) if (wchar_t c = wchar_t((tag >> k) & 0xFF); c > 32 && c < 127) s += c;
    return s;
}
Variations ReadVariations(const std::string& t, const std::vector<NameRec>& names) {
    Variations out;
    auto d = reinterpret_cast<const uint8_t*>(t.data());
    if (t.size() < 16 || BE16(d) != 1) return out;
    const size_t at = BE16(d + 4), count = BE16(d + 8), size = BE16(d + 10), styles = BE16(d + 12), styleSize = BE16(d + 14);
    if (!count || count > 64 || size < 20 || at < 16 || at + count * size > t.size()) return out;
    auto fixed = [&](const uint8_t* p) { return float(int32_t(BE32(p))) / 65536.f; };
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* a = d + at + i * size;
        FontAxis x;
        x.tag = BE32(a); x.low = fixed(a + 4); x.start = fixed(a + 8); x.high = fixed(a + 12);
        x.hidden = BE16(a + 16) & 1;
        x.name = AxisName(x.tag, GetName(names, BE16(a + 18)));
        if (!(x.low <= x.start && x.start <= x.high)) return {};
        out.axes.push_back(std::move(x));
    }
    const size_t from = at + count * size;
    if (styleSize < 4 + count * 4 || from + styles * styleSize > t.size()) return out;
    for (size_t i = 0; i < std::min<size_t>(styles, 200); ++i) {
        const uint8_t* s = d + from + i * styleSize;
        FontStyle style{GetName(names, BE16(s)), {}};
        for (size_t k = 0; k < count; ++k) style.at.push_back(std::clamp(fixed(s + 4 + k * 4), out.axes[k].low, out.axes[k].high));
        if (style.name.empty()) style.name = Format(L"Style %zu", i + 1);
        out.styles.push_back(std::move(style));
    }
    return out;
}

class SampleFont {
public:
    ~SampleFont() { Reset(); }
    void Reset() {
        collection_.Reset();
        if (loader_ && factory_) factory_->UnregisterFontFileLoader(loader_.Get());
        loader_.Reset(); factory_.Reset(); file_.Reset();
        family_.clear();
    }
    bool Load(IDWriteFactory* dw, std::string sfnt) {
        Reset();
        if (FAILED(dw->QueryInterface(IID_PPV_ARGS(&factory_)))) return false;
        if (FAILED(factory_->CreateInMemoryFontFileLoader(&loader_)) || FAILED(factory_->RegisterFontFileLoader(loader_.Get()))) return false;
        bytes_ = std::move(sfnt);
        ComPtr<IDWriteFontFile>& file = file_;
        ComPtr<IDWriteFontSetBuilder1> b;
        ComPtr<IDWriteFontSet> set;
        if (FAILED(loader_->CreateInMemoryFontFileReference(factory_.Get(), bytes_.data(), UINT32(bytes_.size()), nullptr, &file)) ||
            FAILED(factory_->CreateFontSetBuilder(&b)) || FAILED(b->AddFontFile(file.Get())) || FAILED(b->CreateFontSet(&set)) ||
            FAILED(factory_->CreateFontCollectionFromFontSet(set.Get(), &collection_)))
            return false;
        ComPtr<IDWriteFontFamily> fam;
        ComPtr<IDWriteLocalizedStrings> names;
        if (collection_->GetFontFamilyCount() == 0 || FAILED(collection_->GetFontFamily(0, &fam)) || FAILED(fam->GetFamilyNames(&names))) return false;
        UINT32 len = 0;
        if (FAILED(names->GetStringLength(0, &len)) || !len || len > 4096) return false;
        family_.assign(len + 1, L'\0');
        if (FAILED(names->GetString(0, family_.data(), len + 1))) return false;
        family_.resize(len);
        return true;
    }
    // The same private font at other axis values, as a collection of its own: nothing is installed.
    bool At(const std::vector<FontAxis>& axes, const std::vector<float>& at, ComPtr<IDWriteFontCollection1>& out, std::wstring& family) const {
        ComPtr<IDWriteFactory6> f;
        ComPtr<IDWriteFontFaceReference1> face;
        ComPtr<IDWriteFontSetBuilder1> b;
        ComPtr<IDWriteFontSet> set;
        ComPtr<IDWriteFontFamily> fam;
        ComPtr<IDWriteLocalizedStrings> names;
        std::vector<DWRITE_FONT_AXIS_VALUE> v;
        for (size_t i = 0; i < axes.size() && i < at.size(); ++i)
            v.push_back({DWRITE_FONT_AXIS_TAG(_byteswap_ulong(axes[i].tag)), at[i]});
        UINT32 len = 0;
        if (!file_ || !factory_ || FAILED(factory_.As(&f)) ||
            FAILED(f->CreateFontFaceReference(file_.Get(), 0, DWRITE_FONT_SIMULATIONS_NONE, v.data(), UINT32(v.size()), &face)) ||
            FAILED(factory_->CreateFontSetBuilder(&b)) || FAILED(b->AddFontFaceReference(face.Get())) || FAILED(b->CreateFontSet(&set)) ||
            FAILED(factory_->CreateFontCollectionFromFontSet(set.Get(), &out)) || !out->GetFontFamilyCount() ||
            FAILED(out->GetFontFamily(0, &fam)) || FAILED(fam->GetFamilyNames(&names)) || FAILED(names->GetStringLength(0, &len)) || !len || len > 4096)
            return false;
        family.assign(len + 1, L'\0');
        if (FAILED(names->GetString(0, family.data(), len + 1))) return false;
        family.resize(len);
        return true;
    }
    void Analyze(const std::wstring& text, Coverage& result) const {
        if (!collection_ || family_.empty() || text.empty()) return;
        ComPtr<IDWriteFontFamily> family;
        ComPtr<IDWriteFont> font;
        ComPtr<IDWriteFontFace> face;
        if (FAILED(collection_->GetFontFamily(0, &family)) ||
            FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                DWRITE_FONT_STYLE_NORMAL, &font)) ||
            FAILED(font->CreateFontFace(&face))) return;
        std::vector<UINT32> scalars;
        for (size_t i = 0; i < text.size(); ++i) {
            UINT32 c = text[i];
            if (IS_HIGH_SURROGATE(c) && i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1]))
                c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00);
            // Join controls, direction controls and variation selectors affect
            // shaping. They don't need standalone glyphs in the cmap.
            if ((c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) ||
                (c >= 0x2066 && c <= 0x2069) || (c >= 0xfe00 && c <= 0xfe0f) ||
                (c >= 0xe0100 && c <= 0xe01ef)) continue;
            scalars.push_back(c);
        }
        std::vector<UINT16> glyphs(scalars.size());
        if (!scalars.empty() && FAILED(face->GetGlyphIndices(scalars.data(), UINT32(scalars.size()), glyphs.data()))) return;
        result.total = unsigned(scalars.size());
        std::vector<UINT32> seen;
        for (size_t i = 0; i < scalars.size(); ++i) {
            if (glyphs[i]) continue;
            ++result.missing;
            if (seen.size() == 6 || std::find(seen.begin(), seen.end(), scalars[i]) != seen.end()) continue;
            seen.push_back(scalars[i]);
            if (!result.examples.empty()) result.examples += L"  ";
            result.examples += Format(L"U+%04X", scalars[i]);
        }
        ComPtr<IDWriteTextFormat> format;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(factory_->CreateTextFormat(family_.c_str(), collection_.Get(), DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 40.f, L"en-us", &format)) ||
            FAILED(factory_->CreateTextLayout(text.data(), UINT32(text.size()), format.Get(), 640, 30000, &layout))) return;
        RunCheck check(collection_.Get(), result);
        result.available = SUCCEEDED(layout->Draw(nullptr, &check, 0, 0));
    }
    IDWriteFontCollection* Collection() const { return collection_.Get(); }
    const std::wstring& Family() const { return family_; }
private:
    ComPtr<IDWriteFactory5> factory_;
    ComPtr<IDWriteInMemoryFontFileLoader> loader_;
    ComPtr<IDWriteFontFile> file_;
    ComPtr<IDWriteFontCollection1> collection_;
    std::string bytes_;
    std::wstring family_;
};

class FontEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Font; }
    bool IsWoff() const { return Ext() == L"woff"; }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        auto font = std::make_shared<Font>();
        std::wstring path = Path();
        bool woff = IsWoff();
        ComPtr<IDWriteFactory> dw = DWrite();
        auto coverage = std::make_shared<Coverage>();
        RunJob(L"Opening", [font, path, woff, dw, coverage, sample = sample_, text = phrase_](Job& job, std::wstring& e) {
                std::string d;
                HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE) { e = L"can't open the file"; return false; }
                LARGE_INTEGER sz{};
                GetFileSizeEx(h, &sz);
                if (sz.QuadPart > (64ll << 20)) { CloseHandle(h); e = L"font file larger than 64 MB"; return false; }
                d.resize(size_t(sz.QuadPart));
                DWORD got = 0;
                bool ok = ReadFile(h, d.data(), DWORD(d.size()), &got, nullptr) && got == d.size();
                CloseHandle(h);
                if (!ok) { e = L"can't read the file"; return false; }
                if (!(woff ? ParseWoff(d, *font, e) : ParseSfnt(d, *font, e)) || job.Cancelled()) return false;
                // Register a private, memory-only face once. Editing display
                // names never changes its glyphs or its coverage.
                if (sample->Load(dw.Get(), woff ? BuildSfnt(*font) : std::move(d))) sample->Analyze(text, *coverage);
                else sample->Reset();
                return !job.Cancelled();
            },
            [this, font, coverage](bool ok, bool, const std::wstring& e) {
                if (!ok) { OpenFailed(e); failed_ = true; }
                else {
                    font_ = std::move(*font);
                    auto it = font_.tables.find(Tag("name"));
                    if (it != font_.tables.end()) names_ = ParseName(it->second);
                    for (int i = 0; i < kNum; ++i) {
                        vals_[i] = orig_[i] = GetName(names_, kFields[i].id);
                        fields_[i].maxLen = std::max<size_t>(4000, vals_[i].size());
                        fields_[i].Set(vals_[i]);
                    }
                    coverage_ = std::move(*coverage);
                    if (auto v = font_.tables.find(Tag("fvar")); v != font_.tables.end()) vary_ = ReadVariations(v->second, names_);
                    at_ = vary_.Start();
                }
                loaded_ = true;
                RebuildPanel();
                ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
        return true;
    }

    std::map<uint16_t, std::wstring> Changes() const {
        std::map<uint16_t, std::wstring> m;
        for (int i = 0; i < kNum; ++i) if (vals_[i] != orig_[i]) m[kFields[i].id] = vals_[i];
        return m;
    }
    Font Edited() const {
        Font f = font_;
        auto ch = Changes();
        if (!ch.empty()) f.tables[Tag("name")] = BuildName(f.tables[Tag("name")], names_, ch);
        return f;
    }
    void UpdateCoverage() {
        auto result = std::make_shared<Coverage>();
        checking_ = true;
        RunJob(L"Checking sample", [text = phrase_, sample = sample_, result](Job& job, std::wstring&) {
            if (!job.Cancelled()) sample->Analyze(text, *result);
            return !job.Cancelled();
        }, [this, rev = revision_, result](bool ok, bool cancelled, const std::wstring&) {
            checking_ = false;
            if (cancelled) return;
            if (rev != revision_) { UpdateCoverage(); return; }
            coverage_ = ok ? std::move(*result) : Coverage{};
            RebuildPanel(); Invalidate();
        }, JobFlags::Quiet);
    }
    void SetSample(const std::wstring& s) {
        if (s.size() > 512 || s.empty() || s.find_first_of(L"\r\n") != s.npos) {
            Note(L"Type one sample line of up to 512 characters.", true);
            RebuildPanel();
            return;
        }
        if (phrase_ == s) return;
        phrase_ = s;
        sampleScroll_ = 0;
        ++revision_;
        layouts_.clear();
        if (!checking_) UpdateCoverage();
        RebuildPanel(); Invalidate();
    }

    void SetVal(int i, const std::wstring& v) {
        std::wstring old = vals_[i];
        if (old == v) return;
        vals_[i] = v;
        PushUndo(kFields[i].label, [this, i, old] { vals_[i] = old; fields_[i].Set(old); Invalidate(); },
                 [this, i, v] { vals_[i] = v; fields_[i].Set(v); Invalidate(); }, L"f" + std::to_wstring(i));
        Invalidate();
    }

    static constexpr size_t kMaxSliders = 12;
    void VariationPanel(Panel& p) {
        if (vary_.axes.empty() || !sample_->Collection()) return;
        p.Section(L"Variable font");
        if (!vary_.styles.empty()) {
            std::vector<std::wstring> names;
            int chosen = -1;
            for (size_t i = 0; i < vary_.styles.size(); ++i) {
                names.push_back(vary_.styles[i].name);
                if (chosen < 0 && vary_.styles[i].at == at_) chosen = int(i);
            }
            if (chosen < 0) { names.push_back(L"Custom"); chosen = int(names.size()) - 1; }
            p.Dropdown(L"Style", names, chosen, [this](int i) { if (size_t(i) < vary_.styles.size()) SetAxes(vary_.styles[i].at); });
        }
        size_t shown = 0, hidden = 0;
        for (size_t i = 0; i < vary_.axes.size(); ++i) {
            const FontAxis& a = vary_.axes[i];
            if (a.hidden || a.low == a.high || shown == kMaxSliders) { ++hidden; continue; }
            ++shown;
            const bool fine = a.high - a.low <= 10;
            p.Slider(a.name, a.low, a.high, at_[i], [fine](float v) { return Format(fine ? L"%.2f" : L"%.0f", v); },
                     [this, i](float v, bool done) { auto next = at_; next[i] = v; SetAxes(next, done); }, fine ? .01f : 1.f, a.start);
        }
        p.Toggle(L"Compare with the default", compare_, [this](bool on) { compare_ = on; layouts_.clear(); Invalidate(); });
        p.Buttons({{ui::Icon::Undo, L"Reset axes", [this] { SetAxes(vary_.Start()); }, false, at_ != vary_.Start()}});
        if (!varied_ && at_ != vary_.Start()) p.Label(L"Windows couldn't draw this setting. The sample shows the default.", false);
        if (hidden) p.Label(Format(L"%zu more ax%s the font hides or fixes.", hidden, hidden == 1 ? L"is" : L"es"));
        p.Label(L"For the sample only. A saved font keeps all its axes and its default.");
    }
    void SetAxes(const std::vector<float>& at, bool rebuild = true) {
        if (at.size() == vary_.axes.size() && at != at_) {
            at_ = at;
            varied_.Reset();
            if (at_ != vary_.Start() && !sample_->At(vary_.axes, at_, varied_, variedFamily_)) varied_.Reset();
            layouts_.clear();
            Invalidate();
        }
        if (rebuild) RebuildPanel();
    }

    bool moreNames_ = false;
    int VisibleNames() const { return moreNames_ ? kNum : 3; }
    std::wstring PanelTitle() override { return L"Font"; }
    void BuildPanel(Panel& p) override {
        if (!loaded_ || failed_) return;
        p.Section(L"Preview only");
        p.TextBox(L"Sample text", phrase_, [this](const std::wstring& s) { SetSample(s); });
        p.Buttons({{0, L"Reset", [this] { SetSample(kDefault); }},
                   {0, L"Languages", [this] { SetSample(L"Hello · नमस्ते · العربية · 日本語 · e\u0301"); }},
                   {0, L"Symbols", [this] { SetSample(L"€ ₹ ¥ © ™ → ♥ ★ ✓ 🌍 🎬"); }}});
        p.Slider(L"Size", 12, 120, sampleSize_, [](float v) { return Format(L"%.0f px", v); },
                 [this](float v, bool) { sampleSize_ = v; sampleScroll_ = 0; layouts_.clear(); Invalidate(); }, 1, 40);
        p.Section(L"Font names");
        p.Buttons({{0, moreNames_ ? L"Show fewer name fields" : L"Show all font name fields", [this] {
            moreNames_ = !moreNames_;
            if (focus_ >= VisibleNames()) Focus(-1);
            drag_ = -1;
            RebuildPanel(); Invalidate();
        }}});
        VariationPanel(p);
        p.Section(L"Character coverage");
        if (checking_) p.Label(L"Checking characters…");
        else {
            p.Label(coverage_.Summary(), coverage_.available && !coverage_.missing);
            if (!coverage_.examples.empty()) p.Label(coverage_.examples);
            if (coverage_.available) {
                p.Label(coverage_.fallback ? L"Windows used a fallback font." : L"No fallback font used.", !coverage_.fallback);
                if (coverage_.tofu) p.Label(L"Some characters still have no glyph.", false);
            }
        }
        p.Label(L"Counts use the font’s character map before shaping.");
        p.Section(L"File details");
        p.Label(Format(L"%s outlines · %zu tables · %s", font_.flavor == Tag("OTTO") ? L"CFF (OpenType)" : L"TrueType", font_.tables.size(),
                       IsWoff() ? L"WOFF" : L"uncompressed"));
        p.Label(L"Edit Windows English font names. Other languages and glyph outlines are preserved. "
                L"Installation is a separate action.");
        p.Label(font_.flavor == Tag("OTTO") ? L"Export as OTF or WOFF." : L"Export as TTF or WOFF.");
    }

    D2D1_RECT_F FieldRect(int i) const {
        float w = (viewW_ - kPad * 4) / 3;
        float x = kPad + (i % 3) * (w + kPad), y = 34.f + (i / 3) * kRowGap;
        return D2D1::RectF(x, y, x + w, y + kFieldH);
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        if (viewW_ != rc.right) layouts_.clear();
        viewW_ = rc.right;
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        if (failed_) { p.Text(L"This font can't be edited", D2D1::RectF(0, 60, viewW_, 90), 14.f, th.textDim, 1); return; }
        for (int i = 0; i < VisibleNames(); ++i) {
            D2D1_RECT_F r = FieldRect(i);
            p.Text(kFields[i].label, D2D1::RectF(r.left, r.top - 21, r.right, r.top - 2), 12.f, th.textDim);
            if (!fields_[i].focused) fields_[i].caret = fields_[i].anchor = 0;
            fields_[i].Draw(p, dc, DWrite(), r, L"");
        }
        float y = FieldRect(VisibleNames() - 1).bottom + 28.f;
        p.FillRound(D2D1::RectF(kPad, y - 12, viewW_ - kPad, y - 11), 0, th.border);
        if (!sample_->Collection()) { p.Text(L"(no preview)", D2D1::RectF(kPad, y, viewW_, y + 30), ui::Tok::Body, th.textDim); return; }
        if (layouts_.empty()) BuildLayouts(rc.right - kPad * 2);
        ComPtr<ID2D1SolidColorBrush> br;
        if (FAILED(dc->CreateSolidColorBrush(th.text, &br)) || rc.bottom <= y) return;
        float height = 0;
        for (auto& l : layouts_) {
            DWRITE_TEXT_METRICS m{};
            l->GetMetrics(&m);
            height += m.height + 14.f;
        }
        const float top = y, view = rc.bottom - top;
        maxScroll_ = std::max(0.f, height - view);
        sampleScroll_ = std::clamp(sampleScroll_, 0.f, maxScroll_);
        dc->PushAxisAlignedClip(D2D1::RectF(0, top, rc.right, rc.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        y -= sampleScroll_;
        for (auto& l : layouts_) {
            DWRITE_TEXT_METRICS m{};
            l->GetMetrics(&m);
            if (y > rc.bottom) break;
            dc->DrawTextLayout(D2D1::Point2F(kPad, y), l.Get(), br.Get());
            y += m.height + 14.f;
        }
        dc->PopAxisAlignedClip();
        if (maxScroll_ > 0 && view > 24.f) {
            float h = std::max(20.f, view * view / height), t = top + (view - h) * sampleScroll_ / maxScroll_;
            p.ScrollThumb({rc.right - 12, t + 2, rc.right, t + h - 2}, false);
        }
    }
    void BuildLayouts(float width) {
        const bool pair = compare_ && varied_;
        const wchar_t* lines[] = {phrase_.c_str(), phrase_.c_str(), L"ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz",
                                         L"0123456789 !?&@#%(){}[] àéîõü ß ÆØÅ"};
        float sizes[] = {sampleSize_, sampleSize_, sampleSize_ * 0.6f, sampleSize_ * 0.45f};
        for (int i = 0; i < 4; ++i) {
            if (i == 1 && !pair) continue;
            const bool set = varied_ && i != 1;   // the second line shows the default
            ComPtr<IDWriteTextFormat> f;
            if (FAILED(DWrite()->CreateTextFormat(set ? variedFamily_.c_str() : sample_->Family().c_str(), set ? varied_.Get() : sample_->Collection(),
                                                  DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, std::max(6.f, sizes[i]), L"en-us", &f)))
                continue;
            ComPtr<IDWriteTextLayout> l;
            if (SUCCEEDED(DWrite()->CreateTextLayout(lines[i], UINT32(wcslen(lines[i])), f.Get(), std::max(50.f, width), 100000.f, &l))) layouts_.push_back(l);
        }
    }

    int FieldAt(D2D1_POINT_2F pt) const { for (int i = 0; i < VisibleNames(); ++i) if (ui::InRect(FieldRect(i), pt)) return i; return -1; }
    void Focus(int i) { for (int k = 0; k < kNum; ++k) fields_[k].focused = k == i; focus_ = i; Invalidate(); }
    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_ || failed_) return false;
        if (msg == WM_MOUSEWHEEL && maxScroll_ > 0) {
            sampleScroll_ = std::clamp(sampleScroll_ - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 64.f, 0.f, maxScroll_);
            Invalidate(); return true;
        }
        if (msg == WM_LBUTTONDOWN) { int f = FieldAt(pt); Focus(f); if (f >= 0) { fields_[f].MouseAt(pt, true, (wp & MK_SHIFT) != 0); drag_ = f; } return true; }
        if (msg == WM_MOUSEMOVE && drag_ >= 0 && (wp & MK_LBUTTON)) { fields_[drag_].MouseAt(pt, false, true); Invalidate(); return true; }
        if (msg == WM_LBUTTONUP) { drag_ = -1; return true; }
        return false;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override { static HCURSOR beam = LoadCursorW(nullptr, IDC_IBEAM); return FieldAt(pt) >= 0 ? beam : nullptr; }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (focus_ < 0) { if (vk == VK_TAB) { Focus(0); return true; } return false; }
        if (vk == VK_TAB) { Focus((focus_ + (shift ? VisibleNames() - 1 : 1)) % VisibleNames()); fields_[focus_].SelectAll(); return true; }
        if (vk == VK_ESCAPE) { Focus(-1); return true; }
        if (ctrl && (vk == 'Z' || vk == 'Y' || vk == 'S')) return false;
        bool changed = false;
        bool used = fields_[focus_].Key(vk, ctrl, shift, Hwnd(), &changed);
        if (changed) SetVal(focus_, fields_[focus_].text);
        if (used) Invalidate();
        return used;
    }
    bool OnChar(wchar_t ch) override {
        if (focus_ < 0) return false;
        bool changed = false;
        bool used = fields_[focus_].Char(ch, &changed);
        if (changed) SetVal(focus_, fields_[focus_].text);
        if (used) Invalidate();
        return used;
    }
    void OnThemeChanged() override { layouts_.clear(); }
    std::wstring StatusText() override {
        if (failed_ || !loaded_) return {};
        std::wstring status = sample_->Family() + L"  ·  " + vals_[1];
        for (int i = VisibleNames(); i < kNum; ++i) if (vals_[i] != orig_[i])
            return status + L"  ·  Additional name fields edited";
        return status;
    }

    std::vector<SaveFormat> SaveFormats() override {
        bool cff = font_.flavor == Tag("OTTO");
        return {{cff ? L"OpenType font" : L"TrueType font", cff ? L"otf" : L"ttf"}, {L"WOFF web font", L"woff"}};
    }
    int FormatForExt(const std::wstring& ext) override { return failed_ ? -1 : ext == L"woff" ? 1 : ext == (font_.flavor == Tag("OTTO") ? L"otf" : L"ttf") ? 0 : -1; }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!loaded_ || failed_) { err = L"nothing to save"; return {}; }
        auto f = std::make_shared<Font>(Edited());
        if (FormatForExt(ExtOf(r.path)) != r.format) { err = L"Choose the extension shown for the selected font format."; return {}; }
        if (!Changes().empty() && f->tables[Tag("name")].empty()) { err = L"Cannot preserve the font name records."; return {}; }
        // Programs list a font by its family name (the first field).
        if (vals_[0].empty() && !orig_[0].empty() &&
            Ask(L"Save without a family name?", L"Programs list a font by its family name. Without one the font may not install or may not be listed.",
                {L"&Save anyway"}, L"", nullptr, 0, FileName()) != 0) { err = L"Not saved. Enter a family name first."; return {}; }
        bool woff = r.format == 1;
        return [f, woff](const std::wstring& tmp, Job&, std::wstring& e) {
            std::string bytes = woff ? BuildWoff(*f) : BuildSfnt(*f);
            return doc::WriteFileBytes(tmp, bytes, e);
        };
    }
    void OnSaved(const SaveRequest&) override {
        font_ = Edited();
        auto it = font_.tables.find(Tag("name"));
        if (it != font_.tables.end()) names_ = ParseName(it->second);
        for (int i = 0; i < kNum; ++i) orig_[i] = vals_[i];
    }
    void OnClose() override { layouts_.clear(); varied_.Reset(); sample_.reset(); font_ = Font{}; History().Clear(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
        size_t eq = cmd.find(L'=');
        if (eq != std::wstring::npos) {
            std::wstring k = cmd.substr(0, eq), v = cmd.substr(eq + 1);
            for (int i = 0; i < kNum; ++i) if (_wcsicmp(k.c_str(), kFields[i].label) == 0) { fields_[i].Set(v); SetVal(i, v); return Info(); }
        }
        if (cmd == L"coverage") return Format(L"coverage ready=%d total=%u missing=%u fallback=%d unresolved=%d %s",
            int(coverage_.available && !checking_), coverage_.total, coverage_.missing,
            int(coverage_.fallback), int(coverage_.tofu), coverage_.examples.c_str());
        if (cmd == L"info") return Info();
        if (cmd == L"axes") {   // what is offered, what is set, and how wide the sample line is at 100 px
            std::wstring s;
            for (size_t i = 0; i < vary_.axes.size(); ++i)
                s += Format(L"%s%s %g..%g=%g; ", vary_.axes[i].name.c_str(), vary_.axes[i].hidden ? L" (hidden)" : L"", vary_.axes[i].low, vary_.axes[i].high, at_[i]);
            ComPtr<IDWriteTextFormat> f;
            ComPtr<IDWriteTextLayout> l;
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(DWrite()->CreateTextFormat(varied_ ? variedFamily_.c_str() : sample_->Family().c_str(), varied_ ? varied_.Get() : sample_->Collection(),
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 100.f, L"en-us", &f)) &&
                SUCCEEDED(DWrite()->CreateTextLayout(phrase_.c_str(), UINT32(phrase_.size()), f.Get(), 1e6f, 1e4f, &l))) l->GetMetrics(&m);
            return s + Format(L"styles %zu width %.2f lines %zu", vary_.styles.size(), m.width, layouts_.size());
        }
        return L"unknown command " + cmd;
    }
    std::wstring Info() {
        return Format(L"family \"%s\" style \"%s\" full \"%s\" ps \"%s\" version \"%s\" sample \"%s\" tables %zu", vals_[0].c_str(), vals_[1].c_str(),
                      vals_[2].c_str(), vals_[3].c_str(), vals_[6].c_str(), sample_->Family().c_str(), font_.tables.size());
    }

private:
    Font font_;
    std::vector<NameRec> names_;
    std::wstring vals_[kNum], orig_[kNum];
    TextField fields_[kNum];
    static constexpr auto kDefault = L"The quick brown fox jumps over the lazy dog";
    std::wstring phrase_ = kDefault;
    std::shared_ptr<SampleFont> sample_ = std::make_shared<SampleFont>();
    Coverage coverage_;
    Variations vary_;
    std::vector<float> at_;                    // the sample's axis values
    ComPtr<IDWriteFontCollection1> varied_;    // the font at at_, null at its default
    std::wstring variedFamily_;
    bool compare_ = false, checking_ = false;
    uint64_t revision_ = 0;
    std::vector<ComPtr<IDWriteTextLayout>> layouts_;
    float sampleSize_ = 40.f, viewW_ = 900, sampleScroll_ = 0, maxScroll_ = 0;
    int focus_ = -1, drag_ = -1;
    bool loaded_ = false, failed_ = false;
};

bool MatchFont(const FileInfo& f) { return !f.isDir && (f.ext == L"ttf" || f.ext == L"otf" || f.ext == L"woff"); }

} // namespace

void RegisterFontEditor() {
    RegisterEditor({L"edit.font", L"Fonts", L"ttf otf woff",
                    L"Fonts: edit the names apps show (family, style, full name, PostScript name, typographic family / style, "
                    L"version, manufacturer, designer, copyright, license, description) with a live sample; convert between "
                    L"TTF / OTF and WOFF. Glyphs are never changed. WOFF2 and collections (.ttc) are view-only.",
                    MatchFont, [](const EditorContext& c) { return Launch(std::make_unique<FontEditor>(), c); }});
}

} // namespace glimpse::edit
