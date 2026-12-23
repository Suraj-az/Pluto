// Pluto image module - reads DXF files, text and binary (img_cad.h).
#include "image/img_cad.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace glimpse::cad {
namespace {

constexpr double kPi = 3.14159265358979323846, kDeg = kPi / 180;
constexpr uint64_t kMaxBytes = 512ull << 20;
constexpr size_t kMaxPoints = 12'000'000, kMaxTags = 40'000'000;

struct Tag {
    int c = 0;
    std::string_view s;
    double d = 0;
    bool num = false;

    double Num() const {
        double v = d;
        if (!num) {
            const char *a = s.data(), *e = a + s.size();
            while (a < e && (*a == ' ' || *a == '\t' || *a == '+')) ++a;
            v = 0;
            std::from_chars(a, e, v);
        }
        return std::isfinite(v) && std::abs(v) < 1e14 ? v : 0;
    }
    int Int() const { return int(std::clamp(Num(), -2147483647., 2147483647.)); }
    uint64_t Hex() const {
        uint64_t v = 0;
        const char *a = s.data(), *e = a + s.size();
        while (a < e && *a == ' ') ++a;
        std::from_chars(a, e, v, 16);
        return v;
    }
    std::string_view Str() const {
        auto t = s;
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
        return t;
    }
};
using Tags = std::vector<Tag>;

// The stream of "group code, value" pairs, either as lines of text or packed.
class Source {
    std::vector<char> b_;
    size_t at_ = 0;
    bool wide_ = true;      // two-byte group codes
public:
    bool binary = false, broken = false;

    bool Open(const std::wstring& path, std::wstring& err) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (f == INVALID_HANDLE_VALUE) { err = L"can't read the drawing"; return false; }
        LARGE_INTEGER n{};
        GetFileSizeEx(f, &n);
        bool ok = n.QuadPart > 0 && uint64_t(n.QuadPart) <= kMaxBytes;
        if (!ok) err = n.QuadPart ? L"the drawing is too large" : L"the file is empty";
        if (ok) {
            b_.resize(size_t(n.QuadPart));
            size_t got = 0;
            while (got < b_.size()) {
                DWORD r = 0;
                if (!ReadFile(f, b_.data() + got, DWORD(std::min<size_t>(b_.size() - got, 16 << 20)), &r, nullptr) || !r) break;
                got += r;
            }
            b_.resize(got);
        }
        CloseHandle(f);
        if (!ok) return false;
        static const char kSign[] = "AutoCAD Binary DXF\r\n\x1a";
        if (b_.size() > 26 && !memcmp(b_.data(), kSign, 22)) {
            binary = true;
            at_ = 22;
            wide_ = b_[23] == 0;   // the first pair is "0, SECTION"
            return true;
        }
        if (b_.size() > 3 && !memcmp(b_.data(), "\xEF\xBB\xBF", 3)) at_ = 3;
        const size_t look = std::min<size_t>(b_.size(), 4096);
        if (memchr(b_.data(), 0, look)) { err = L"not a DXF drawing"; return false; }
        return true;
    }

    bool Next(Tag& t) { return binary ? Packed(t) : Lines(t); }

private:
    bool Line(std::string_view& out) {
        if (at_ >= b_.size()) return false;
        const char* a = b_.data() + at_;
        const char* e = static_cast<const char*>(memchr(a, '\n', b_.size() - at_));
        size_t n = e ? size_t(e - a) : b_.size() - at_;
        at_ += n + (e ? 1 : 0);
        while (n && a[n - 1] == '\r') --n;
        out = {a, n};
        return true;
    }
    bool Lines(Tag& t) {
        for (;;) {
            std::string_view c;
            if (!Line(c)) return false;
            while (!c.empty() && (c.front() == ' ' || c.front() == '\t')) c.remove_prefix(1);
            int code = 0;
            const auto r = std::from_chars(c.data(), c.data() + c.size(), code);
            if (r.ec != std::errc()) {
                if (c.empty() && at_ >= b_.size()) return false;
                broken = true;
                return false;
            }
            t = {};
            t.c = code;
            if (!Line(t.s)) return false;
            if (code != 999) return true;
        }
    }
    bool Packed(Tag& t) {
        t = {};
        const uint8_t* p = reinterpret_cast<const uint8_t*>(b_.data());
        const size_t n = b_.size();
        auto need = [&](size_t k) { return at_ + k <= n; };
        if (!need(2)) return false;
        int c = p[at_++];
        if (wide_) c |= p[at_++] << 8;
        else if (c == 255) { if (!need(2)) return false; c = p[at_] | p[at_ + 1] << 8; at_ += 2; }
        t.c = c;
        auto real = [&] { if (!need(8)) return false; memcpy(&t.d, p + at_, 8); at_ += 8; t.num = true; return true; };
        auto whole = [&](int k) {
            if (!need(size_t(k))) return false;
            int64_t v = 0;
            memcpy(&v, p + at_, size_t(k));
            t.d = k == 1 ? double(uint8_t(v)) : k == 2 ? double(int16_t(v)) : k == 4 ? double(int32_t(v)) : double(v);
            at_ += size_t(k); t.num = true; return true;
        };
        if ((c >= 10 && c < 60) || (c >= 110 && c < 150) || (c >= 210 && c < 240) || (c >= 460 && c < 470) || (c >= 1010 && c < 1060)) return real();
        if ((c >= 60 && c < 80) || (c >= 170 && c < 180) || (c >= 270 && c < 290) || (c >= 370 && c < 390) || (c >= 400 && c < 410) || (c >= 1060 && c < 1071)) return whole(2);
        if ((c >= 90 && c < 100) || (c >= 420 && c < 430) || (c >= 440 && c < 460) || c == 1071) return whole(4);
        if (c >= 160 && c < 170) return whole(8);
        if (c >= 290 && c < 300) return whole(1);
        if ((c >= 310 && c < 320) || c == 1004) {
            if (!need(1) || !need(1 + size_t(p[at_]))) return false;
            t.s = {b_.data() + at_ + 1, p[at_]};
            at_ += 1 + size_t(p[at_]);
            return true;
        }
        const void* z = memchr(p + at_, 0, n - at_);
        if (!z) return false;
        t.s = {b_.data() + at_, size_t(static_cast<const uint8_t*>(z) - p - at_)};
        at_ += t.s.size() + 1;
        return true;
    }
};

std::string Upper(std::string_view s) { std::string r(s); for (auto& c : r) if (c >= 'a' && c <= 'z') c -= 32; return r; }

const wchar_t* UnitName(int u) {
    static const wchar_t* k[] = {L"", L"inches", L"feet", L"miles", L"mm", L"cm", L"m", L"km", L"microinches", L"mils", L"yards", L"\u00E5ngstr\u00F6m", L"nm", L"\u00B5m", L"dm", L"dam", L"hm", L"Gm",
                                 L"au", L"light years", L"parsecs", L"US survey feet"};
    return u >= 0 && u < int(std::size(k)) ? k[u] : L"";
}
const wchar_t* VersionName(std::string_view v) {
    static const struct { const char* c; const wchar_t* n; } k[] = {{"AC1006", L"R10"}, {"AC1009", L"R11/R12"}, {"AC1012", L"R13"}, {"AC1014", L"R14"}, {"AC1015", L"2000"}, {"AC1018", L"2004"},
        {"AC1021", L"2007"}, {"AC1024", L"2010"}, {"AC1027", L"2013"}, {"AC1032", L"2018"}};
    for (auto& x : k) if (v == x.c) return x.n;
    return v < "AC1006" ? L"before R10" : L"";
}

struct Style { std::wstring font; uint8_t set = 0; double widen = 1, slant = 0; };

class Reader {
    Doc& d;
    Source& in;
    const Stop& stop;
    UINT cp_ = 1252;
    bool utf8_ = false, lazy_ = false;
    double dimText_ = 2.5, dimArrow_ = 2.5, dimScale_ = 1;
    std::unordered_map<std::string, int> blockAt_, layerAt_, lineAt_, styleAt_;
    std::vector<Style> styles_;
    std::unordered_map<uint64_t, std::string> records_;   // block record handle -> block name
    std::unordered_map<uint64_t, uint16_t> layerBy_;
    std::unordered_map<uint64_t, std::string> styleBy_;
    size_t tags_ = 0;
    Tag next_;
    bool have_ = false, end_ = false;
    Tags t_, inner_;  // the entity being read, and the "Embedded Object" at its end, which repeats the codes with other meanings
    std::string name_;
    // a POLYLINE waits for its vertices
    struct Poly { bool on = false; Tags head; std::vector<P3> p; std::vector<double> bulge, w0, w1; std::vector<std::array<int, 4>> faces; std::vector<bool> skip; } poly_;

public:
    Reader(Doc& doc, Source& s, const Stop& st) : d(doc), in(s), stop(st) {}

    bool Run() {
        d.blocks.push_back({"*MODEL_SPACE"});
        blockAt_["*MODEL_SPACE"] = 0;
        d.layers.push_back({L"0"});
        layerAt_["0"] = 0;
        d.lines.push_back({"CONTINUOUS"});
        lineAt_["CONTINUOUS"] = 0;
        d.spaces.push_back({L"Model", 0});
        styles_.push_back({L"Arial"});
        if (!Take()) return false;
        int seen = 0;
        while (!end_) {
            if (next_.c != 0) { if (!Take()) break; continue; }
            const auto s = next_.Str();
            if (s == "SECTION") {
                ++seen;
                if (!Take()) break;
                const std::string what = next_.c == 2 ? Upper(next_.Str()) : "";
                if (what == "HEADER") Header();
                else if (what == "TABLES") Tables();
                else if (what == "BLOCKS") Blocks();
                else if (what == "ENTITIES") Entities(-1);
                else if (what == "OBJECTS") Objects();
                else Skip();
            } else if (s == "EOF") return seen > 0;
            else if (!Take()) break;
            if (stop && stop()) return false;
        }
        d.cut = seen > 0;
        return seen > 0;
    }

