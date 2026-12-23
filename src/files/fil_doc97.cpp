// Pluto "files" module - old Word documents (doc, dot): Word 97 to 2003 with their styles, lists, tables, notes and pictures, and the text,
// paragraphs and tables of Word 6 and 95. Written from Microsoft's published description of the format. Nothing is updated or fetched and
// macros aren't looked at; a damaged part only loses its own look.
#include "fil_ole.h"
#include <iterator>
#include <set>

namespace glimpse::fil::page {
namespace {

using ole::View;
constexpr size_t kChars = 4000000, kBlocks = 120000;
float Twips(int v) { return float(std::clamp(v, -31680, 31680)) / 15; }

// What the document says about characters, paragraphs and tables is a list of small instructions. Word 6 numbered them in one byte.
enum Op : uint16_t {
    kPStyle = 0x4600, kPAlign80 = 0x2403, kPAlign = 0x2461, kPLevel = 0x260A, kPList = 0x460B, kPLeft80 = 0x840F, kPLeft = 0x845E, kPFirst80 = 0x8411, kPFirst = 0x8460, kPRight80 = 0x840E, kPRight = 0x845D,
    kPBefore = 0xA413, kPAfter = 0xA414, kPLine = 0x6412, kPInTable = 0x2416, kPRowEnd = 0x2417, kPDepth = 0x6649, kPInnerCell = 0x244B, kPInnerRow = 0x244C, kPOutline = 0x2640, kPRtl = 0x2441,
    kPHuge = 0x6646, kPHugeOld = 0x6645, kPShade = 0xC64D, kPShade80 = 0x442D, kPContextual = 0x246D,
    kCBold = 0x0835, kCItalic = 0x0836, kCStrike = 0x0837, kCSmallCaps = 0x083A, kCCaps = 0x083B, kCHidden = 0x083C, kCUnder = 0x2A3E, kCSize = 0x4A43, kCColor16 = 0x2A42, kCColor = 0x6870, kCScript = 0x2A48,
    kCFont = 0x4A4F, kCFontOther = 0x4A51, kCSymbol = 0x6A09, kCDeleted = 0x0800, kCHighlight = 0x2A0C, kCStyle = 0x4A30, kCPicture = 0x6A03, kCShade = 0xCA71, kCShade80 = 0x4866, kCObject = 0x0856, kCOle = 0x080A, kCPlain = 0x2A33,
    kTAlign = 0x5400, kTDef = 0xD608, kTShade = 0xD612, kTHeight = 0x9407,
    kSWidth = 0xB01F, kSLeft = 0xB021, kSRight = 0xB022,
};
uint16_t FromOld(uint8_t c) {
    switch (c) {
    case 2: return kPStyle; case 5: return kPAlign80; case 13: return kPLevel; case 16: return kPRight80; case 17: return kPLeft80; case 19: return kPFirst80; case 20: return kPLine; case 21: return kPBefore; case 22: return kPAfter;
    case 24: return kPInTable; case 25: return kPRowEnd; case 65: return kCDeleted; case 68: return kCPicture; case 74: return kCSymbol; case 80: return kCStyle; case 85: return kCBold; case 86: return kCItalic; case 87: return kCStrike;
    case 90: return kCSmallCaps; case 91: return kCCaps; case 92: return kCHidden; case 93: return kCFont; case 94: return kCUnder; case 98: return kCColor16; case 99: return kCSize; case 104: return kCScript; case 118: return kCObject;
    case 75: return kCOle; case 182: return kTAlign; case 189: return kTHeight; case 190: return kTDef;
    }
    return 0;
}
size_t OldSize(const View& g, size_t at) {   // of an instruction of Word 6, with its number; 0 = lost
    const uint8_t c = g.U8(at);
    const auto in = [&](std::initializer_list<int> l) { return std::find(l.begin(), l.end(), int(c)) != l.end(); };
    if (in({3, 12, 15, 68, 74, 81, 82, 103, 105, 108, 116, 119, 133, 134, 188, 191})) return 2 + size_t(g.U8(at + 1));
    if (c == 23) return 2 + size_t(g.U8(at + 1));
    if (c == 190) return 2 + size_t(g.U16(at + 1));
    if (c == 83 || c == 0) return 1;
    if (in({2, 16, 17, 18, 19, 21, 22, 26, 27, 28, 30, 31, 32, 33, 34, 35, 36, 38, 39, 40, 41, 42, 43, 45, 46, 47, 48, 49, 69, 72, 80, 93, 96, 97, 99, 101, 106, 107, 109, 110, 121, 122, 123, 124, 140, 141, 144, 145, 148, 149, 154, 155, 156, 157, 160, 161, 164, 165, 166, 167,
            168, 169, 170, 171, 182, 183, 184, 189, 195, 197, 198})) return 3;
    if (in({73, 95, 136, 137})) return 4;
    if (in({20, 70, 192, 194, 196, 200})) return 5;
    if (in({193, 199})) return 6;
    if (c == 120 || c == 187) return 13;
    return 2;
}
template <class F> void Each(const View& g, bool old, F&& f) {   // f(op, operand)
    for (size_t at = 0; at + (old ? 1 : 2) <= g.n;) {
        if (old) {
            const size_t size = OldSize(g, at), head = g.U8(at) == 190 ? 3 : g.U8(at) == 68 || g.U8(at) == 74 ? 2 : 1;
            if (!size || size > g.n - at) return;
            if (const uint16_t op = FromOld(g.U8(at))) f(op, g.Part(at + head, size - std::min(size, head)));
            at += size;
            continue;
        }
        const uint16_t op = g.U16(at);
        at += 2;
        size_t size = 0, head = 0;
        switch (op >> 13) {
        case 0: case 1: size = 1; break;
        case 2: case 4: case 5: size = 2; break;
        case 3: size = 4; break;
        case 7: size = 3; break;
        default:
            if (op == kTDef) { size = size_t(std::max(1, int(g.U16(at)))) - 1; head = 2; }
            else if (op == 0xC615 && g.U8(at) == 255) { const size_t del = g.U8(at + 1), add = g.U8(at + 2 + del * 4); size = 2 + del * 4 + add * 3; head = 1; }
            else { size = g.U8(at); head = 1; }
        }
        if (head + size > g.n - std::min(at, g.n)) return;
        f(op, g.Part(at + head, size));
        at += head + size;
    }
}
const uint32_t kSixteen[17] = {kNone, 0x000000, 0x0000FF, 0x00FFFF, 0x00FF00, 0xFF00FF, 0xFF0000, 0xFFFF00, 0xFFFFFF, 0x000080, 0x008080, 0x008000, 0x800080, 0x800000, 0x808000, 0x808080, 0xC0C0C0};
uint32_t Color(uint32_t v) { return v >> 24 ? kNone : (v & 255) << 16 | (v & 0xFF00) | (v >> 16 & 255); }   // as Windows keeps them; "automatic" otherwise
uint32_t Shade(const View& v) {   // 10 bytes: front, back, pattern
    if (v.n < 10) return kNone;
    const uint32_t front = Color(v.U32(0)), back = Color(v.U32(4)), kind = v.U16(8);
    return kind == 1 ? (front == kNone ? 0 : front) : back;
}
uint32_t Shade80(uint16_t v) { return v == 0xFFFF ? kNone : (v >> 10) == 1 ? ((v & 31) ? kSixteen[std::min(v & 31, 16)] : 0) : kSixteen[std::min(v >> 5 & 31, 16)]; }

struct Format {
    Block b;
    int list = 0, level = 0, outline = 9, depth = 0;
    bool inTable = false, rowEnd = false, innerCell = false, innerRow = false, contextual = false;
};
struct Char { Look look; int font = -1; bool deleted = false, object = false; uint32_t picture = 0; bool hasPicture = false; wchar_t symbol = 0; int symbolFont = -1; };
struct Style { int kind = 0, base = 0xFFF, id = 0xFFF; View para, chars; };
struct Solved { Format f; Char c; bool busy = false; };
struct Font { std::wstring name; uint8_t set = 0; };
struct Piece { uint32_t cp = 0, end = 0, fc = 0; bool wide = false; uint16_t prm = 0; };
struct Span { uint32_t from = 0, to = 0; View g; int style = 0; };
struct Level { int start = 1, kind = 0; std::wstring text; View para, chars; };
struct List { std::vector<Level> levels; };
struct Use { int list = -1; std::map<int, int> starts; };   // of a list, by a number the paragraphs know
struct Para { Format f; bool cell = false, row = false; std::string table; std::vector<uint32_t> after; };   // after: text boxes that belong here

class Doc97 {
public:
    Doc97(Page& out, const Stop& stop) : out_(out), stop_(stop) {}
    bool onlyMargins = false;