    void Finish() {
        // Layouts whose block holds something; the first ones are found by name when the file has no list of them.
        std::vector<Space> list{d.spaces[0]};
        for (size_t i = 1; i < d.spaces.size(); ++i) {
            auto& s = d.spaces[i];
            if (s.block < 0 && s.record) if (auto r = records_.find(s.record); r != records_.end()) s.block = Find(r->second);
            if (s.block > 0 && !d.blocks[size_t(s.block)].parts.empty()) list.push_back(s);
        }
        if (d.spaces.size() == 1)
            if (const int p = Find("*PAPER_SPACE"); p > 0 && !d.blocks[size_t(p)].parts.empty()) list.push_back({L"Layout", p, true, 1});
        std::stable_sort(list.begin() + 1, list.end(), [](auto& a, auto& b) { return a.tab < b.tab; });
        d.spaces = std::move(list);
    }

private:
    bool Take() {
        if (end_) return false;
        if (++tags_ > kMaxTags || ((tags_ & 0xFFFF) == 0 && stop && stop()) || !in.Next(next_)) { end_ = true; next_ = {}; return false; }
        return true;
    }
    void Skip() { while (Take()) if (next_.c == 0 && next_.Str() == "ENDSEC") return; }
    // The next "0, NAME" and everything up to the one after it.
    bool Whole() {
        if (end_ || next_.c != 0) return false;
        name_ = Upper(next_.Str());
        t_.clear(); inner_.clear();
        bool inner = false;
        while (Take() && next_.c != 0) {
            if (next_.c == 101) inner = true;
            if (auto& to = inner ? inner_ : t_; to.size() < 4'000'000) to.push_back(next_);
        }
        return true;
    }