    bool Read(const std::wstring& path, std::wstring& err) {
        const auto root = ole::Open(path);
        if (!root || !ole::Stream(root.Get(), L"WordDocument", main_)) { err = L"not a Word document"; return false; }
        doc_ = View(main_);
        const uint16_t kind = doc_.U16(0), version = doc_.U16(2), flags = doc_.U16(10);
        if ((kind != 0xA5EC && kind != 0xA5DC && (kind < 0xA697 || kind > 0xA69A)) || doc_.n < 0x200) { err = L"not a Word document"; return false; }
        if (flags & 0x100) { err = doc::kLocked; return false; }
        old_ = version < 0xC1;
        if (old_ && version < 101) { err = L"a version of Word that is too old"; return false; }
        if (!old_) { ole::Stream(root.Get(), flags & 0x200 ? L"1Table" : L"0Table", table_); ole::Stream(root.Get(), L"Data", data_); }
        side_ = old_ ? doc_ : View(table_);
        if (stop_()) return false;
        cp_ = CodePage(doc_.U16(6));
        size_t at = old_ ? 0x34 : 0x4C;
        for (auto& n : parts_) { n = uint32_t(std::clamp(doc_.I32(at), 0, 0x7FFFFFF)); at += 4; }
        Pieces();
        Fonts();
        Spans(old_ ? 0xC0 : 0x102, true, paras_);
        Spans(old_ ? 0xB8 : 0xFA, false, chars_);
        Styles();
        if (!old_) { Lists(); Drawings(); Notes(); }
        Width();
        if (stop_()) return false;
        const uint32_t end = parts_[0] ? parts_[0] : all_;
        Range(0, end, out_.blocks);
        for (std::vector<uint32_t> left; !boxes_.empty() && !full_;) { left.clear(); for (auto& [id, x] : boxes_) left.push_back(id); for (uint32_t id : left) TextBox(id, out_.blocks); }   // those whose place isn't known
        const uint32_t feet = end, heads = feet + parts_[1], ends = heads + parts_[2] + parts_[3] + parts_[4];
        if (!out_.chars && out_.pictures.empty() && parts_[2]) {   // a letterhead, a form: what is in the margins is all there is
            std::vector<Block> b;
            Range(heads, heads + parts_[2], b);
            if (out_.chars || !out_.pictures.empty()) { out_.blocks = std::move(b); onlyMargins = true; }
        }
        NoteTexts(feet, foot_, false);
        NoteTexts(ends, tail_, true);
        if (full_ || cut_) out_.cut = L"the end of a very long document";
        out_.info = ole::Info(root.Get());
        return true;
    }

private:
    static UINT CodePage(int lang) {
        WCHAR b[8]{};
        const int n = lang ? GetLocaleInfoW(MAKELCID(lang, SORT_DEFAULT), LOCALE_IDEFAULTANSICODEPAGE, b, 8) : 0;
        const int cp = n > 1 ? _wtoi(b) : 1252;
        return cp > 0 ? UINT(cp) : 1252;
    }
    static UINT OfSet(int set) {   // what a font's character set means for letters kept in one byte
        switch (set) {
        case 77: return 10000; case 128: return 932; case 129: return 949; case 130: return 1361; case 134: return 936; case 136: return 950; case 161: return 1253; case 162: return 1254; case 163: return 1258;
        case 177: return 1255; case 178: return 1256; case 186: return 1257; case 204: return 1251; case 222: return 874; case 238: return 1250;
        }
        return 0;
    }
    View Side(size_t fib) const { const uint32_t at = doc_.U32(fib), n = doc_.U32(fib + 4); return n ? side_.Part(at, n) : View{}; }
    View New(int i) const { return old_ ? View{} : Side(154 + size_t(i) * 8); }

    // ---------------------------------------------------------------- where the letters are
    void Pieces() {
        const View clx = Side(old_ ? 0x160 : 0x1A2);
        View list;
        for (size_t at = 0; at + 3 <= clx.n;) {
            if (clx.U8(at) == 1) { const size_t n = clx.U16(at + 1); prc_.push_back(clx.Part(at + 3, n)); at += 3 + n; }
            else { if (clx.U8(at) == 2) list = clx.Part(at + 5, clx.U32(at + 1)); break; }
        }
        const size_t n = list.n >= 16 ? (list.n - 4) / 12 : 0;
        uint32_t last = 0;
        for (size_t i = 0; i < n && i < 500000; ++i) {
            Piece p;
            p.cp = list.U32(i * 4);
            p.end = list.U32(i * 4 + 4);
            if (p.cp != last || p.end <= p.cp || p.end > 0x7FFFFFF) break;
            const size_t d = (n + 1) * 4 + i * 8;
            p.fc = list.U32(d + 2);
            p.prm = list.U16(d + 6);
            if (old_) p.wide = (doc_.U16(10) & 0x1000) != 0;   // Word 95 in East Asia
            else { p.wide = !(p.fc & 0x40000000); p.fc &= 0x3FFFFFFF; if (!p.wide) p.fc /= 2; }
            const uint32_t each = p.wide ? 2 : 1, most = p.fc < doc_.n ? uint32_t(std::min<size_t>((doc_.n - p.fc) / each, 0x7FFFFFF)) : 0;
            if (most < p.end - p.cp) { p.end = p.cp + most; cut_ = true; }
            if (p.end > p.cp) pieces_.push_back(p);
            last = p.end;
            if (cut_) break;
        }
        if (pieces_.empty()) {   // one piece, as documents were before they were ever saved quickly
            const uint32_t from = doc_.U32(0x18), to = uint32_t(std::min<size_t>(doc_.U32(0x1C), doc_.n));
            const bool wide = (doc_.U16(10) & 0x1000) != 0;
            if (to > from) pieces_.push_back({0, (to - from) / (wide ? 2 : 1), from, wide, 0});
        }
        all_ = pieces_.empty() ? 0 : pieces_.back().end;
    }
    const Piece* PieceAt(uint32_t cp) {
        if (piece_ < pieces_.size() && cp >= pieces_[piece_].cp && cp < pieces_[piece_].end) return &pieces_[piece_];
        const auto i = std::upper_bound(pieces_.begin(), pieces_.end(), cp, [](uint32_t c, const Piece& p) { return c < p.cp; });
        if (i == pieces_.begin() || cp >= (i - 1)->end) return nullptr;
        piece_ = size_t(i - pieces_.begin()) - 1;
        return &pieces_[piece_];
    }
    uint16_t Raw(uint32_t cp, uint32_t& fc) {
        const Piece* p = PieceAt(cp);
        if (!p) { fc = 0; return 13; }
        fc = p->fc + (cp - p->cp) * (p->wide ? 2 : 1);
        return p->wide ? doc_.U16(fc) : doc_.U8(fc);
    }

    // ---------------------------------------------------------------- the instructions, page by page
    void Spans(size_t fib, bool para, std::vector<Span>& out) const {
        const View list = Side(fib);
        const size_t entry = old_ ? 2 : 4, n = list.n > 4 ? (list.n - 4) / (4 + entry) : 0;
        std::set<uint32_t> seen;
        for (size_t i = 0; i < n && out.size() < 2000000; ++i) {
            const uint32_t page = old_ ? list.U16((n + 1) * 4 + i * 2) : list.U32((n + 1) * 4 + i * 4) & 0x3FFFFF;
            const View f = doc_.Part(size_t(page) * 512, 512);
            if (f.n < 512 || !seen.insert(page).second) continue;
            const size_t runs = f.U8(511), box = para ? (old_ ? 7 : 13) : 1;
            if ((runs + 1) * 4 + runs * box > 511) continue;
            for (size_t r = 0; r < runs; ++r) {
                Span s{f.U32(r * 4), f.U32(r * 4 + 4), {}, 0};
                if (s.to <= s.from) continue;
                const size_t at = size_t(f.U8((runs + 1) * 4 + r * box)) * 2;
                if (at) {
                    if (para) {
                        size_t len = f.U8(at), d = at + 1;
                        if (old_) len *= 2;
                        else if (len) len = len * 2 - 1;
                        else { len = size_t(f.U8(at + 1)) * 2; d = at + 2; }
                        const View g = f.Part(d, std::min(len, 511 - std::min<size_t>(511, d)));
                        s.style = g.U16(0);
                        s.g = g.Part(2);
                    } else s.g = f.Part(at + 1, std::min<size_t>(f.U8(at), 510 - at));
                }
                out.push_back(s);
            }
        }
        std::stable_sort(out.begin(), out.end(), [](const Span& a, const Span& b) { return a.from < b.from; });
    }
    static const Span* SpanAt(const std::vector<Span>& all, uint32_t fc) {
        auto i = std::upper_bound(all.begin(), all.end(), fc, [](uint32_t f, const Span& s) { return f < s.from; });
        return i == all.begin() || fc >= (i - 1)->to ? nullptr : &*(i - 1);
    }

    // ---------------------------------------------------------------- fonts and styles
    void Fonts() {
        const View v = Side(old_ ? 0xD0 : 0x112);
        for (size_t at = old_ ? 2 : 4; at < v.n && fonts_.size() < 5000;) {
            const size_t len = size_t(v.U8(at)) + 1;
            const View f = v.Part(at, len);
            Font o;
            o.set = f.U8(4);
            if (old_) o.name = Narrow(std::string(reinterpret_cast<const char*>(f.Part(6).p), f.Part(6).n), 1252);
            else for (size_t i = 40; i + 1 < f.n && f.U16(i); i += 2) o.name += wchar_t(f.U16(i));
            o.name.resize(wcslen(o.name.c_str()));
            fonts_.push_back(std::move(o));
            at += len;
        }
    }
    static std::wstring Narrow(const std::string& s, UINT cp) {
        std::wstring w(s.size(), L'\0');
        w.resize(s.empty() ? 0 : size_t(std::max(0, MultiByteToWideChar(cp, 0, s.data(), int(s.size()), w.data(), int(w.size())))));
        return w;
    }
    void Styles() {
        const View v = Side(old_ ? 0x60 : 0xA2);
        const size_t head = v.U16(0), n = std::min<size_t>(v.U16(2), 4096), base = std::max<size_t>(v.U16(4), 8);
        defFont_ = head >= 14 ? v.U16(2 + 12) : 0;
        styles_.resize(n);
        for (size_t i = 0, at = 2 + head; i < n && at + 2 <= v.n; ++i) {
            const size_t len = v.U16(at);
            const View s = v.Part(at + 2, len);
            at += 2 + len;
            if (s.n < base) continue;
            Style& o = styles_[i];
            o.id = s.U16(0) & 0xFFF;
            o.kind = s.U16(2) & 15;
            o.base = s.U16(2) >> 4;
            size_t p = base + (old_ ? size_t(s.U8(base)) + 2 : size_t(s.U16(base)) * 2 + 4);
            for (int part = 0, parts = s.U16(4) & 15; part < parts && p + 2 <= s.n; ++part) {
                p += p & 1;
                const size_t size = s.U16(p);
                const View g = s.Part(p + 2, size);
                p += 2 + size;
                if (o.kind == 1 && part == 0) o.para = g.Part(2);
                else if ((o.kind == 1 && part == 1) || (o.kind == 2 && part == 0)) o.chars = g;
            }
        }
    }
    const Solved& StyleOf(int i, int deep = 0) {
        static const Solved none;
        if (i < 0 || size_t(i) >= styles_.size()) { if (auto it = solved_.find(-1); it != solved_.end()) return it->second; Solved s; s.c.look.size = 10; s.c.font = defFont_; return solved_[-1] = s; }
        if (auto it = solved_.find(i); it != solved_.end()) return it->second;
        const Style& st = styles_[size_t(i)];
        Solved s;
        if (st.base != 0xFFF && st.base != i && deep < 30) s = StyleOf(st.base, deep + 1);
        else { s.c.look.size = 10; s.c.font = defFont_; }
        const Char under = s.c;
        Apply(st.para, s.f);
        Apply(st.chars, s.c, under);
        if (st.id >= 1 && st.id <= 9) { s.f.outline = st.id - 1; s.f.b.kind = st.id == 1 ? Block::Heading : Block::Sub; }
        else if (st.id == 62) s.f.b.kind = Block::Title;
        return solved_[i] = s;
    }