    std::wstring Wide(std::string_view s) const {
        if (utf8_ && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0) > 0) return Utf8ToWide(s.data(), s.size());
        if (s.empty()) return {};
        std::wstring w(s.size(), 0);
        const int n = MultiByteToWideChar(cp_, 0, s.data(), int(s.size()), w.data(), int(w.size()));
        w.resize(size_t(std::max(n, 0)));
        return w;
    }
    // \U+00E4 and \M+1xxxx, in any text of any version.
    std::wstring Text(std::string_view s) const {
        std::wstring w = Wide(s), r;
        if (w.find(L"+") == w.npos) return w;
        for (size_t i = 0; i < w.size(); ++i) {
            if (w[i] == L'\\' && i + 6 < w.size() && (w[i + 1] == L'U' || w[i + 1] == L'u') && w[i + 2] == L'+') {
                const std::wstring h = w.substr(i + 3, 4);
                wchar_t* e = nullptr;
                const long v = wcstol(h.c_str(), &e, 16);
                if (e == h.c_str() + 4 && v >= 32) { r += wchar_t(v); i += 6; continue; }
            } else if (w[i] == L'\\' && i + 7 < w.size() && w[i + 1] == L'M' && w[i + 2] == L'+' && w[i + 3] >= L'1' && w[i + 3] <= L'5') {
                static const UINT kPage[] = {932, 950, 949, 1361, 936};
                const std::wstring h = w.substr(i + 4, 4);
                wchar_t* e = nullptr;
                const long v = wcstol(h.c_str(), &e, 16);
                const char b[2] = {char(v >> 8), char(v)};
                wchar_t o[2]{};
                if (e == h.c_str() + 4 && MultiByteToWideChar(kPage[w[i + 3] - L'1'], 0, b, 2, o, 2) > 0) { r += o[0]; i += 7; continue; }
            }
            r += w[i];
        }
        return r;
    }

    int Find(const std::string& name) const { const auto i = blockAt_.find(name); return i == blockAt_.end() ? -1 : i->second; }
    int BlockOf(std::string_view s) {
        std::string n = Upper(s);
        if (n == "$MODEL_SPACE") n = "*MODEL_SPACE";
        if (n == "$PAPER_SPACE") n = "*PAPER_SPACE";
        const auto [i, fresh] = blockAt_.try_emplace(n, int(d.blocks.size()));
        if (fresh) d.blocks.push_back({n});
        return i->second;
    }
    uint16_t LayerOf(std::string_view s) {
        const auto [i, fresh] = layerAt_.try_emplace(Upper(s), int(d.layers.size()));
        if (fresh) { if (d.layers.size() > 32000) { i->second = 0; return 0; } d.layers.push_back({Text(s)}); }
        return uint16_t(i->second);
    }
    int16_t LineOf(std::string_view s) {
        const std::string n = Upper(s);
        if (n == "BYLAYER" || n.empty()) return -1;
        if (n == "BYBLOCK") return -2;
        const auto [i, fresh] = lineAt_.try_emplace(n, int(d.lines.size()));
        if (fresh) { if (d.lines.size() > 30000) { i->second = 0; return 0; } d.lines.push_back({n}); }
        return int16_t(i->second);
    }
    const Style& StyleOf(std::string_view s) const { const auto i = styleAt_.find(Upper(s)); return styles_[i == styleAt_.end() ? 0 : size_t(i->second)]; }

    static uint8_t FontMarks(std::wstring& f) {
        uint8_t set = 0;
        for (const auto& [w, m] : {std::pair{L" bold italic", uint8_t(kBold | kItalic)}, {L" bold", uint8_t(kBold)}, {L" italic", uint8_t(kItalic)}})
            if (f.size() > wcslen(w) && !_wcsicmp(f.c_str() + f.size() - wcslen(w), w)) { f.resize(f.size() - wcslen(w)); set |= m; break; }
        return set;
    }
    // The letters AutoCAD draws with its own stroke fonts are not on this PC. Arial is close in width and shape.
    static void FontOf(std::wstring file, Style& s) {
        const size_t at = file.find_last_of(L"\\/");
        if (at != file.npos) file.erase(0, at + 1);
        file = ToLower(file);
        std::wstring ext;
        if (const size_t dot = file.rfind(L'.'); dot != file.npos) { ext = file.substr(dot + 1); file.resize(dot); }
        static const struct { const wchar_t* f; const wchar_t* n; uint8_t set; } k[] = {
            {L"arial", L"Arial", 0}, {L"arialbd", L"Arial", kBold}, {L"ariali", L"Arial", kItalic}, {L"arialbi", L"Arial", kBold | kItalic}, {L"arialn", L"Arial Narrow", 0}, {L"arialnb", L"Arial Narrow", kBold},
            {L"ariblk", L"Arial Black", 0}, {L"times", L"Times New Roman", 0}, {L"timesbd", L"Times New Roman", kBold}, {L"timesi", L"Times New Roman", kItalic}, {L"cour", L"Courier New", 0}, {L"courbd", L"Courier New", kBold},
            {L"calibri", L"Calibri", 0}, {L"calibrib", L"Calibri", kBold}, {L"cambria", L"Cambria", 0}, {L"consola", L"Consolas", 0}, {L"tahoma", L"Tahoma", 0}, {L"tahomabd", L"Tahoma", kBold}, {L"verdana", L"Verdana", 0},
            {L"verdanab", L"Verdana", kBold}, {L"trebuc", L"Trebuchet MS", 0}, {L"georgia", L"Georgia", 0}, {L"comic", L"Comic Sans MS", 0}, {L"romantic", L"Times New Roman", 0}, {L"swissk", L"Arial Black", 0},
            {L"romant", L"Times New Roman", 0}, {L"romanc", L"Times New Roman", 0}, {L"italict", L"Times New Roman", kItalic}, {L"italicc", L"Times New Roman", kItalic}, {L"monotxt", L"Consolas", 0}, {L"simhei", L"SimHei", 0}, {L"simsun", L"SimSun", 0},
            {L"msgothic", L"MS Gothic", 0}, {L"symbol", L"Symbol", 0}, {L"wingding", L"Wingdings", 0}, {L"isocpeur", L"ISOCPEUR", 0}, {L"segoeui", L"Segoe UI", 0}, {L"impact", L"Impact", 0}, {L"gothic", L"Century Gothic", 0}, {L"bahnschrift", L"Bahnschrift", 0}};
        s.font = L"Arial";
        for (auto& x : k) if (file == x.f) { s.font = x.n; s.set = x.set; return; }
        if (ext == L"ttf" || ext == L"otf" || ext == L"ttc") s.font = file;
    }

    // ---- sections
    void Header() {
        std::string var;
        P3 dir;
        while (Take()) {
            if (next_.c == 0) { if (next_.Str() == "ENDSEC") return; continue; }
            if (next_.c == 9) { var = Upper(next_.Str()); continue; }
            if (var == "$ACADVER" && next_.c == 1) { const auto v = next_.Str(); d.version = VersionName(v); utf8_ = v >= "AC1021"; }
            else if (var == "$DWGCODEPAGE" && next_.c == 3) Codepage(next_.Str());
            else if (var == "$INSUNITS" && next_.c == 70) d.units = UnitName(next_.Int());
            else if ((var == "$DIMTXT" || var == "$DIMASZ" || var == "$DIMSCALE") && next_.c == 40) { const double v = next_.Num(); if (v > 0) (var == "$DIMTXT" ? dimText_ : var == "$DIMASZ" ? dimArrow_ : dimScale_) = v; }
            else if (var == "$LTSCALE" && next_.c == 40) { const double v = next_.Num(); if (v > 0) d.ltScale = v; }
        }
    }
    void Codepage(std::string_view s) {
        std::string n = Upper(s);
        d.codepage = Utf8ToWide(n.c_str());
        static const struct { const char* n; UINT cp; } k[] = {{"KSC5601", 949}, {"BIG5", 950}, {"GB2312", 936}, {"JOHAB", 1361}, {"UTF-8", CP_UTF8}, {"UTF8", CP_UTF8}, {"ASCII", 1252}, {"MACINTOSH", 10000}, {"UTF16LE", CP_UTF8}, {"SJIS", 932}, {"MAC-ROMAN", 10000}};
        for (auto& x : k) if (n == x.n) { cp_ = x.cp; return; }
        const size_t at = n.find_first_of("0123456789");
        UINT v = 0;
        if (at != n.npos) std::from_chars(n.data() + at, n.data() + n.size(), v);
        if (n.starts_with("ISO")) v = n.find("8859") != n.npos ? 28590 + UINT(n.back() - '0') : 0;
        if (v && IsValidCodePage(v)) cp_ = v;
    }

    void Tables() {
        while (Take()) {
            if (next_.c != 0) continue;
            for (;;) {
                if (next_.Str() == "ENDSEC") return;
                if (next_.Str() == "ENDTAB") break;
                if (!Whole()) return;
                if (name_ == "LAYER") LayerRow();
                else if (name_ == "LTYPE") LineRow();
                else if (name_ == "STYLE") StyleRow();
                else if (name_ == "BLOCK_RECORD") RecordRow();
                else if (name_ == "VPORT") PortRow();
                if (end_) return;
            }
        }
    }
    void LayerRow() {
        std::string_view name; int flags = 0, colour = 7, rgb = -1, weight = -3; std::string_view line; uint64_t handle = 0;
        for (auto& t : t_) switch (t.c) {
            case 2: name = t.Str(); break;
            case 5: handle = t.Hex(); break;
            case 6: line = t.Str(); break;
            case 62: colour = t.Int(); break;
            case 70: flags = t.Int(); break;
            case 370: weight = t.Int(); break;
            case 420: rgb = t.Int() & 0xFFFFFF; break;
        }
        const uint16_t i = LayerOf(name);
        const int16_t lt = LineOf(line);
        auto& l = d.layers[i];
        l.off = colour < 0; l.frozen = flags & 1;
        colour = std::abs(colour);
        l.colour = rgb >= 0 ? kRgb | rgb : colour >= 1 && colour <= 255 ? colour : 7;
        l.line = std::max<int16_t>(lt, 0);
        l.weight = int16_t(weight < 0 ? -3 : std::min(weight, 211));
        if (handle) layerBy_[handle] = i;
    }
    void LineRow() {
        std::string_view name; std::vector<double> v; double len = 0;
        for (auto& t : t_) { if (t.c == 2) name = t.Str(); else if (t.c == 49 && v.size() < 64) v.push_back(t.Num()); else if (t.c == 40) len = t.Num(); }
        const int16_t i = LineOf(name);
        if (i <= 0) return;
        double sum = 0; bool gap = false;
        for (double x : v) { sum += std::abs(x); gap |= x < 0; }
        if (!gap || sum <= 0) v.clear();
        d.lines[size_t(i)].dash = std::move(v);
        d.lines[size_t(i)].length = sum > 0 ? sum : std::abs(len);
    }
    void StyleRow() {
        std::string_view name, file; std::wstring family; int marks = 0; Style s; uint64_t handle = 0; bool acad = false; int flags = 0;
        for (auto& t : t_) switch (t.c) {
            case 2: name = t.Str(); break;
            case 3: file = t.Str(); break;
            case 5: handle = t.Hex(); break;
            case 41: s.widen = t.Num(); break;
            case 50: s.slant = t.Num(); break;
            case 70: flags = t.Int(); break;
            case 1001: acad = Upper(t.Str()) == "ACAD"; break;
            case 1000: if (acad && family.empty()) family = Text(t.Str()); break;
            case 1071: if (acad) marks = t.Int(); break;
        }
        if (flags & 1) return;   // a file of shapes
        FontOf(Text(file), s);
        if (!family.empty()) { s.set = FontMarks(family); s.font = family; if (marks & 0x2000000) s.set |= kBold; if (marks & 0x1000000) s.set |= kItalic; }
        if (!(s.widen > 0.01 && s.widen < 100)) s.widen = 1;
        const auto [i, fresh] = styleAt_.try_emplace(Upper(name), int(styles_.size()));
        if (fresh) styles_.push_back(s); else styles_[size_t(i->second)] = s;
        if (handle) styleBy_[handle] = Upper(name);
    }
    void RecordRow() {
        uint64_t h = 0; std::string_view n;
        for (auto& t : t_) { if (t.c == 5) h = t.Hex(); else if (t.c == 2) n = t.Str(); }
        if (h) { std::string u = Upper(n); records_[h] = u; }
    }
    void PortRow() {
        std::string_view n; P3 v{0, 0, 1};
        for (auto& t : t_) switch (t.c) { case 2: n = t.Str(); break; case 16: v.x = t.Num(); break; case 26: v.y = t.Num(); break; case 36: v.z = t.Num(); break; }
        if (Upper(n) == "*ACTIVE" && !lazy_) { d.saved = Unit(v); lazy_ = true; }
    }

    void Blocks() {
        if (!Take()) return;
        while (!end_) {
            if (next_.c != 0) { Take(); continue; }
            if (next_.Str() == "ENDSEC") return;
            if (!Whole()) return;
            if (name_ != "BLOCK") continue;
            std::string_view n; P3 base; int flags = 0;
            for (auto& t : t_) switch (t.c) { case 2: n = t.Str(); break; case 10: base.x = t.Num(); break; case 20: base.y = t.Num(); break; case 30: base.z = t.Num(); break; case 70: flags = t.Int(); break; }
            const int b = BlockOf(n);
            d.blocks[size_t(b)].base = base;
            d.blocks[size_t(b)].outside = (flags & 4) != 0;
            Entities(b);
        }
    }

    // block -1: the ENTITIES section, where each one says whether it is on the model or on the sheet.
    void Entities(int block) {
        if (block < 0 && !Take()) return;
        const int paper = block < 0 ? BlockOf("*PAPER_SPACE") : -1;
        while (!end_) {
            if (next_.c != 0) { Take(); continue; }
            if (next_.Str() == "ENDSEC") { ClosePoly(block, paper); return; }
            if (next_.Str() == "ENDBLK") { ClosePoly(block, paper); Whole(); return; }
            if (next_.Str() == "BLOCK" && block >= 0) { ClosePoly(block, paper); return; }
            if (!Whole()) return;
            if (name_ == "VERTEX" && poly_.on) { Vertex(); continue; }
            ClosePoly(block, paper);
            if (name_ == "POLYLINE") { poly_ = {}; poly_.on = true; poly_.head = t_; continue; }
            if (name_ == "SEQEND") continue;
            Entity(Target(t_, block, paper));
            if (d.pts.size() > kMaxPoints) { d.cut = true; end_ = true; }
        }
    }
    int Target(const Tags& t, int block, int paper) const {
        if (block >= 0) return block;
        for (auto& x : t) if (x.c == 67) return x.Int() == 1 ? paper : 0;
        return 0;
    }

    // ---- entities
    static double Get(const Tags& t, int c, double other = 0) { for (auto& x : t) if (x.c == c) return x.Num(); return other; }
    static bool Has(const Tags& t, int c) { for (auto& x : t) if (x.c == c) return true; return false; }
    static std::string_view Str(const Tags& t, int c) { for (auto& x : t) if (x.c == c) return x.s; return {}; }
    static P3 Pt(const Tags& t, int c, P3 other = {}) {
        P3 p = other;
        int have = 0;
        for (auto& x : t) {
            if (x.c == c && !(have & 1)) { p.x = x.Num(); have |= 1; }
            else if (x.c == c + 10 && !(have & 2)) { p.y = x.Num(); have |= 2; }
            else if (x.c == c + 20 && !(have & 4)) { p.z = x.Num(); have |= 4; }
        }
        return p;
    }
    Look LookOf(const Tags& t, uint64_t* handle, bool& hidden) {
        Look l;
        for (auto& x : t) switch (x.c) {
            case 5: if (handle && !*handle) *handle = x.Hex(); break;
            case 6: l.line = LineOf(x.Str()); break;
            case 8: l.layer = LayerOf(x.Str()); break;
            case 48: { const double v = x.Num(); if (v > 0) l.ltScale = float(v); break; }
            case 60: if (x.Int() == 1) hidden = true; break;
            case 62: if (!(l.colour & kRgb)) { const int v = std::abs(x.Int()); l.colour = v <= 256 ? v : kByLayer; } break;
            case 370: { const int v = x.Int(); l.weight = int16_t(v >= -3 && v <= 211 ? v : -1); break; }
            case 420: l.colour = kRgb | (x.Int() & 0xFFFFFF); break;
        }
        return l;
    }

    Part* Add(int block, Part p) {
        auto& b = d.blocks[size_t(block)];
        b.parts.push_back(p);
        return &b.parts.back();
    }
    uint32_t Points(const std::vector<P3>& v) { const auto at = uint32_t(d.pts.size()); d.pts.insert(d.pts.end(), v.begin(), v.end()); return at; }
    void Line(int block, Part p, const std::vector<P3>& v, bool closed = false) {
        if (v.size() < 2) return;
        p.kind = closed ? Kind::Loop : Kind::Line;
        p.at = Points(v); p.n = uint32_t(v.size());
        Add(block, p);
    }
    void Area(int block, Part p, const std::vector<P3>& v, Kind kind = Kind::Fill) {
        if (v.size() < 3) return;
        d.loops.push_back({Points(v), uint32_t(v.size())});
        p.kind = kind; p.at = uint32_t(d.loops.size() - 1); p.n = 1; p.width = 0;
        Add(block, p);
    }
    void Arc(int block, Part p, P3 c, P3 u, P3 v, double a0, double a1) {
        if (!(a1 > a0)) a1 += 2 * kPi * std::ceil((a0 - a1) / (2 * kPi) + 1e-12);
        if (a1 - a0 < 1e-9) a1 = a0 + 2 * kPi;
        if (a1 - a0 > 2 * kPi) a1 = a0 + 2 * kPi;
        p.kind = Kind::Arc; p.at = uint32_t(d.arcs.size());
        d.arcs.push_back({c, u, v, a0, a1});
        Add(block, p);
    }

    // The arc a "bulge" stands for, without its first point.
    template <class F> static void Bulge(P2 a, P2 b, double bulge, F&& add) {
        const double dx = b.x - a.x, dy = b.y - a.y, len = std::sqrt(dx * dx + dy * dy);
        if (std::abs(bulge) > 1e-9 && std::abs(bulge) < 1e6 && len > 0) {
            const double turn = 4 * std::atan(bulge), k = (1 / bulge - bulge) / 4;
            const P2 c{(a.x + b.x) / 2 - dy * k, (a.y + b.y) / 2 + dx * k};
            const double r = std::hypot(a.x - c.x, a.y - c.y), from = std::atan2(a.y - c.y, a.x - c.x);
            const int n = std::clamp(int(std::ceil(std::abs(turn) / 0.05)), 2, 128);
            for (int i = 1; i < n; ++i) add(P2{c.x + r * std::cos(from + turn * i / n), c.y + r * std::sin(from + turn * i / n)}, double(i) / n);
        }
        add(b, 1.);
    }

    void Path(int block, Part p, const Frame& f, double z, const std::vector<P2>& v, const std::vector<double>& bulge, const std::vector<double>& w0, const std::vector<double>& w1, bool closed) {
        const size_t n = v.size();
        if (n < 2) return;
        double most = 0, least = 1e300;
        const size_t segs = closed ? n : n - 1;
        for (size_t i = 0; i < segs; ++i) for (double w : {w0[i], w1[i]}) { most = std::max(most, w); least = std::min(least, w); }
        if (most > 0 && most - least > most * 1e-6) {   // tapered: arrows and the like
            for (size_t i = 0; i < segs; ++i) {
                std::vector<P2> mid{v[i]}; std::vector<double> at{0};
                Bulge(v[i], v[(i + 1) % n], bulge[i], [&](P2 q, double k) { mid.push_back(q); at.push_back(k); });
                std::vector<P3> left, right;
                for (size_t j = 0; j < mid.size(); ++j) {
                    const P2 a = mid[j ? j - 1 : 0], b = mid[j + 1 < mid.size() ? j + 1 : j];
                    const double l = std::hypot(b.x - a.x, b.y - a.y), w = (w0[i] + (w1[i] - w0[i]) * at[j]) / 2;
                    if (l <= 0) continue;
                    const P2 s{-(b.y - a.y) / l * w, (b.x - a.x) / l * w};
                    left.push_back(f.Dir({mid[j].x + s.x, mid[j].y + s.y, z})); right.push_back(f.Dir({mid[j].x - s.x, mid[j].y - s.y, z}));
                }
                if (w0[i] <= 0 && w1[i] <= 0) { std::vector<P3> line; for (auto& q : mid) line.push_back(f.Dir({q.x, q.y, z})); Line(block, p, line); continue; }
                left.insert(left.end(), right.rbegin(), right.rend());
                Area(block, p, left);
            }
            return;
        }
        std::vector<P3> out{f.Dir({v[0].x, v[0].y, z})};
        for (size_t i = 0; i < segs; ++i) Bulge(v[i], v[(i + 1) % n], bulge[i], [&](P2 q, double) { out.push_back(f.Dir({q.x, q.y, z})); });
        if (closed && out.size() > 2) out.pop_back();
        p.width = most;
        Line(block, p, out, closed && out.size() > 2);
    }

    void Vertex() {
        const int flags = int(Get(t_, 70));
        if ((flags & 128) && !(flags & 64)) {
            poly_.faces.push_back({int(Get(t_, 71)), int(Get(t_, 72)), int(Get(t_, 73)), int(Get(t_, 74))});
            return;
        }
        if (poly_.p.size() > 4'000'000) return;
        poly_.p.push_back(Pt(t_, 10));
        poly_.bulge.push_back(Get(t_, 42));
        poly_.w0.push_back(Get(t_, 40, -1)); poly_.w1.push_back(Get(t_, 41, -1));
        poly_.skip.push_back((flags & 16) != 0);   // a control point of a smoothed line, not on it
    }
    void ClosePoly(int block, int paper) {
        if (!poly_.on) return;
        poly_.on = false;
        const Tags& t = poly_.head;
        Count("POLYLINE");
        Part p; bool hidden = false;
        p.look = LookOf(t, &p.handle, hidden);
        if (hidden) return;
        const int b = Target(t, block, paper), flags = int(Get(t, 70));
        auto& v = poly_.p;
        if (flags & 64) {
            for (auto& f : poly_.faces) {
                std::vector<P3> run;
                std::vector<std::pair<int, bool>> c;
                for (int x : f) if (x && size_t(std::abs(x)) <= v.size()) c.push_back({std::abs(x) - 1, x > 0});
                for (size_t i = 0; i < c.size(); ++i) {   // each side that is not marked as hidden
                    if (run.empty()) run.push_back(v[size_t(c[i].first)]);
                    if (c[i].second) run.push_back(v[size_t(c[(i + 1) % c.size()].first)]);
                    else { Line(b, p, run); run.clear(); }
                }
                Line(b, p, run);
            }
            return;
        }
        if (flags & 16) {
            const int m = int(Get(t, 71)), n = int(Get(t, 72));
            int mm = m, nn = n;
            std::vector<P3> q;
            if (Get(t, 75) != 0) { for (size_t i = 0; i < v.size(); ++i) if (!poly_.skip[i]) q.push_back(v[i]); mm = int(Get(t, 73)); nn = int(Get(t, 74)); }
            if (q.empty() || size_t(mm) * size_t(std::max(nn, 0)) > q.size()) { q = v; mm = m; nn = n; }
            if (mm < 1 || nn < 1 || uint64_t(mm) * uint64_t(nn) > q.size()) return;
            for (int i = 0; i < mm; ++i) { std::vector<P3> l; for (int j = 0; j < nn; ++j) l.push_back(q[size_t(i) * size_t(nn) + size_t(j)]); Line(b, p, l, flags & 32); }
            for (int j = 0; j < nn; ++j) { std::vector<P3> l; for (int i = 0; i < mm; ++i) l.push_back(q[size_t(i) * size_t(nn) + size_t(j)]); Line(b, p, l, flags & 1); }
            return;
        }
        std::vector<P3> q; std::vector<double> bu, w0, w1;
        const double d0 = Get(t, 40), d1 = Get(t, 41);
        for (size_t i = 0; i < v.size(); ++i) {
            if (poly_.skip[i]) continue;
            q.push_back(v[i]); bu.push_back(poly_.bulge[i]);
            w0.push_back(poly_.w0[i] < 0 ? d0 : poly_.w0[i]); w1.push_back(poly_.w1[i] < 0 ? d1 : poly_.w1[i]);
        }
        if (flags & 8) { Line(b, p, q, (flags & 1) && q.size() > 2); return; }
        std::vector<P2> flat;
        for (auto& x : q) flat.push_back({x.x, x.y});
        Path(b, p, FlatFrame(Pt(t, 210, {0, 0, 1})), Pt(t, 10).z, flat, bu, w0, w1, flags & 1);
    }

    void Count(const std::string& n) { ++d.kinds[n]; }
    void Missing(const std::string& n) { ++d.missing[n]; }

    void Entity(int b) {
        const Tags& t = t_;
        const std::string& n = name_;
        Count(n);
        Part p; bool hidden = false;
        p.look = LookOf(t, &p.handle, hidden);
        if (hidden && n != "VIEWPORT") return;
        const P3 normal = Pt(t, 210, {0, 0, 1});
        const Frame f = FlatFrame(normal);

        if (n == "LINE" || n == "3DLINE") Line(b, p, {Pt(t, 10), Pt(t, 11)});
        else if (n == "POINT") { p.kind = Kind::Dot; p.at = Points({Pt(t, 10)}); p.n = 1; Add(b, p); }
        else if (n == "CIRCLE" || n == "ARC") {
            const double r = std::abs(Get(t, 40));
            if (r <= 0) return;
            const bool arc = n == "ARC";
            const double a0 = arc ? Get(t, 50) * kDeg : 0, a1 = arc ? Get(t, 51) * kDeg : 2 * kPi;
            Arc(b, p, f.Dir(Pt(t, 10)), f.x * r, f.y * r, a0, a1);
        } else if (n == "ELLIPSE") {
            const P3 u = Pt(t, 11);
            const double k = Get(t, 40, 1);
            const P3 v = Cross(Unit(normal), u) * k;
            if (Len(u) > 0) Arc(b, p, Pt(t, 10), u, v, Get(t, 41, 0), Get(t, 42, 2 * kPi));
        } else if (n == "LWPOLYLINE") {
            std::vector<P2> v; std::vector<double> bu, w0, w1;
            const double all = Get(t, 43);
            for (auto& x : t) switch (x.c) {
                case 10: v.push_back({x.Num(), 0}); bu.push_back(0); w0.push_back(all); w1.push_back(all); break;
                case 20: if (!v.empty()) v.back().y = x.Num(); break;
                case 40: if (!v.empty()) w0.back() = x.Num(); break;
                case 41: if (!v.empty()) w1.back() = x.Num(); break;
                case 42: if (!v.empty()) bu.back() = x.Num(); break;
            }
            Path(b, p, f, Get(t, 38), v, bu, w0, w1, int(Get(t, 70)) & 1);
        } else if (n == "SPLINE" || n == "HELIX") Curve(b, p);
        else if (n == "SOLID" || n == "TRACE") {
            P3 a = Pt(t, 10), c = Pt(t, 11), e = Pt(t, 12), g = Pt(t, 13, Pt(t, 12));
            Area(b, p, {f.Dir(a), f.Dir(c), f.Dir(g), f.Dir(e)});
        } else if (n == "3DFACE") {
            const P3 q[4] = {Pt(t, 10), Pt(t, 11), Pt(t, 12), Pt(t, 13, Pt(t, 12))};
            const int off = int(Get(t, 70));
            std::vector<P3> run;
            for (int i = 0; i < 4; ++i) {
                if (off & (1 << i)) { Line(b, p, run); run.clear(); continue; }
                if (run.empty()) run.push_back(q[i]);
                run.push_back(q[(i + 1) % 4]);
            }
            Line(b, p, run);
        } else if (n == "TEXT" || n == "ATTRIB" || n == "ATTDEF") {
            if (n != "TEXT" && (int(Get(t, 70)) & 1)) return;
            if (n == "ATTDEF" && b != 0) return;      // a form that each use of the block fills in
            OneLine(b, p, f, n == "ATTDEF" ? 2 : 1);
        } else if (n == "MTEXT") Several(b, p, normal);
        else if (n == "INSERT") {
            InsertDef i;
            i.block = BlockOf(Str(t, 2));
            const double a = Get(t, 50) * kDeg;
            auto one = [](double v) { return v == 0 ? 1. : v; };
            const Frame local{P3{std::cos(a), std::sin(a), 0} * one(Get(t, 41, 1)), P3{-std::sin(a), std::cos(a), 0} * one(Get(t, 42, 1)), P3{0, 0, 1} * one(Get(t, 43, 1)), Pt(t, 10)};
            i.frame = f.Of(local);
            i.cols = std::clamp(int(Get(t, 70, 1)), 1, 32767); i.rows = std::clamp(int(Get(t, 71, 1)), 1, 32767);
            i.dx = Get(t, 44); i.dy = Get(t, 45);
            // The distance between copies is not scaled with the block.
            i.dx /= one(Get(t, 41, 1)); i.dy /= one(Get(t, 42, 1));
            Put(b, p, i);
        } else if (n == "DIMENSION" || n == "ARC_DIMENSION" || n == "LARGE_RADIAL_DIMENSION") {
            if (const auto s = Str(t, 2); !s.empty()) { InsertDef i; i.whole = true; i.block = BlockOf(s); i.frame.o = Pt(t, 12); Put(b, p, i); }
            else Measured(b, p, f);
        } else if (n == "ACAD_TABLE") {
            if (const auto s = Str(t, 2); !s.empty()) { InsertDef i; i.whole = true; i.block = BlockOf(s); i.frame.o = Pt(t, 10); Put(b, p, i); }
            else Missing(n);
        } else if (n == "HATCH" || n == "MPOLYGON") Hatch(b, p, f);
        else if (n == "LEADER") {
            std::vector<P3> v;
            for (auto& x : t) switch (x.c) { case 10: v.push_back({x.Num()}); break; case 20: if (!v.empty()) v.back().y = x.Num(); break; case 30: if (!v.empty()) v.back().z = x.Num(); break; }
            Line(b, p, v);
            if (int(Get(t, 71, 1)) && v.size() > 1) Arrow(b, p, v[0], v[1], normal, std::max(Get(t, 40), Len(v[1] - v[0]) * 0.12));
        } else if (n == "MULTILEADER" || n == "MLEADER") Pointer(b, p);
        else if (n == "MLINE") Lines(b, p);
        else if (n == "RAY" || n == "XLINE") {
            p.kind = Kind::Ray; p.at = uint32_t(d.rays.size());
            d.rays.push_back({Pt(t, 10), Unit(Pt(t, 11), {1, 0, 0}), n == "XLINE"});
            Add(b, p);
        } else if (n == "WIPEOUT" || n == "IMAGE") Picture(b, p, n == "WIPEOUT");
        else if (n == "MESH") Mesh(b, p);
        else if (n == "VIEWPORT") Port(b, p);
        else if (n == "TOLERANCE") {
            TextDef x; x.block = true; x.v = 2; x.h = 0; x.at = Pt(t, 10); x.x = Unit(Pt(t, 11, {1, 0, 0}), {1, 0, 0}); x.y = Cross(Unit(normal), x.x);
            x.height = dimText_ * dimScale_; x.font = L"Arial";
            std::wstring s = Text(Str(t, 1)), one;
            for (size_t i = 0; i < s.size(); ++i) if (s.compare(i, 3, L"%%v") == 0) { while (s.compare(i, 3, L"%%v") == 0) i += 3; --i; if (i + 1 < s.size()) one += L" | "; } else one += s[i];
            s = std::move(one);
            Rich(s, x);
            Say(b, p, std::move(x));
        } else if (n == "ACAD_PROXY_ENTITY" || n == "3DSOLID" || n == "BODY" || n == "REGION" || n == "SURFACE" || n.ends_with("SURFACE") || n == "SHAPE" || n == "OLE2FRAME" || n == "OLEFRAME" || n == "PDFUNDERLAY" ||
                   n == "DWFUNDERLAY" || n == "DGNUNDERLAY" || n == "POINTCLOUD" || n == "POINTCLOUDEX" || n == "SECTION" || n == "GEOPOSITIONMARKER") Missing(n);
        else if (n != "LIGHT" && n != "SUN" && n != "CAMERA" && n != "ENDSEC" && n != "ENDBLK") Missing(n);
    }
    void Put(int b, Part p, const InsertDef& i) { p.kind = Kind::Insert; p.at = uint32_t(d.inserts.size()); d.inserts.push_back(i); Add(b, p); }
    void Say(int b, Part p, TextDef&& x) {
        if (x.s.empty() || !(x.height > 0) || x.s.size() > 200'000) return;
        p.kind = Kind::Text; p.at = uint32_t(d.texts.size());
        d.texts.push_back(std::move(x));
        Add(b, p);
    }
    // A dimension without the block that holds its picture: the plain form of it.
    void Measured(int b, Part p, const Frame& f) {
        const Tags& t = t_;
        const int kind = int(Get(t, 70)) & 7;
        const P3 z = f.z, end = Pt(t, 10);
        const double size = dimText_ * dimScale_, arrow = dimArrow_ * dimScale_;
        P3 from, to;
        double value = 0;
        if (kind == 0 || kind == 1) {
            const P3 a = Pt(t, 13), c = Pt(t, 14);
            const double turn = Get(t, 50) * kDeg;
            const P3 u = kind == 1 ? Unit(c - a, f.x) : f.Dir({std::cos(turn), std::sin(turn), 0});
            from = a + Cross(z, u) * Dot(end - a, Cross(z, u)); to = c + Cross(z, u) * Dot(end - c, Cross(z, u));
            value = std::abs(Dot(c - a, u));
            Line(b, p, {a, from}); Line(b, p, {c, to});
        } else if (kind == 3 || kind == 4) { from = kind == 3 ? Pt(t, 15) : end; to = kind == 3 ? end : Pt(t, 15); value = Len(to - from); }
        else { Missing(name_); return; }
        if (!(Len(to - from) > 0)) return;
        const P3 u = Unit(to - from);
        Line(b, p, {from, to});
        if (kind != 4) Arrow(b, p, from, to, z, arrow);
        Arrow(b, p, to, from, z, arrow);
        std::wstring s = Text(Str(t, 1));
        if (Has(t, 42) && Get(t, 42) > 0) value = Get(t, 42);
        wchar_t num[64];
        swprintf_s(num, L"%.4g", value);
        const std::wstring own = std::wstring(kind == 3 ? L"\u2300" : kind == 4 ? L"R" : L"") + num;
        if (s.empty()) s = own; else if (const size_t at = s.find(L"<>"); at != s.npos) s.replace(at, 2, own);
        if (s == L" ") return;
        TextDef x;
        x.block = true; x.h = 1; x.v = 2; x.height = size; x.font = L"Arial";
        x.x = Dot(u, f.x) < -1e-9 || (std::abs(Dot(u, f.x)) < 1e-9 && Dot(u, f.y) < 0) ? u * -1 : u;
        x.y = Cross(z, x.x);
        x.at = Has(t, 11) ? f.Dir(Pt(t, 11)) : (from + to) * 0.5 + x.y * size;
        Rich(s, x);
        Say(b, p, std::move(x));
    }
    void Arrow(int b, Part p, P3 tip, P3 next, P3 normal, double size) {
        const P3 a = Unit(next - tip, {1, 0, 0}), s = Unit(Cross(Unit(normal), a), {0, 1, 0});
        const P3 end = tip + a * size;
        Area(b, p, {tip, end + s * (size / 6), end - s * (size / 6)});
    }

    // ---- text
    static void Marks(std::wstring s, TextDef& x) {   // %%c and friends
        std::wstring r; uint8_t set = 0; uint32_t from = 0;
        auto close = [&] { if (set && r.size() > from) x.spans.push_back({from, uint32_t(r.size()) - from, L"", 1, -1, uint8_t(set | x.set)}); from = uint32_t(r.size()); };
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == L'%' && i + 2 < s.size() && s[i + 1] == L'%') {
                const wchar_t c = towlower(s[i + 2]);
                if (c == L'c' || c == L'd' || c == L'p' || c == L'%') { r += c == L'c' ? L'\u2300' : c == L'd' ? L'\u00B0' : c == L'p' ? L'\u00B1' : L'%'; i += 2; continue; }
                if (c == L'u' || c == L'o' || c == L'k') { close(); set ^= c == L'u' ? kUnder : c == L'o' ? kOver : kStrike; i += 2; continue; }
                if (i + 4 < s.size() && iswdigit(s[i + 2]) && iswdigit(s[i + 3]) && iswdigit(s[i + 4])) {
                    const int v = _wtoi(s.substr(i + 2, 3).c_str());
                    r += v == 127 ? L'\u00B0' : v == 128 ? L'\u00B1' : v == 129 ? L'\u2300' : wchar_t(v < 32 ? 32 : v);
                    i += 4; continue;
                }
            }
            if (s[i] == L'^' && i + 1 < s.size()) { const wchar_t c = s[++i]; r += c == L' ' ? L'^' : L' '; continue; }
            r += s[i] < 32 ? L' ' : s[i];
        }
        close();
        x.s = std::move(r);
    }
    void OneLine(int b, Part p, const Frame& f, int code) {
        const Tags& t = t_;
        TextDef x;
        const Style& st = StyleOf(Tag{0, Str(t, 7)}.Str());
        x.font = st.font; x.set = st.set;
        x.height = std::abs(Get(t, 40, 1));
        x.widen = Get(t, 41, st.widen);
        if (!(x.widen > 0.01 && x.widen < 100)) x.widen = 1;
        x.slant = std::clamp(Get(t, 51, st.slant), -85., 85.);
        const double a = Get(t, 50) * kDeg;
        const int mirror = int(Get(t, 71));
        x.x = f.Dir(P3{std::cos(a), std::sin(a), 0} * (mirror & 2 ? -1. : 1.)); x.y = f.Dir(P3{-std::sin(a), std::cos(a), 0} * (mirror & 4 ? -1. : 1.));
        x.h = uint8_t(std::clamp(int(Get(t, 72)), 0, 5));
        x.v = uint8_t(std::clamp(int(Get(t, name_ == "TEXT" ? 73 : 74)), 0, 3));
        const P3 at = Pt(t, 10), to = Pt(t, 11, at);
        x.at = f.Dir(at); x.to = f.Dir(to);
        if ((x.h || x.v) && x.h != 3 && x.h != 5 && Has(t, 11)) x.at = x.to;
        if ((x.h == 3 || x.h == 5) && Len(to - at) > 0) { const P3 u = Unit(to - at); x.x = f.Dir(u); x.y = f.Dir({-u.y, u.x, 0}); }
        Marks(Text(Str(t, code)), x);
        Say(b, p, std::move(x));
    }

    static wchar_t Sign(wchar_t c) {   // the font of tolerance signs
        static const wchar_t k[] = L"\u2220\u22A5\u23E5\u2313\u25CB\u2225\u232D\u2197\u232F\u2316\u2312\u24C1\u24C2\u2300\u25A1\u24C5q\u25CE\u24C8\u2330\u23E4\u2335\u2334\u21A7y\u2332";
        return c >= L'a' && c <= L'z' ? k[c - L'a'] : c;
    }
    // The marks inside a text of several lines.
    void Rich(const std::wstring& s, TextDef& x) const {
        struct Now { std::wstring font; float scale = 1; int colour = -1; uint8_t set = 0; bool signs = false; bool operator==(const Now&) const = default; };
        const Now plain{L"", 1, -1, x.set, false};
        Now now = plain, last = plain;
        std::vector<Now> keep;
        std::wstring r;
        uint32_t from = 0;
        auto change = [&] {
            if (now == last) return;
            if (!(last == plain) && r.size() > from) x.spans.push_back({from, uint32_t(r.size()) - from, last.font, last.scale, last.colour, last.set});
            from = uint32_t(r.size()); last = now;
        };
        for (size_t i = 0; i < s.size(); ++i) {
            const wchar_t c = s[i];
            const bool signs = now.signs && c != L'\\' && c != L'{' && c != L'}' && c != L'%' && c != L'^';
            auto arg = [&] { const size_t e = s.find(L';', i + 1); std::wstring a = s.substr(i + 1, e == s.npos ? s.npos : e - i - 1); i = e == s.npos ? s.size() : e; return a; };
            auto num = [&] {   // a number. The semicolon after it can be missing
                std::wstring a;
                while (i + 1 < s.size() && a.size() < 32 && (iswdigit(s[i + 1]) || s[i + 1] == L'.' || s[i + 1] == L'-' || s[i + 1] == L'+')) a += s[++i];
                if (i + 1 < s.size() && (s[i + 1] == L'x' || s[i + 1] == L'X') && s[i] != L'\\') a += s[++i];
                if (i + 1 < s.size() && s[i + 1] == L';') ++i;
                return a;
            };
            if (c == L'{') { if (keep.size() < 64) keep.push_back(now); continue; }
            if (c == L'}') { if (!keep.empty()) { now = keep.back(); keep.pop_back(); change(); } continue; }
            if (c == L'^' && i + 1 < s.size()) { const wchar_t e = s[++i]; r += e == L'I' ? L'\t' : e == L'J' ? L'\n' : e == L' ' ? L'^' : L' '; continue; }
            if (c == L'%' && i + 2 < s.size() && s[i + 1] == L'%') {
                const wchar_t e = towlower(s[i + 2]);
                if (e == L'c' || e == L'd' || e == L'p') { r += e == L'c' ? L'\u2300' : e == L'd' ? L'\u00B0' : L'\u00B1'; i += 2; continue; }
            }
            if (signs && c > 32 && c < 128) { r += Sign(c); continue; }
            if (c != L'\\' || i + 1 >= s.size()) { if (c >= 32) r += c; continue; }
            const wchar_t e = s[++i];
            switch (e) {
            case L'N': r += L'\n'; x.breaks.push_back(uint32_t(r.size())); break;
            case L'P': case L'X': r += L'\n'; break;
            case L'~': r += L'\u00A0'; break;
            case L'\\': case L'{': case L'}': r += e; break;
            case L'L': now.set |= kUnder; change(); break;
            case L'l': now.set &= uint8_t(~kUnder); change(); break;
            case L'O': now.set |= kOver; change(); break;
            case L'o': now.set &= uint8_t(~kOver); change(); break;
            case L'K': now.set |= kStrike; change(); break;
            case L'k': now.set &= uint8_t(~kStrike); change(); break;
            case L'f': case L'F': {
                std::wstring a = arg();
                const size_t bar = a.find(L'|');
                now.font = a.substr(0, bar);
                now.signs = ToLower(now.font).rfind(L"gdt", 0) == 0;
                now.set &= uint8_t(~(kBold | kItalic));
                if (a.find(L"|b1") != a.npos) now.set |= kBold;
                if (a.find(L"|i1") != a.npos) now.set |= kItalic;
                if (now.font.find(L'.') != now.font.npos || e == L'F') { Style st; FontOf(now.font, st); now.font = st.font; now.set |= st.set; }
                else now.set |= FontMarks(now.font);
                change();
                break;
            }
            case L'H': {
                const std::wstring a = num();
                const double v = _wtof(a.c_str());
                if (v > 0) now.scale = float(std::clamp(a.back() == L'x' || a.back() == L'X' ? now.scale * v : v / x.height, 0.01, 100.));
                change();
                break;
            }
            case L'C': { const int v = _wtoi(num().c_str()); now.colour = v >= 1 && v <= 255 ? v : -1; change(); break; }
            case L'c': { const int v = _wtoi(num().c_str()); now.colour = kRgb | (v & 0xFF) << 16 | (v & 0xFF00) | (v >> 16 & 0xFF); change(); break; }
            case L'W': case L'Q': case L'T': case L'A': num(); break;
            case L'p': {
                const std::wstring a = arg();
                if (const size_t q = a.find(L'q'); q != a.npos && q + 1 < a.size() && r.empty()) {
                    x.lines = int8_t(a[q + 1] == L'c' ? 1 : a[q + 1] == L'r' ? 2 : a[q + 1] == L'l' ? 0 : -1);
                }
                break;
            }
            case L'S': {
                std::wstring a = arg();
                std::wstring u;
                for (size_t k = 0; k < a.size(); ++k) {
                    if (a[k] == L'\\' && k + 1 < a.size()) { u += a[++k]; continue; }
                    if (a[k] == L'^') { u += u.empty() ? L"" : L" "; if (k + 1 < a.size() && a[k + 1] == L' ') ++k; continue; }
                    u += a[k] == L'#' ? L'/' : a[k];
                }
                if (!r.empty() && iswdigit(r.back()) && !u.empty() && iswdigit(u[0])) r += L' ';
                now.scale *= 0.8f; change(); r += u; now.scale /= 0.8f; change();
                break;
            }
            default: r += L'\\'; r += e;
            }
        }
        now = plain; change();
        x.s = std::move(r);
    }
    void Several(int b, Part p, P3 normal) {
        const Tags& t = t_;
        TextDef x;
        x.block = true;
        const Style& st = StyleOf(Tag{0, Str(t, 7)}.Str());
        x.font = st.font; x.set = st.set; x.widen = st.widen; x.slant = st.slant;
        x.height = std::abs(Get(t, 40, 1));
        x.wrap = std::max(0., Get(t, 41));
        x.spacing = std::clamp(Get(t, 44, 1), 0.25, 4.);
        const int a = std::clamp(int(Get(t, 71, 1)), 1, 9) - 1;
        x.h = uint8_t(a % 3); x.v = uint8_t(3 - a / 3);
        x.at = Pt(t, 10);
        if (Has(t, 11)) x.x = Unit(Pt(t, 11), {1, 0, 0});
        else { const double r = Get(t, 50) * kDeg; x.x = {std::cos(r), std::sin(r), 0}; }
        x.y = Unit(Cross(Unit(normal), x.x), {0, 1, 0});
        if (const int back = int(Get(t, 90)); back & 3) x.back = back & 2 ? 0 : std::clamp(int(Get(t, 63)), 0, 255);
        if (int(Get(inner_, 71)) && Get(inner_, 44) > 0) {   // columns
            const double w = Get(inner_, 44), all = Get(inner_, 42);
            x.gap = Get(inner_, 45);
            x.columns = int(Get(inner_, 72));
            for (auto& q : inner_) if (q.c == 46 && x.talls.size() < 100) x.talls.push_back(q.Num());
            if (x.columns <= 0) x.columns = x.talls.empty() ? w + x.gap > 0 ? int(std::lround((all + x.gap) / (w + x.gap))) : 1 : int(x.talls.size());
            x.columns = std::clamp(x.columns, 1, 100);
            x.tall = Get(inner_, 41);
            x.wrap = w;
        }
        std::string s;
        for (auto& q : t) if (q.c == 3) s += q.s;
        s += Str(t, 1);
        Rich(Text(s), x);
        Say(b, p, std::move(x));
    }

    // ---- curves
    static P3 At(const std::vector<P3>& c, const std::vector<double>& w, const std::vector<double>& k, int deg, size_t span, double u) {
        double q[16][4];
        for (int j = 0; j <= deg; ++j) {
            const size_t i = span - size_t(deg) + size_t(j);
            const double ww = w.empty() ? 1 : w[i];
            q[j][0] = c[i].x * ww; q[j][1] = c[i].y * ww; q[j][2] = c[i].z * ww; q[j][3] = ww;
        }
        for (int r = 1; r <= deg; ++r)
            for (int j = deg; j >= r; --j) {
                const size_t i = span - size_t(deg) + size_t(j);
                const double den = k[i + size_t(deg - r) + 1] - k[i], a = den > 0 ? (u - k[i]) / den : 0;
                for (int m = 0; m < 4; ++m) q[j][m] = (1 - a) * q[j - 1][m] + a * q[j][m];
            }
        const double ww = q[deg][3] != 0 ? q[deg][3] : 1;
        return {q[deg][0] / ww, q[deg][1] / ww, q[deg][2] / ww};
    }
    static std::vector<P3> Nurbs(const std::vector<P3>& c, const std::vector<double>& w, const std::vector<double>& k, int deg) {
        std::vector<P3> out;
        if (deg < 1 || deg > 15 || c.size() < size_t(deg) + 1 || k.size() < c.size() + size_t(deg) + 1 || (!w.empty() && w.size() != c.size())) return c;
        for (size_t i = 1; i < k.size(); ++i) if (k[i] < k[i - 1]) return c;
        const int steps = deg == 1 ? 1 : c.size() > 2000 ? 6 : c.size() > 200 ? 10 : 24;
        for (size_t s = size_t(deg); s < c.size(); ++s) {
            if (!(k[s + 1] > k[s])) continue;
            if (out.empty()) out.push_back(At(c, w, k, deg, s, k[s]));
            for (int i = 1; i <= steps; ++i) out.push_back(At(c, w, k, deg, s, k[s] + (k[s + 1] - k[s]) * i / steps));
        }
        return out.empty() ? c : out;
    }
    static std::vector<P3> Through(const std::vector<P3>& f) {   // a smooth line through the points, when the file has only those
        if (f.size() < 3) return f;
        std::vector<P3> out{f[0]};
        for (size_t i = 0; i + 1 < f.size(); ++i) {
            const P3 a = f[i ? i - 1 : 0], b = f[i], c = f[i + 1], e = f[i + 2 < f.size() ? i + 2 : i + 1];
            const double l = Len(c - b), l0 = std::max(Len(b - a), 1e-9), l1 = std::max(Len(e - c), 1e-9);
            const P3 m0 = i ? (c - a) * (l / (l + l0)) : c - b, m1 = i + 2 < f.size() ? (e - b) * (l / (l + l1)) : c - b;
            for (int j = 1; j <= 16; ++j) {
                const double u = j / 16., u2 = u * u, u3 = u2 * u;
                out.push_back(b * (2 * u3 - 3 * u2 + 1) + m0 * (u3 - 2 * u2 + u) + c * (3 * u2 - 2 * u3) + m1 * (u3 - u2));
            }
        }
        return out;
    }
    void Curve(int b, const Part& p) {
        std::vector<P3> c, f; std::vector<double> w, k; int deg = 3, flags = 0;
        bool at = name_ == "SPLINE";
        for (auto& x : t_) {
            if (x.c == 100) { at = x.Str() == "AcDbSpline"; continue; }
            if (!at) continue;
            switch (x.c) {
            case 70: flags = x.Int(); break;
            case 71: deg = x.Int(); break;
            case 40: k.push_back(x.Num()); break;
            case 41: w.push_back(x.Num()); break;
            case 10: c.push_back({x.Num()}); break;
            case 20: if (!c.empty()) c.back().y = x.Num(); break;
            case 30: if (!c.empty()) c.back().z = x.Num(); break;
            case 11: f.push_back({x.Num()}); break;
            case 21: if (!f.empty()) f.back().y = x.Num(); break;
            case 31: if (!f.empty()) f.back().z = x.Num(); break;
            }
        }
        if (c.size() >= 2) { auto q = Nurbs(c, w, k, deg); Line(b, p, q, false); }
        else { if ((flags & 1) && f.size() > 2 && Len(f.front() - f.back()) > 0) f.push_back(f.front()); Line(b, p, Through(f)); }
    }

    // ---- hatches
    void Hatch(int b, Part p, const Frame& f) {
        const Tags& t = t_;
        HatchDef h;
        h.frame = f;
        size_t i = 0;
        double z = 0;
        bool solid = false;
        for (; i < t.size() && t[i].c != 91; ++i) { if (t[i].c == 30) z = t[i].Num(); else if (t[i].c == 70) solid = t[i].Int() == 1; }
        h.frame.o = f.Dir({0, 0, z});
        if (i >= t.size()) return;
        const int count = std::clamp(t[i].Int(), 0, 200'000);
        ++i;
        struct Loop { std::vector<P2> v; int flags; };
        std::vector<Loop> loops;
        size_t total = 0;
        auto next = [&](int c, double& v) { if (i < t.size() && t[i].c == c) { v = t[i++].Num(); return true; } return false; };
        auto pair = [&](int c, P2& q) { return next(c, q.x) && next(c + 10, q.y); };
        for (int l = 0; l < count && i < t.size() && !(stop && stop()); ++l) {
            while (i < t.size() && t[i].c != 92 && t[i].c != 75) ++i;
            if (i >= t.size() || t[i].c != 92) break;
            Loop loop{{}, t[i++].Int()};
            double v = 0;
            if (loop.flags & 2) {
                double bulged = 0, closed = 1, n = 0;
                while (next(72, bulged) || next(73, closed) || next(93, n)) {}
                std::vector<P2> q; std::vector<double> bu; P2 a;
                while (pair(10, a)) { q.push_back(a); double x = 0; next(42, x); bu.push_back(x); }
                for (size_t j = 0; j < q.size(); ++j) { if (!j) loop.v.push_back(q[0]); Bulge(q[j], q[(j + 1) % q.size()], bu[j], [&](P2 e, double) { loop.v.push_back(e); }); }
            } else {
                double n = 0;
                next(93, n);
                while (i < t.size() && t[i].c == 72) {
                    const int kind = t[i++].Int();
                    std::vector<P2> e;
                    if (kind == 1) { P2 a, c; if (!pair(10, a) || !pair(11, c)) break; e = {a, c}; }
                    else if (kind == 2 || kind == 3) {
                        P2 c, m; double r = 0, a0 = 0, a1 = 360, ccw = 1;
                        if (!pair(10, c)) break;
                        if (kind == 3 && !pair(11, m)) break;
                        next(40, r); next(50, a0); next(51, a1); next(73, ccw);
                        P2 u{r, 0}, w{0, r};
                        if (kind == 3) { u = m; w = {-m.y * r, m.x * r}; }
                        a0 *= kDeg; a1 *= kDeg;
                        double turn = a1 - a0;
                        if (std::abs(turn) < 1e-9) turn = 2 * kPi;
                        while (turn < 0) turn += 2 * kPi;
                        turn = std::min(turn, 2 * kPi);
                        const int s = std::clamp(int(std::ceil(turn / 0.05)), 2, 128);
                        for (int j = 0; j <= s; ++j) { const double a = (a0 + turn * j / s) * (ccw ? 1 : -1); e.push_back({c.x + u.x * std::cos(a) + w.x * std::sin(a), c.y + u.y * std::cos(a) + w.y * std::sin(a)}); }
                    } else if (kind == 4) {
                        double deg = 3, rational = 0, periodic = 0, nk = 0, nc = 0;
                        next(94, deg); next(73, rational); next(74, periodic); next(95, nk); next(96, nc);
                        std::vector<double> k, w; std::vector<P3> c, fit; P2 a;
                        while (next(40, v)) k.push_back(v);
                        while (pair(10, a)) { c.push_back({a.x, a.y}); if (next(42, v)) w.push_back(v); }
                        if (next(97, v)) while (pair(11, a)) fit.push_back({a.x, a.y});
                        pair(12, a); pair(13, a);
                        for (auto& q : c.size() > 1 ? Nurbs(c, w, k, int(deg)) : Through(fit)) e.push_back({q.x, q.y});
                    } else break;
                    if (e.empty()) continue;
                    if (!loop.v.empty()) {   // some programs write a side back to front
                        const P2 z0 = loop.v.back();
                        auto away = [&](P2 q) { return std::hypot(q.x - z0.x, q.y - z0.y); };
                        if (away(e.back()) < away(e.front()) * 1e-3) std::reverse(e.begin(), e.end());
                        else if (total == 0 && loop.v.size() == 2 && away(e.front()) > 0 && away(e.back()) > 0) {
                            const P2 s = loop.v.front();
                            const double near0 = std::min(std::hypot(e.front().x - s.x, e.front().y - s.y), std::hypot(e.back().x - s.x, e.back().y - s.y));
                            if (near0 < 1e-3 * std::min(away(e.front()), away(e.back()))) { std::reverse(loop.v.begin(), loop.v.end()); if (std::hypot(e.back().x - s.x, e.back().y - s.y) < std::hypot(e.front().x - s.x, e.front().y - s.y)) std::reverse(e.begin(), e.end()); }
                        }
                    }
                    loop.v.insert(loop.v.end(), e.begin(), e.end());
                }
            }
            total += loop.v.size();
            if (total > 4'000'000) break;
            if (loop.v.size() > 2) loops.push_back(std::move(loop));
        }
        int style = 0, fill = 0;
        double a = 0; bool gradient = false; std::vector<int> stops;
        while (i < t.size()) {
            const Tag& x = t[i++];
            if (x.c == 75) style = x.Int();
            else if (x.c == 53) {
                HatchLine l; l.angle = x.Num() * kDeg;
                double v = 0;
                next(43, l.base.x); next(44, l.base.y); next(45, l.step.x); next(46, l.step.y); next(79, v);
                while (next(49, v)) if (l.dash.size() < 64) l.dash.push_back(v);
                if (h.lines.size() < 256) h.lines.push_back(std::move(l));
            }
            else if (x.c == 450) gradient = x.Int() == 1;
            else if (x.c == 460) a = x.Num();
            else if (x.c == 63) fill = x.Int();
            else if (x.c == 421) stops.push_back(kRgb | (x.Int() & 0xFFFFFF));
        }
        if (solid || gradient) h.lines.clear();
        else if (h.lines.empty()) return;
        if (gradient && stops.size() >= 2) { h.gradient = true; h.from = stops.front(); h.to = stops.back(); h.angle = a; }
        const int want = style == 2 ? 1 : style == 1 ? 17 : 0;
        bool some = false;
        for (auto& l : loops) some |= (l.flags & want) != 0;
        h.loop = uint32_t(d.loops.size());
        for (auto& l : loops) {
            if (want && some && !(l.flags & want)) continue;
            d.loops.push_back({uint32_t(d.pts.size()), uint32_t(l.v.size())});
            for (auto& q : l.v) d.pts.push_back({q.x, q.y, 0});
            ++h.loops;
        }
        if (!h.loops) return;
        if (name_ == "MPOLYGON") {   // has an outline, and a colour of its own inside
            const uint32_t first = h.loop, n = h.loops;
            const Frame g = h.frame;
            for (uint32_t l = 0; l < n; ++l) {
                std::vector<P3> q;
                for (uint32_t j = 0; j < d.loops[first + l].n; ++j) q.push_back(g.At(d.pts[d.loops[first + l].at + j]));
                Line(b, p, q, true);
            }
            if (fill >= 1 && fill <= 255) p.look.colour = fill;
        }
        p.kind = Kind::Hatch; p.at = uint32_t(d.hatches.size());
        d.hatches.push_back(std::move(h));
        Add(b, p);
    }

    // ---- the rarer ones
    void Lines(int b, const Part& p) {
        const bool closed = int(Get(t_, 71)) & 2;
        std::vector<P3> v, m; std::vector<std::vector<double>> off;
        int want = 0;
        for (auto& x : t_) switch (x.c) {
            case 11: v.push_back({x.Num()}); m.push_back({}); off.emplace_back(); break;
            case 21: if (!v.empty()) v.back().y = x.Num(); break;
            case 31: if (!v.empty()) v.back().z = x.Num(); break;
            case 13: if (!m.empty()) m.back().x = x.Num(); break;
            case 23: if (!m.empty()) m.back().y = x.Num(); break;
            case 33: if (!m.empty()) m.back().z = x.Num(); break;
            case 74: want = x.Int(); if (!off.empty()) off.back().push_back(0); break;
            case 41: if (!off.empty() && want > 0 && !off.back().empty()) { off.back().back() = x.Num(); want = 0; } break;
        }
        size_t n = 0;
        for (auto& o : off) n = std::max(n, o.size());
        for (size_t e = 0; e < std::min<size_t>(n, 64); ++e) {
            std::vector<P3> l;
            for (size_t i = 0; i < v.size(); ++i) if (e < off[i].size()) l.push_back(v[i] + m[i] * off[i][e]);
            Line(b, p, l, closed && l.size() > 2);
        }
    }
    void Pointer(int b, Part p) {   // MULTILEADER: its lines and its text
        P3 normal{0, 0, 1};
        TextDef x; x.block = true; x.v = 3; x.height = 0;
        double arrow = 0;
        std::vector<P3> line; std::vector<std::vector<P3>> all; std::vector<P3> ends, legs; std::vector<double> legLen;
        std::string say; bool text = false;
        enum { Out, Context, Leader, InLine } in = Out;
        for (auto& q : t_) {
            const auto s = q.c >= 300 && q.c < 310 ? q.Str() : std::string_view{};
            if (q.c == 300 && s.starts_with("CONTEXT_DATA")) { in = Context; continue; }
            if (q.c == 302 && s.starts_with("LEADER{")) { in = Leader; ends.push_back({}); legs.push_back({}); legLen.push_back(0); continue; }
            if (q.c == 304 && s.starts_with("LEADER_LINE{")) { in = InLine; line.clear(); continue; }
            if (q.c == 305 && s == "}") { if (in == InLine) { all.push_back(line); if (!ends.empty()) all.back().push_back({1e300, double(ends.size() - 1)}); in = Leader; } continue; }
            if (q.c == 303 && s == "}") { in = Context; continue; }
            if (q.c == 301 && s == "}") { in = Out; continue; }
            const double v = q.Num();
            if (in == InLine) switch (q.c) { case 10: line.push_back({v}); break; case 20: if (!line.empty()) line.back().y = v; break; case 30: if (!line.empty()) line.back().z = v; break; }
            else if (in == Leader) switch (q.c) {
                case 10: ends.back().x = v; break; case 20: ends.back().y = v; break; case 30: ends.back().z = v; break;
                case 11: legs.back().x = v; break; case 21: legs.back().y = v; break; case 31: legs.back().z = v; break;
                case 40: legLen.back() = v; break;
            }
            else if (in == Context) switch (q.c) {
                case 41: x.height = v; break;
                case 140: arrow = v; break;
                case 290: text = v != 0; break;
                case 304: say = std::string(q.s); break;
                case 11: normal.x = v; break; case 21: normal.y = v; break; case 31: normal.z = v; break;
                case 340: if (const auto k = styleBy_.find(q.Hex()); k != styleBy_.end() && x.font.empty()) { const Style& st = StyleOf(k->second); x.font = st.font; x.set = st.set; x.widen = st.widen; } break;
                case 12: x.at.x = v; break; case 22: x.at.y = v; break; case 32: x.at.z = v; break;
                case 13: x.x.x = v; break; case 23: x.x.y = v; break; case 33: x.x.z = v; break;
                case 43: x.wrap = std::max(0., v); break;
                case 45: x.spacing = std::clamp(v, 0.25, 4.); break;
                case 171: x.h = uint8_t(std::clamp(int(v), 1, 3) - 1); break;
            }
        }
        for (auto& l : all) {
            if (l.empty()) continue;
            const size_t lead = l.back().x > 1e299 ? size_t(l.back().y) : ends.size();
            if (l.back().x > 1e299) l.pop_back();
            if (l.empty()) continue;
            if (lead < ends.size()) { l.push_back(ends[lead]); if (legLen[lead] > 0) l.push_back(ends[lead] + Unit(legs[lead], {1, 0, 0}) * legLen[lead]); }
            Line(b, p, l);
            if (l.size() > 1 && arrow > 0) Arrow(b, p, l[0], l[1], normal, arrow);
        }
        if (text && !say.empty() && x.height > 0) {
            x.x = Unit(x.x, {1, 0, 0}); x.y = Cross(Unit(normal), x.x);
            if (x.font.empty()) x.font = L"Arial";
            Rich(Text(say), x);
            Say(b, p, std::move(x));
        } else if (!text) Missing("MULTILEADER");
    }
    void Picture(int b, Part p, bool wipe) {
        const P3 o = Pt(t_, 10), u = Pt(t_, 11), v = Pt(t_, 12);
        const double w = Get(t_, 13), h = Get(t_, 23);
        std::vector<P2> c;
        for (auto& x : t_) { if (x.c == 14) c.push_back({x.Num()}); else if (x.c == 24 && !c.empty()) c.back().y = x.Num(); }
        if (c.size() == 2) c = {{c[0].x, c[0].y}, {c[1].x, c[0].y}, {c[1].x, c[1].y}, {c[0].x, c[1].y}};
        if (c.size() < 3) c = {{-.5, -.5}, {w - .5, -.5}, {w - .5, h - .5}, {-.5, h - .5}};
        std::vector<P3> q;
        for (auto& e : c) q.push_back(o + u * (e.x + .5) + v * (h - .5 - e.y));   // counted from the top left corner
        if (wipe) Area(b, p, q, Kind::Mask);
        else { Line(b, p, q, true); Missing("IMAGE"); }
    }
    void Mesh(int b, const Part& p) {
        std::vector<P3> v; std::vector<int> f; int part = 0;
        for (auto& x : t_) switch (x.c) {
            case 92: part = 1; break;
            case 93: part = 2; break;
            case 94: part = 3; break;
            case 95: part = 4; break;
            case 10: if (part == 1) v.push_back({x.Num()}); break;
            case 20: if (part == 1 && !v.empty()) v.back().y = x.Num(); break;
            case 30: if (part == 1 && !v.empty()) v.back().z = x.Num(); break;
            case 90: if (part == 2) f.push_back(x.Int()); break;
        }
        for (size_t i = 0; i < f.size();) {
            const int n = f[i++];
            if (n < 2 || size_t(n) > f.size() - i) break;
            std::vector<P3> l;
            for (int j = 0; j < n; ++j) if (const int k = f[i + size_t(j)]; k >= 0 && size_t(k) < v.size()) l.push_back(v[size_t(k)]);
            i += size_t(n);
            Line(b, p, l, l.size() > 2);
        }
    }
    void Port(int b, Part p) {
        if (b == 0) return;
        ViewDef v;
        int id = 0, status = 1, flags = 0;
        for (auto& x : t_) switch (x.c) {
            case 10: v.at.x = x.Num(); break; case 20: v.at.y = x.Num(); break;
            case 40: v.w = x.Num(); break; case 41: v.h = x.Num(); break;
            case 12: v.mid.x = x.Num(); break; case 22: v.mid.y = x.Num(); break;
            case 16: v.dir.x = x.Num(); break; case 26: v.dir.y = x.Num(); break; case 36: v.dir.z = x.Num(); break;
            case 17: v.target.x = x.Num(); break; case 27: v.target.y = x.Num(); break; case 37: v.target.z = x.Num(); break;
            case 45: v.tall = x.Num(); break;
            case 51: v.twist = x.Num() * kDeg; break;
            case 68: status = x.Int(); break;
            case 69: id = x.Int(); break;
            case 90: flags = x.Int(); break;
            case 331: case 341: if (const auto l = layerBy_.find(x.Hex()); l != layerBy_.end() && v.frozen.size() < 65000) v.frozen.push_back(l->second); break;
        }
        if (id == 1 || (status == 0 && Has(t_, 68)) || (flags & 0x20000) || !(v.w > 0) || !(v.h > 0) || !(v.tall > 0)) return;
        v.dir = Unit(v.dir);
        p.kind = Kind::View; p.at = uint32_t(d.views.size());
        d.views.push_back(std::move(v));
        Add(b, p);
    }

    void Objects() {
        if (!Take()) return;
        while (!end_) {
            if (next_.c != 0) { Take(); continue; }
            if (next_.Str() == "ENDSEC") return;
            if (!Whole()) return;
            if (name_ == "LAYOUT") {
                Space s; s.paper = true;
                bool in = false;
                for (auto& t : t_) {
                    if (t.c == 100) in = t.Str() == "AcDbLayout";
                    else if (!in) continue;
                    else if (t.c == 1) s.name = Text(t.Str());
                    else if (t.c == 71) s.tab = t.Int();
                    else if (t.c == 330) s.record = t.Hex();
                }
                const auto r = records_.find(s.record);
                if (r != records_.end() && r->second != "*MODEL_SPACE" && !s.name.empty() && d.spaces.size() < 1000) d.spaces.push_back(std::move(s));
            } else if (name_ == "SORTENTSTABLE") {
                uint64_t block = 0, h = 0; bool in = false; std::map<uint64_t, uint64_t> m;
                for (auto& t : t_) {
                    if (t.c == 100) in = t.Str() == "AcDbSortentsTable";
                    else if (!in) continue;
                    else if (t.c == 330) block = t.Hex();
                    else if (t.c == 331) h = t.Hex();
                    else if (t.c == 5 && h) { m[h] = t.Hex(); h = 0; }
                }
                if (const auto r = records_.find(block); r != records_.end()) if (const int b = Find(r->second); b >= 0) d.blocks[size_t(b)].order = std::move(m);
            }
        }
    }
};

} // namespace

Frame FlatFrame(P3 n) {
    Frame f;
    n = Unit(n);
    if (n.x == 0 && n.y == 0 && n.z > 0) return f;
    f.z = n;
    f.x = Unit(std::abs(n.x) < 1. / 64 && std::abs(n.y) < 1. / 64 ? Cross({0, 1, 0}, n) : Cross({0, 0, 1}, n), {1, 0, 0});
    f.y = Cross(n, f.x);
    return f;
}

std::shared_ptr<Doc> ReadDxf(const std::wstring& path, const Stop& stop) {
    auto d = std::make_shared<Doc>();
    Source in;
    if (!in.Open(path, d->error)) return d;
    d->binary = in.binary;
    Reader r(*d, in, stop);
    if (!r.Run()) { d->error = stop && stop() ? L"stopped" : L"not a DXF drawing"; return d; }
    r.Finish();
    d->cut |= in.broken;
    bool any = false;
    for (auto& s : d->spaces) any |= !d->blocks[size_t(s.block)].parts.empty();
    if (!any) d->error = d->missing.empty() ? L"the drawing is empty" : L"the drawing holds only parts that can't be shown";
    return d;
}

} // namespace glimpse::cad