    void Apply(const View& g, Format& f) {
        Each(g, old_, [&](uint16_t op, const View& v) {
            switch (op) {
            case kPAlign80: case kPAlign: f.b.align = std::min<uint8_t>(v.U8(0), 3); break;
            case kPLevel: f.level = std::min<int>(v.U8(0), 8); break;
            case kPList: f.list = v.U16(0) > 2046 ? 0 : v.U16(0); Indent(f); break;
            case kPLeft80: case kPLeft: f.b.left = Twips(v.I16(0)); break;
            case kPFirst80: case kPFirst: f.b.first = Twips(v.I16(0)); break;
            case kPRight80: case kPRight: f.b.right = Twips(v.I16(0)); break;
            case kPBefore: f.b.before = std::clamp(Twips(v.U16(0)), 0.f, 300.f); break;
            case kPAfter: f.b.after = std::clamp(Twips(v.U16(0)), 0.f, 300.f); break;
            case kPLine: {
                const int n = v.I16(0);
                if (!n) break;
                f.b.line = v.U16(2) ? std::clamp(float(n) / 240, 0.5f, 6.f) : n < 0 ? std::max(-300.f, Twips(n)) : 1;
                break;
            }
            case kPInTable: f.inTable = v.U8(0) != 0; break;
            case kPRowEnd: f.rowEnd = v.U8(0) != 0; break;
            case kPDepth: f.depth = std::clamp(v.I32(0), 0, 30); break;
            case kPInnerCell: f.innerCell = v.U8(0) != 0; break;
            case kPInnerRow: f.innerRow = v.U8(0) != 0; break;
            case kPOutline: f.outline = std::min<int>(v.U8(0), 9); break;
            case kPRtl: f.b.rtl = v.U8(0) != 0; break;
            case kPShade: f.b.fill = Shade(v); break;
            case kPShade80: f.b.fill = Shade80(v.U16(0)); break;
            case kPContextual: f.contextual = v.U8(0) != 0; break;
            case kPHuge: case kPHugeOld: { const View d(data_); const uint32_t at = v.U32(0); if (hugeDepth_ < 2) { ++hugeDepth_; Apply(d.Part(size_t(at) + 2, d.U16(at)), f); --hugeDepth_; } break; }
            }
        });
    }
    // Bold and its like can also mean "as the style says" and "the other way round".
    void Apply(const View& g, Char& c, const Char& style) {
        const auto on = [](const View& v, bool of) { const uint8_t b = v.U8(0); return b == 0x80 ? of : b == 0x81 ? !of : b != 0; };
        Each(g, old_, [&](uint16_t op, const View& v) {
            Look& l = c.look;
            switch (op) {
            case kCStyle: { const int s = v.U16(0); if (size_t(s) < styles_.size() && styles_[size_t(s)].kind == 2) CharStyle(s, c, style, 0); break; }
            case kCPlain: { const Char was = c; c = style; c.hasPicture = was.hasPicture; c.picture = was.picture; c.symbol = was.symbol; c.symbolFont = was.symbolFont; c.deleted = was.deleted; break; }
            case kCBold: l.bold = on(v, style.look.bold); break;
            case kCItalic: l.italic = on(v, style.look.italic); break;
            case kCStrike: l.strike = on(v, style.look.strike); break;
            case kCSmallCaps: case kCCaps: l.caps = on(v, style.look.caps); break;
            case kCHidden: l.hidden = on(v, style.look.hidden); break;
            case kCDeleted: c.deleted = on(v, false); break;
            case kCUnder: l.underline = v.U8(0) != 0; break;
            case kCSize: { const uint32_t n = old_ ? v.U8(0) : v.U16(0); if (n >= 2 && n <= 3276) l.size = float(n) / 2; break; }
            case kCColor16: l.color = kSixteen[std::min<int>(v.U8(0), 16)]; break;
            case kCColor: l.color = Color(v.U32(0)); break;
            case kCHighlight: l.back = kSixteen[std::min<int>(v.U8(0), 16)]; break;
            case kCShade: if (l.back == kNone || Shade(v) != kNone) l.back = Shade(v); break;
            case kCShade80: if (Shade80(v.U16(0)) != kNone) l.back = Shade80(v.U16(0)); break;
            case kCScript: l.script = v.U8(0) == 1 ? int8_t(1) : v.U8(0) == 2 ? int8_t(-1) : int8_t(0); break;
            case kCFont: c.font = v.U16(0); break;
            case kCPicture: c.picture = old_ && v.n < 4 ? v.U16(0) | uint32_t(v.U8(2)) << 16 : v.U32(0); c.hasPicture = true; break;
            case kCObject: case kCOle: c.object = v.U8(0) != 0; break;
            case kCSymbol: c.symbolFont = v.U16(0); c.symbol = old_ ? wchar_t(v.U8(2)) : wchar_t(v.U16(2)); break;
            }
        });
    }
    void CharStyle(int i, Char& c, const Char& style, int deep) {
        const Style& s = styles_[size_t(i)];
        if (deep > 20) return;
        if (s.base != 0xFFF && s.base != i && size_t(s.base) < styles_.size() && styles_[size_t(s.base)].kind == 2) CharStyle(s.base, c, style, deep + 1);
        if (++nested_ < 4) Apply(s.chars, c, style);
        --nested_;
    }

    // ---------------------------------------------------------------- lists
    size_t ReadLevel(const View& v, Level& l) const {
        const size_t chars = v.U8(24), para = v.U8(25);
        l.start = v.I32(0);
        l.kind = v.U8(4);
        l.para = v.Part(28, para);
        l.chars = v.Part(28 + para, chars);
        const size_t at = 28 + para + chars, n = v.U16(at);
        for (size_t i = 0; i < n && i < 200; ++i) l.text += wchar_t(v.U16(at + 2 + i * 2));
        return at + 2 + n * 2;
    }
    void Lists() {
        const uint32_t at = doc_.U32(154 + 73 * 8);
        const View v = side_.Part(at), uses = New(74);
        if (!New(73)) return;
        const size_t n = std::min<size_t>(v.U16(0), 4096);
        size_t next = 2 + n * 28;
        std::map<uint32_t, int> number;
        for (size_t i = 0; i < n && next < v.n; ++i) {
            const View head = v.Part(2 + i * 28, 28);
            List l;
            l.levels.resize(head.U8(26) & 1 ? 1 : 9);
            for (auto& x : l.levels) next += ReadLevel(v.Part(next), x);
            number[head.U32(0)] = int(lists_.size());
            lists_.push_back(std::move(l));
        }
        const size_t m = std::min<size_t>(uses.U32(0), 65535);
        size_t extra = 4 + m * 16;
        for (size_t i = 0; i < m && 4 + i * 16 < uses.n; ++i) {
            const View u = uses.Part(4 + i * 16, 16);
            Use o;
            if (const auto it = number.find(u.U32(0)); it != number.end()) o.list = it->second;
            extra += 4;
            for (int k = 0, c = u.U8(12); k < c && extra < uses.n; ++k) {
                const uint32_t f = uses.U32(extra + 4);
                if (f & 0x10) o.starts[int(f & 15)] = uses.I32(extra);
                extra += 8;
                if (f & 0x20) { Level l; extra += ReadLevel(uses.Part(extra), l); }
            }
            uses_.push_back(std::move(o));
        }
    }
    const Level* LevelOf(int list, int level) const {
        if (list <= 0 || size_t(list) > uses_.size() || uses_[size_t(list) - 1].list < 0) return nullptr;
        const auto& l = lists_[size_t(uses_[size_t(list) - 1].list)].levels;
        return level >= 0 && size_t(level) < l.size() ? &l[size_t(level)] : nullptr;
    }
    void Indent(Format& f) {
        if (indenting_) return;
        indenting_ = true;
        if (const Level* l = LevelOf(f.list, f.level)) Apply(l->para, f);
        indenting_ = false;
    }
    void Bullet(const Format& f, Block& b, const Char& c0) {
        const Level* l = LevelOf(f.list, f.level);
        if (!l) return;
        const Use& u = uses_[size_t(f.list) - 1];
        auto& c = counts_[u.list];
        if (started_.insert({f.list, f.level}).second) if (auto s = u.starts.find(f.level); s != u.starts.end()) c[f.level] = s->second - 1;
        if (!c.count(f.level)) c[f.level] = l->start - 1;
        ++c[f.level];
        for (auto it = c.upper_bound(f.level); it != c.end();) it = c.erase(it);
        Char ch = c0;
        Apply(l->chars, ch, c0);
        ch.look.underline = false;
        ch.look.link = -1;
        ch.look.font = FontName(ch.font);
        std::wstring s;
        if (l->kind == 23) { for (wchar_t x : l->text) s += SymbolChar(x, ch.look.font); ch.look.font.clear(); if (s.empty()) s = L"\x2022"; }
        else if (l->kind != 255) for (wchar_t x : l->text) {   // small numbers stand for the numbers of the levels
            if (x > 8) { s += x; continue; }
            const Level* o = LevelOf(f.list, x);
            const auto v = c.find(x);
            s += CountAs(v != c.end() ? v->second : o ? o->start : 1, Kind(o ? o->kind : 0));
        }
        if (s.find_first_not_of(L" \t") == std::wstring::npos) return;
        b.label = s;
        b.labelLook = ch.look;
    }
    static const char* Kind(int k) { return k == 1 ? "upperRoman" : k == 2 ? "lowerRoman" : k == 3 ? "upperLetter" : k == 4 ? "lowerLetter" : k == 22 ? "decimalZero" : k == 255 ? "none" : "decimal"; }
    std::wstring FontName(int i) const { return i >= 0 && size_t(i) < fonts_.size() ? fonts_[size_t(i)].name : std::wstring(); }

    // ---------------------------------------------------------------- drawings beside the text
    struct Beside { uint32_t cp = 0, shape = 0; float w = 0, h = 0; };
    void Drawings() {
        const View places = New(40), art = New(50), boxes = New(56);
        const size_t n = places.n > 4 ? (places.n - 4) / 30 : 0;
        for (size_t i = 0; i < n && i < 20000; ++i) {
            const View s = places.Part((n + 1) * 4 + i * 26, 26);
            beside_.push_back({places.U32(i * 4), s.U32(0), Twips(s.I32(12) - s.I32(4)), Twips(s.I32(16) - s.I32(8))});
        }
        std::stable_sort(beside_.begin(), beside_.end(), [](auto& a, auto& b) { return a.cp < b.cp; });
        const size_t m = boxes.n > 4 ? (boxes.n - 4) / 26 : 0;
        for (size_t i = 0; i + 1 < m + 1 && i < 20000; ++i) {
            const uint32_t shape = boxes.U32((m + 1) * 4 + i * 22 + 14), from = boxes.U32(i * 4), to = boxes.U32(i * 4 + 4);
            if (shape && to > from && to <= parts_[6]) boxes_[shape] = {from, to};
        }
        ole::Record group, r;
        size_t at = 0;
        if (!art || !ole::Next(art, at, group) || group.type != 0xF000) return;
        if (!beside_.empty()) blips_ = ole::Pictures(group.data, doc_);
        while (at < art.n) { ++at; if (!ole::Next(art, at, r)) break; Shapes(r.data, 0, 0, {}); }   // a byte says whose drawing follows: the text's or the headers'
    }
    struct Drawn { uint32_t shape = 0, picture = 0; float w = 1, h = 1; float crop[4] = {}; };   // size: a share of the whole drawing
    struct Group { float w = 0, h = 0, kw = 1, kh = 1; };
    void Shapes(const View& v, int deep, uint32_t top, Group g) {   // top: the group that the text knows about
        ole::Record r;
        for (size_t at = 0; deep < 30 && ole::Next(v, at, r);) {
            if (r.type == 0xF004) {
                uint32_t id = 0;
                Drawn d;
                ole::Props p;
                ole::Record x;
                bool heads = false;
                float w = 0, h = 0;
                for (size_t k = 0; ole::Next(r.data, k, x);) {
                    if (x.type == 0xF00A) id = x.data.U32(0);
                    else if (x.type == 0xF00B) p.Read(x);
                    else if (x.type == 0xF009 || x.type == 0xF00F) {   // the space inside a group, and a shape's place in the group around it
                        const float a = std::abs(float(x.data.I32(8)) - float(x.data.I32(0))), c = std::abs(float(x.data.I32(12)) - float(x.data.I32(4)));
                        if (x.type == 0xF009) { heads = true; g.w = a; g.h = c; } else { w = a; h = c; }
                    }
                }
                if (!id) continue;
                if (heads && deep > 1 && !top) top = id;   // of the outermost real group; the drawing itself is one as well
                d.shape = id;
                d.picture = p.Get(260);
                if (top && top != id && w > 0 && h > 0 && g.w > 0 && g.h > 0) { d.w = std::min(1.f, w / g.w * g.kw); d.h = std::min(1.f, h / g.h * g.kh); }
                if (heads && w > 0 && h > 0 && outer_.w > 0 && outer_.h > 0) { g.kw = std::min(1.f, w / outer_.w * outer_.kw); g.kh = std::min(1.f, h / outer_.h * outer_.kh); }
                const uint16_t side[4] = {258, 256, 259, 257};
                for (int i = 0; i < 4; ++i) d.crop[i] = std::clamp(float(int32_t(p.Get(side[i]))) / 65536, 0.f, 0.95f);
                drawn_[top ? top : id].push_back(d);
            } else if (r.Box()) { const Group was = outer_; outer_ = g; Shapes(r.data, deep + 1, top, g); outer_ = was; }
        }
    }
    void Inline_(Block& b, const Look& l, Picture&& p, float w, float h) {
        if (w < 2 || h < 2 || w > 3000 || h > 4000 || out_.pictures.size() >= 2000 || !p.data) return;
        out_.pictures.push_back(std::move(p));
        b.pictures.push_back({uint32_t(b.text.size()), int(out_.pictures.size()) - 1, w, h});
        Put(b, l, L"\xFFFC");
    }
    bool Embedded(Block& b, const Char& c) {   // a picture that stands between the letters
        const View d = View(data_).Part(c.picture);
        const size_t head = d.U16(4), len = d.U32(0);
        if (old_ || head < 0x44 || len <= head || len > d.n) return false;
        const uint16_t kind = d.U16(6);
        size_t at = head;
        if (kind == 0x66) at += 1 + size_t(d.U8(at));   // the name of a linked file
        const View art = d.Part(at, len - std::min(len, at));
        const float w = Twips(d.U16(28)) * float(d.U16(32)) / 1000, h = Twips(d.U16(30)) * float(d.U16(34)) / 1000;
        ole::Record r;
        for (size_t k = 0; ole::Next(art, k, r);) {
            Picture p;
            View v = art.Part(r.at);
            if (r.type == 0xF007) v = r.data.Part(36 + size_t(r.data.U8(33)));
            else if (r.type < 0xF01A) continue;
            if (!ole::Blip(v, p)) continue;
            // cropped: the size counts what is left of it
            ole::Record s, f;
            if (ole::Find(art, 0xF004, s)) for (size_t q = 0; ole::Next(s.data, q, f);) if (f.type == 0xF00B) {
                ole::Props o;
                o.Read(f);
                const uint16_t side[4] = {258, 256, 259, 257};
                for (int i = 0; i < 4; ++i) p.crop[i] = std::clamp(float(int32_t(o.Get(side[i]))) / 65536, 0.f, 0.95f);
            }
            Inline_(b, c.look, std::move(p), w, h);
            return true;
        }
        return false;
    }

    // ---------------------------------------------------------------- notes
    void Notes() {
        const auto refs = [&](int i, std::vector<uint32_t>& cps) { const View v = New(i); const size_t n = v.n > 4 ? (v.n - 4) / 6 : 0; for (size_t k = 0; k < n && k < 100000; ++k) cps.push_back(v.U32(k * 4)); };
        const auto texts = [&](int i, std::vector<uint32_t>& cps) { const View v = New(i); for (size_t k = 0; k + 4 <= v.n && k < 400000; k += 4) cps.push_back(v.U32(k)); };
        refs(2, foot_.refs); texts(3, foot_.texts); refs(46, tail_.refs); texts(47, tail_.texts);
    }
    struct NoteList { std::vector<uint32_t> refs, texts; };
    void NoteTexts(uint32_t base, const NoteList& l, bool roman) {
        if (l.refs.empty() || l.texts.size() < 2) return;
        Block rule;
        rule.kind = Block::Rule;
        out_.blocks.push_back(rule);
        for (size_t i = 0; i < l.refs.size() && i + 1 < l.texts.size() && !full_; ++i) {
            const uint32_t from = l.texts[i], to = l.texts[i + 1], most = parts_[roman ? 5 : 1];
            if (to <= from || to > most) continue;
            const size_t at = out_.blocks.size();
            Range(base + from, base + to, out_.blocks);
            if (at >= out_.blocks.size() || out_.blocks[at].kind == Block::Grid) continue;
            Block& b = out_.blocks[at];
            b.label = roman ? CountAs(int(i) + 1, "lowerRoman") : std::to_wstring(i + 1);
            b.labelLook = b.runs.empty() ? Look{} : b.runs[0].look;
            b.labelLook.script = 0;
            b.left = std::max(b.left, 24.f);
            b.first = -24;
        }
    }
    void Width() {
        const View v = old_ ? Side(0x88) : New(6);
        const size_t n = v.n > 4 ? (v.n - 4) / 16 : 0;
        const uint32_t at = v.U32((n + 1) * 4 + 2);
        if (!n || at == 0xFFFFFFFF || old_) return;
        int w = 12240, l = 1800, r = 1800;
        Each(doc_.Part(size_t(at) + 2, doc_.U16(at)), old_, [&](uint16_t op, const View& x) { if (op == kSWidth) w = x.U16(0); else if (op == kSLeft) l = x.U16(0); else if (op == kSRight) r = x.U16(0); });
        out_.width = std::clamp(float(w - l - r) / 15, 280.f, 1500.f);
    }

    // ---------------------------------------------------------------- the text
    static void Put(Block& b, const Look& l, std::wstring_view s) {
        if (s.empty() || l.hidden) return;
        const uint32_t at = uint32_t(b.text.size());
        b.text += s;
        if (l.caps) CharUpperBuffW(b.text.data() + at, DWORD(b.text.size() - at));
        if (!b.runs.empty() && b.runs.back().look == l && b.runs.back().start + b.runs.back().len == at) b.runs.back().len += uint32_t(s.size());
        else b.runs.push_back({at, uint32_t(s.size()), l});
    }
    int Link(const std::wstring& to) {
        if (to.empty()) return -1;
        if (!out_.links.empty() && out_.links.back() == to) return int(out_.links.size()) - 1;
        out_.links.push_back(to);
        return int(out_.links.size()) - 1;
    }
    // Paragraphs of [from, to), tables put together.
    void Range(uint32_t from, uint32_t to, std::vector<Block>& out) {
        to = std::min(to, all_);
        std::vector<Para> all;
        fields_.clear();
        code_ = 0;
        link_ = -1;
        for (uint32_t cp = from; cp < to && !full_;) {
            if (!(all.size() & 63) && stop_()) return;
            uint32_t end = cp, fc = 0;
            uint16_t c = 0;
            for (; end < to; ++end) { c = Raw(end, fc); if (c == 13 || c == 7 || c == 12) break; if (end - cp > 2000000) break; }
            all.push_back(Paragraph(cp, end, c, fc, end >= to));
            cp = end + 1;
        }
        // A blank line at the very end of a note or a document says nothing.
        while (!all.empty() && all.back().f.b.text.empty() && all.back().after.empty() && !all.back().f.inTable) all.pop_back();
        size_t at = 0;
        Join(all, at, 0, out, 0);
    }
    const Char& CharAt(uint32_t fc, const Piece* p, int style) {   // the look of a letter; kept while the letters after it have the same
        if (p == lookPiece_ && style == lookStyle_ && fc >= lookFrom_ && fc < lookTo_) return look_;
        const Solved& s = StyleOf(style);
        look_ = s.c;
        const Span* sp = SpanAt(chars_, fc);
        if (sp) { Apply(sp->g, look_, s.c); lookFrom_ = sp->from; lookTo_ = sp->to; } else { lookFrom_ = fc; lookTo_ = fc + 1; }
        Quick(p, [&](const View& g, bool old) { const bool was = old_; old_ = old; Apply(g, look_, s.c); old_ = was; });
        look_.look.font = FontName(look_.font);
        lookPiece_ = p; lookStyle_ = style;
        return look_;
    }
    template <class F> void Quick(const Piece* p, F&& f) {   // changes that a quick save only wrote beside the text
        if (!p || !p->prm) return;
        if (p->prm & 1) { const size_t i = p->prm >> 1; if (i < prc_.size()) f(prc_[i], old_); return; }
        static const std::map<int, uint8_t> one = {{4, 2}, {5, 5}, {0x18, 24}, {0x19, 25}, {0x41, 65}, {0x55, 85}, {0x56, 86}, {0x57, 87}, {0x5A, 90}, {0x5B, 91}, {0x5C, 92}, {0x5E, 94}, {0x62, 98}, {0x68, 104}};
        if (const auto it = one.find(p->prm >> 1 & 0x7F); it != one.end()) { const uint8_t g[3] = {it->second, uint8_t(p->prm >> 8), 0}; f(View(g, 2), true); }
    }
    Para Paragraph(uint32_t cp, uint32_t end, uint16_t mark, uint32_t markFc, bool cut) {
        const Piece* pm = cut ? nullptr : PieceAt(end);
        uint32_t fc = markFc;
        if (cut && end > cp) Raw(end - 1, fc);
        const Span* sp = SpanAt(paras_, fc);
        int style = sp ? sp->style : 0;
        if (sp) Each(sp->g, old_, [&](uint16_t op, const View& v) { if (op == kPStyle) style = v.U16(0); });
        Para q;
        q.f = StyleOf(style).f;
        if (sp) {
            Apply(sp->g, q.f);
            const auto def = [&](const View& g, auto&& self, int deep) -> void {
                Each(g, old_, [&](uint16_t op, const View& v) {
                    if ((op == kPHuge || op == kPHugeOld) && deep < 2) { const View d(data_); self(d.Part(size_t(v.U32(0)) + 2, d.U16(v.U32(0))), self, deep + 1); }
                    else if (op == kTDef || op == kTShade || op == kTAlign || op == kTHeight) {
                        const uint32_t n = uint32_t(v.n), o = op;
                        q.table.append(reinterpret_cast<const char*>(&o), 4).append(reinterpret_cast<const char*>(&n), 4).append(reinterpret_cast<const char*>(v.p), v.n);
                    }
                });
            };
            if (q.f.rowEnd || q.f.innerRow) def(sp->g, def, 0);
        }
        Quick(pm, [&](const View& g, bool old) { const bool was = old_; old_ = old; Apply(g, q.f); old_ = was; });
        Format& f = q.f;
        if (f.inTable && !f.depth) f.depth = 1;
        if (!f.inTable) f.depth = 0;
        q.row = f.depth == 1 ? f.rowEnd && mark == 7 : f.innerRow;
        q.cell = !q.row && f.depth > 0 && (f.depth == 1 ? mark == 7 : f.innerCell);
        Block& b = f.b;
        if (b.kind == Block::Para && f.outline < 9) b.kind = f.outline == 0 ? Block::Heading : Block::Sub;
        // drawings that belong to this paragraph
        for (auto i = std::lower_bound(beside_.begin(), beside_.end(), cp, [](const Beside& s, uint32_t c) { return s.cp < c; }); i != beside_.end() && i->cp <= end && cp < parts_[0]; ++i) {
            if (auto all = drawn_.find(i->shape); all != drawn_.end()) for (auto& d : all->second) {
                if (d.picture && d.picture <= blips_.size()) { Picture p = blips_[d.picture - 1]; std::copy(d.crop, d.crop + 4, p.crop); Inline_(b, Look{}, std::move(p), i->w * d.w, i->h * d.h); }
                if (d.shape != i->shape && inBox_ < 3 && boxes_.count(d.shape)) q.after.push_back(d.shape);
            }
            if (inBox_ < 3 && boxes_.count(i->shape)) q.after.push_back(i->shape);
        }
        std::string bytes;
        Char narrow;
        const auto flush = [&] {
            if (bytes.empty()) return;
            UINT page = cp_;
            if (narrow.font >= 0 && size_t(narrow.font) < fonts_.size()) if (const UINT s = OfSet(fonts_[size_t(narrow.font)].set)) page = s;
            std::wstring w = Narrow(bytes, page);
            if (_wcsicmp(narrow.look.font.c_str(), L"Symbol") == 0 || _wcsnicmp(narrow.look.font.c_str(), L"Wingdings", 9) == 0) { w.clear(); for (unsigned char x : bytes) w += SymbolChar(wchar_t(0xF000 + x), narrow.look.font); narrow.look.font.clear(); }
            Put(b, narrow.look, w);
            bytes.clear();
        };
        for (uint32_t i = cp; i < end; ++i) {
            const uint16_t c = Raw(i, fc);
            const Piece* p = PieceAt(i);
            const Char& ch = CharAt(fc, p, style);
            if (c == 0x13) { flush(); fields_.push_back({true, false, link_}); ++code_; if (code_ == 1) words_.clear(); continue; }
            if (c == 0x14) { flush(); if (!fields_.empty() && fields_.back().code) { fields_.back().code = false; --code_; if (!code_) FieldLink(); } continue; }
            if (c == 0x15) { flush(); if (!fields_.empty()) { if (fields_.back().code) --code_; link_ = fields_.back().link; fields_.pop_back(); } continue; }
            if (code_) { if (words_.size() < 5000 && c >= 32) words_ += wchar_t(c); continue; }
            if (ch.deleted) continue;
            Char now = ch;
            now.look.link = link_;
            if (c >= 32 && !p->wide && old_) {   // letters of the PC it was written on
                if (!bytes.empty() && !(narrow.look == now.look && narrow.font == now.font)) flush();
                narrow = now;
                bytes += char(c);
                continue;
            }
            flush();
            Letter(b, c, i, p->wide, now);
        }
        flush();
        const Solved& s = StyleOf(style);
        if (b.text.empty()) { uint32_t at = 0; Raw(std::min(end, all_ ? all_ - 1 : 0), at); Look l = CharAt(at, pm, style).look; l.hidden = false; b.runs.push_back({0, 0, l}); }
        else if (f.list > 0) Bullet(f, b, s.c);
        return q;
    }
    void Letter(Block& b, uint16_t c, uint32_t cp, bool wide, const Char& ch) {
        const Look& l = ch.look;
        if (ch.symbol && (c == 0x28 || c == 0xF028)) { Look s = l; s.font.clear(); Put(b, s, std::wstring(1, SymbolChar(ch.symbol, FontName(ch.symbolFont)))); return; }
        switch (c) {
        case 1: if (ch.hasPicture && !ch.object) Embedded(b, ch); return;
        case 2: {   // a note's number; in the note itself the label shows it
            for (auto* n : {&foot_, &tail_}) if (const auto i = std::lower_bound(n->refs.begin(), n->refs.end(), cp); cp < parts_[0] && i != n->refs.end() && *i == cp) {
                Look s = l;
                s.script = 1;
                Put(b, s, n == &foot_ ? std::to_wstring(i - n->refs.begin() + 1) : CountAs(int(i - n->refs.begin()) + 1, "lowerRoman"));
            }
            return;
        }
        case 9: Put(b, l, L"\t"); return;
        case 11: Put(b, l, L"\n"); return;
        case 14: Put(b, l, L"\n"); return;
        case 30: Put(b, l, L"\x2011"); return;
        }
        if (c < 32) return;
        wchar_t w = wchar_t(c);
        if (!wide && c >= 0x80 && c < 0xA0) { const char x = char(c); MultiByteToWideChar(1252, 0, &x, 1, &w, 1); }
        if (w >= 0xF000 && w <= 0xF0FF) { Look s = l; s.font.clear(); Put(b, s, std::wstring(1, SymbolChar(w, l.font))); return; }
        if (w == 0xFFFC || (w >= 0xFFFE)) w = L' ';
        Put(b, l, std::wstring_view(&w, 1));
    }
    void FieldLink() {   // HYPERLINK "address"
        const size_t h = words_.find(L"HYPERLINK");
        if (h == std::wstring::npos) return;
        const bool local = words_.find(L"\\l", h) != std::wstring::npos;
        const size_t a = words_.find(L'"', h), z = a == std::wstring::npos ? a : words_.find(L'"', a + 1);
        if (z != std::wstring::npos) link_ = Link((local ? L"#" : L"") + words_.substr(a + 1, z - a - 1));
    }

    // ---------------------------------------------------------------- paragraphs into blocks, tables among them
    void Push(std::vector<Block>& to, Para& q) {
        out_.chars += q.f.b.text.size();
        ++out_.paragraphs;
        to.push_back(std::move(q.f.b));
        if (out_.chars > kChars || out_.paragraphs > kBlocks) full_ = true;
        const auto after = std::move(q.after);
        for (uint32_t shape : after) TextBox(shape, to);
    }
    void TextBox(uint32_t shape, std::vector<Block>& to) {
        const auto x = boxes_.find(shape);
        if (x == boxes_.end()) return;
        const auto [a, z] = x->second;
        const uint32_t base = (parts_[0] ? parts_[0] : all_) + parts_[1] + parts_[2] + parts_[3] + parts_[4] + parts_[5];
        boxes_.erase(x);   // once only
        const auto fields = std::move(fields_);
        const auto code = code_;
        const auto link = link_;
        ++inBox_;
        Range(base + a, base + z, to);
        --inBox_;
        fields_ = fields; code_ = code; link_ = link;
    }
    void Join(std::vector<Para>& all, size_t& at, int depth, std::vector<Block>& to, int deep) {   // what lies at this depth, until it gets less
        while (at < all.size() && !full_) {
            Para& q = all[at];
            if (q.f.depth > depth && deep < 30) { Table_(all, at, depth + 1, to, deep + 1); continue; }
            if (q.f.depth < depth) return;
            const bool ends = depth > 0 && (q.cell || q.row);
            if (q.row) return;
            const bool close = at > 0 && q.f.contextual && !to.empty() && all[at - 1].f.contextual;
            if (close && to.back().kind != Block::Grid) { to.back().after = 0; q.f.b.before = 0; }
            Push(to, q);
            ++at;
            if (ends) return;
        }
        if (full_) at = all.size();
    }
    struct Edge { bool on = false; uint32_t color = 0; };
    struct Slot { int left = 0, right = 0; bool merged = false, below = false, starts = false; uint8_t valign = 0; uint32_t fill = kNone; Edge edge[4]; };
    Edge Line80(const View& v) const {   // 4 bytes: width, kind, colour of sixteen, space
        if (old_) { const uint16_t b = v.U16(0); return {(b & 0x18) != 0 || (b & 7) != 0, 0}; }
        const uint32_t all = v.U32(0);
        if (all == 0xFFFFFFFF || !v.U8(1)) return {};
        const uint32_t c = kSixteen[std::min<int>(v.U8(2), 16)];
        return {true, c == kNone ? 0 : c};
    }
    void RowOf(const std::string& saved, std::vector<Slot>& out, uint8_t& align, float& height) const {
        const View v(saved);
        for (size_t at = 0; at + 8 <= v.n;) {
            const uint32_t op = v.U32(at), n = v.U32(at + 4);
            const View d = v.Part(at + 8, n);
            at += 8 + size_t(n);
            if (op == kTAlign) align = std::min<uint8_t>(d.U8(0), 2);
            else if (op == kTHeight) height = std::clamp(Twips(d.I16(0)), 0.f, 1000.f);
            else if (op == kTDef) {
                const int cells = std::min<int>(d.U8(0), 64);
                const size_t each = old_ ? 10 : 20, first = 1 + size_t(cells + 1) * 2;
                out.assign(size_t(cells), {});
                for (int i = 0; i < cells; ++i) {
                    Slot& s = out[size_t(i)];
                    s.left = d.I16(1 + size_t(i) * 2);
                    s.right = d.I16(3 + size_t(i) * 2);
                    const View c = d.Part(first + size_t(i) * each, each);
                    const uint16_t f = c.U16(0);
                    s.merged = (f & 2) != 0;
                    if (!old_) { s.below = (f >> 5 & 3) == 1; s.starts = (f >> 5 & 3) == 3; s.valign = std::min<uint8_t>(uint8_t(f >> 7 & 3), 2); }
                    static const int side[4] = {1, 0, 3, 2};   // kept as top, left, bottom, right
                    for (int e = 0; e < 4; ++e) s.edge[e] = Line80(c.Part((old_ ? 2 : 4) + size_t(side[e]) * (old_ ? 2 : 4)));
                }
            } else if (op == kTShade) for (size_t i = 0; i < out.size() && (i + 1) * 10 <= d.n; ++i) out[i].fill = Shade(d.Part(i * 10, 10));
        }
    }
    void Table_(std::vector<Para>& all, size_t& at, int depth, std::vector<Block>& to, int deep) {
        struct Got { std::vector<std::vector<Block>> cells; std::vector<Slot> slots; float height = 0; };
        std::vector<Got> rows;
        uint8_t align = 0;
        const size_t from = at;
        for (Got row; at < all.size() && !full_ && all[at].f.depth >= depth;) {
            Para& q = all[at];
            if (q.f.depth == depth && q.row) {
                RowOf(q.table, row.slots, align, row.height);
                rows.push_back(std::move(row));
                row = {};
                ++at;
            } else {
                std::vector<Block> cell;
                const size_t was = at;
                Join(all, at, depth, cell, deep);
                if (at == was) ++at;
                row.cells.push_back(std::move(cell));
            }
            const bool last = at >= all.size() || all[at].f.depth < depth;
            if (last && !row.cells.empty()) { rows.push_back(std::move(row)); row = {}; }
        }
        if (at == from) ++at;
        if (rows.empty()) return;
        // the columns: every place where a cell ends, a hair's breadth apart counts as one
        std::vector<int> edges;
        for (auto& r : rows) for (auto& s : r.slots) { edges.push_back(s.left); edges.push_back(s.right); }
        std::sort(edges.begin(), edges.end());
        std::vector<int> grid;
        for (int e : edges) if (grid.empty() || e - grid.back() > 30) grid.push_back(e);
        if (grid.size() > 256) grid.resize(256);
        const auto column = [&](int x) { const auto i = std::upper_bound(grid.begin(), grid.end(), x); return i == grid.begin() ? 0 : int(i - grid.begin()) - 1; };
        Table t;
        for (size_t i = 0; i + 1 < grid.size(); ++i) t.cols.push_back(Twips(grid[i + 1] - grid[i]));
        t.left = grid.empty() ? 0 : std::max(0.f, Twips(grid[0]) + 7);
        t.align = align;
        std::map<int, std::pair<size_t, size_t>> open;
        for (auto& r : rows) {
            Row row;
            row.height = r.height;
            const bool plain = r.slots.empty();
            int col = 0;
            for (size_t i = 0; i < r.cells.size() && col < 256; ++i) {
                Slot s;
                if (i < r.slots.size()) s = r.slots[i];
                else if (!plain) { if (!row.cells.empty()) std::move(r.cells[i].begin(), r.cells[i].end(), std::back_inserter(row.cells.back().blocks)); continue; }
                Cell c;
                c.col = plain ? col : column(s.left);
                c.span = plain ? 1 : std::max(1, column(s.right) - c.col);
                if (s.merged && !row.cells.empty()) { Cell& b = row.cells.back(); b.span = std::max(b.span, c.col + c.span - b.col); b.edge[2] = s.edge[2].on ? s.edge[2].color : kNone; col = b.col + b.span; continue; }
                if (!row.cells.empty()) c.col = std::max(c.col, row.cells.back().col + row.cells.back().span);
                col = c.col + c.span;
                if (s.below) if (const auto o = open.find(c.col); o != open.end()) { Cell& b = t.rows[o->second.first].cells[o->second.second]; ++b.rows; if (s.edge[3].on) b.edge[3] = s.edge[3].color; continue; }
                c.valign = s.valign;
                c.fill = s.fill;
                for (int e = 0; e < 4; ++e) c.edge[e] = plain ? 0xC0C0C0u : s.edge[e].on ? s.edge[e].color : kNone;
                c.blocks = std::move(r.cells[i]);
                if (s.starts || s.below) open[c.col] = {t.rows.size(), row.cells.size()}; else open.erase(c.col);
                row.cells.push_back(std::move(c));
            }
            while (t.cols.size() < size_t(col)) t.cols.push_back(0);
            t.rows.push_back(std::move(row));
        }
        Block b;
        b.kind = Block::Grid;
        out_.tables.push_back(std::move(t));
        b.table = int(out_.tables.size()) - 1;
        to.push_back(std::move(b));
    }

    Page& out_;
    const Stop& stop_;
    std::string main_, table_, data_;
    View doc_, side_;
    bool old_ = false, full_ = false, cut_ = false, indenting_ = false;
    UINT cp_ = 1252;
    uint32_t parts_[8] = {}, all_ = 0;   // letters of the text, footnotes, headers, macros, comments, endnotes, text boxes, boxes in headers
    std::vector<Piece> pieces_;
    std::vector<View> prc_;
    size_t piece_ = 0;
    std::vector<Span> paras_, chars_;
    std::vector<Font> fonts_;
    std::vector<Style> styles_;
    std::map<int, Solved> solved_;
    int defFont_ = 0, hugeDepth_ = 0, nested_ = 0, inBox_ = 0;
    std::vector<List> lists_;
    std::vector<Use> uses_;
    std::map<int, std::map<int, int>> counts_;
    std::set<std::pair<int, int>> started_;
    std::vector<Beside> beside_;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> boxes_;
    std::map<uint32_t, std::vector<Drawn>> drawn_;
    Group outer_;
    std::vector<Picture> blips_;
    NoteList foot_, tail_;
    struct Field { bool code = false, dummy = false; int link = -1; };
    std::vector<Field> fields_;
    std::wstring words_;
    int code_ = 0, link_ = -1;
    Char look_;
    const Piece* lookPiece_ = nullptr;
    int lookStyle_ = -2;
    uint32_t lookFrom_ = 1, lookTo_ = 0;
};

} // namespace

bool ReadDoc97(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop) {
    Doc97 d(p, stop);
    if (!d.Read(path, err) || stop()) return false;
    p.status = d.onlyMargins ? L"Word 97-2003 document  ·  only headers and footers" : !p.chars && p.pictures.empty() ? L"Word 97-2003 document  ·  empty" : L"Word 97-2003 document";
    if (p.blocks.empty()) p.blocks.emplace_back();
    return true;
}

} // namespace glimpse::fil::page
