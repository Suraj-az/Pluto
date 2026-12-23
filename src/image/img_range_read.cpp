// FITS, Radiance HDR and PFM: headers, rows of numbers, and the stretches. Nothing here is written back.
#ifdef GLIMPSE_WITH_PROJECT
#include "img_range.h"
#include "core/util.h"
#include "project/proj_io.h"
#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>

namespace glimpse::img::range {
namespace {
constexpr double kNone = std::numeric_limits<double>::quiet_NaN();
constexpr int kMaxSide = 1 << 20;

struct File {
    HANDLE h;
    uint64_t size = 0, time = 0;
    explicit File(const std::wstring& path) {
        h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        BY_HANDLE_FILE_INFORMATION i{};
        if (h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &i)) {
            size = uint64_t(i.nFileSizeHigh) << 32 | i.nFileSizeLow;
            time = uint64_t(i.ftLastWriteTime.dwHighDateTime) << 32 | i.ftLastWriteTime.dwLowDateTime;
        }
    }
    File(const File&) = delete;
    ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Read(uint64_t at, void* dst, size_t n) const { return at <= size && n <= size - at && proj::ReadFileRange(h, at, dst, n); }
};
// Bytes one after the other, for the run lengths of Radiance and the short headers.
struct Bytes {
    const File& f;
    uint64_t at;
    std::vector<uint8_t> b;
    size_t i = 0;
    bool end = false;
    Bytes(const File& file, uint64_t start) : f(file), at(start) {}
    uint64_t Pos() const { return at - b.size() + i; }
    int Get() {
        if (i == b.size()) {
            const size_t n = size_t(std::min<uint64_t>(f.size - std::min(at, f.size), 256 << 10));
            b.resize(n); i = 0;
            if (!n || !f.Read(at, b.data(), n)) { b.clear(); end = true; return 0; }
            at += n;
        }
        return b[i++];
    }
    bool Line(std::string& s, size_t limit = 4096) {
        s.clear();
        for (;;) {
            const int c = Get();
            if (end || s.size() > limit) return false;
            if (c == '\n') return true;
            if (c != '\r') s += char(c);
        }
    }
};

std::string Trim(std::string s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    size_t n = 0;
    while (n < s.size() && s[n] == ' ') ++n;
    return s.substr(n);
}
double Number(std::string s) {   // FITS allows 1.5D3
    for (auto& c : s) if (c == 'D' || c == 'd') c = 'E';
    char* e = nullptr;
    const double v = strtod(s.c_str(), &e);
    return e == s.c_str() ? kNone : v;
}
std::wstring Wide(const std::string& s) {
    std::wstring w;
    for (unsigned char c : s) w += c < 32 || c > 126 ? L'?' : wchar_t(c);
    return w;
}

struct Card { std::string key, value, note; };
// One header: cards of 80 letters in blocks of 2880, up to END. at moves behind it.
bool Header(const File& f, uint64_t& at, std::vector<Card>& out, const Stop& stop) {
    out.clear();
    std::string block(2880, ' ');
    for (int n = 0; n < 1500; ++n) {   // 4 MB
        if (stop() || !f.Read(at, block.data(), block.size())) return false;
        at += block.size();
        for (size_t i = 0; i < block.size(); i += 80) {
            const std::string c = block.substr(i, 80);
            std::string key = Trim(c.substr(0, 8));
            if (key == "END") return true;
            for (unsigned char x : key) if (x < 32 || x > 126) return false;
            Card k{key};
            if (c[8] == '=' || key == "CONTINUE") {
                size_t p = 10;
                while (p < 80 && c[p] == ' ') ++p;
                if (p < 80 && c[p] == '\'') {
                    for (++p; p < 80; ++p) {
                        if (c[p] == '\'') { if (p + 1 < 80 && c[p + 1] == '\'') ++p; else break; }
                        k.value += c[p];
                    }
                    while (!k.value.empty() && k.value.back() == ' ') k.value.pop_back();
                    if (p < 80) ++p;
                } else {
                    while (p < 80 && c[p] != '/') k.value += c[p++];
                    k.value = Trim(k.value);
                }
                if (const size_t s = c.find('/', p); s != std::string::npos) k.note = Trim(c.substr(s + 1));
                if (key == "CONTINUE") {
                    if (!out.empty() && !out.back().value.empty() && out.back().value.back() == '&') { out.back().value.pop_back(); out.back().value += k.value; }
                    continue;
                }
            } else k.value = Trim(c.substr(8));
            if (key.empty() && k.value.empty()) continue;
            if (out.size() < 40000) out.push_back(std::move(k));
        }
    }
    return false;
}
const Card* Find(const std::vector<Card>& c, const char* key) {
    for (auto& k : c) if (k.key == key) return &k;
    return nullptr;
}
double Num(const std::vector<Card>& c, const char* key, double none) {
    const Card* k = Find(c, key);
    const double v = k ? Number(k->value) : kNone;
    return std::isfinite(v) ? v : none;
}
std::string Text(const std::vector<Card>& c, const char* key) { const Card* k = Find(c, key); return k ? k->value : std::string(); }

std::vector<InfoRow> Facts(const std::vector<Card>& c) {
    std::vector<InfoRow> out;
    static const struct { const char* key; const wchar_t* label; const wchar_t* unit; } kFacts[] = {
        {"OBJECT", L"Object", L""}, {"DATE-OBS", L"Taken", L" (time as recorded)"}, {"EXPTIME", L"Exposure", L" s"}, {"EXPOSURE", L"Exposure", L" s"}, {"FILTER", L"Filter", L""},
        {"TELESCOP", L"Telescope", L""}, {"INSTRUME", L"Instrument", L""}, {"IMAGETYP", L"Kind of picture", L""}, {"GAIN", L"Gain", L""}, {"CCD-TEMP", L"Sensor temperature", L" °C"},
        {"XBINNING", L"Binning", L""}, {"STACKCNT", L"Stacked pictures", L""}, {"CREATOR", L"Made with", L""}, {"SWCREATE", L"Made with", L""}, {"PROGRAM", L"Made with", L""}};
    for (auto& k : kFacts)
        if (const Card* v = Find(c, k.key); v && !v->value.empty() && std::none_of(out.begin(), out.end(), [&](auto& r) { return r.key == k.label; }))
            out.push_back({k.label, Wide(v->value) + k.unit});
    return out;
}

bool ReadFits(const File& f, Doc& doc, const Stop& stop) {
    char first[10]{};
    if (!f.Read(0, first, 9) || memcmp(first, "SIMPLE  =", 9)) return false;
    uint64_t at = 0;
    std::vector<Card> c;
    std::vector<InfoRow> common;   // what the first header says goes for every part
    for (int part = 0; at < f.size; ++part) {
        if (part == 400) { doc.more = true; break; }
        if (stop()) return false;
        if (!Header(f, at, c, stop)) { if (part) break; return false; }
        if (!part) common = Facts(c);
        const std::string type = Text(c, "XTENSION");
        const int bits = int(Num(c, "BITPIX", 0)), axes = int(Num(c, "NAXIS", 0));
        if (axes < 0 || axes > 999 || (bits != 8 && bits != 16 && bits != 32 && bits != 64 && bits != -32 && bits != -64)) { if (part) break; return false; }
        std::vector<uint64_t> n;
        double total = axes ? 1 : 0;   // as a floating number: sizes made to overflow show
        for (int i = 1; i <= axes; ++i) {
            const double v = Num(c, ("NAXIS" + std::to_string(i)).c_str(), 0);
            if (v < 0 || v > 1e15) return part > 0;
            n.push_back(uint64_t(v));
            if (!(i == 1 && v == 0 && axes > 1)) total *= v;   // NAXIS1 = 0: random groups
        }
        const double each = std::abs(bits) / 8, bytes = each * std::max(1., Num(c, "GCOUNT", 1)) * (std::max(0., Num(c, "PCOUNT", 0)) + total);
        if (!(bytes < 1e17)) break;
        const bool picture = part == 0 || type == "IMAGE";
        if (picture && axes >= 2 && n[0] > 1 && n[1] > 1 && n[0] <= kMaxSide && n[1] <= kMaxSide) {
            Image m;
            m.w = int(n[0]); m.h = int(n[1]); m.bits = bits; m.at = at;
            double planes = 1;
            for (size_t i = 2; i < n.size(); ++i) { planes *= double(n[i]); if (n[i] > 1 || !m.axes.empty()) m.axes.push_back(n[i]); }
            if (planes >= 1 && planes < 1e12) {
                m.planes = uint64_t(planes);
                m.scale = Num(c, "BSCALE", 1); m.zero = Num(c, "BZERO", 0);
                if (Find(c, "BLANK") && bits > 0) { m.hasBlank = true; m.blank = int64_t(Num(c, "BLANK", 0)); }
                const std::string third = Text(c, "CTYPE3"), order = Text(c, "ROWORDER");
                // Three planes without a word about the third axis: a colour picture of an astronomy program.
                m.colour = m.planes == 3 && n.size() > 2 && n[2] == 3 && (third.empty() || third == "RGB" || third == "COLOR");
                if (m.colour) m.planes = 1;
                m.topDown = order.rfind("TOP", 0) == 0;
                m.unit = Wide(Text(c, "BUNIT"));
                m.cut = double(at) + each * total > double(f.size);
                const std::string own = Text(c, "EXTNAME");
                m.name = !own.empty() ? Wide(own) : part == 0 ? L"Main picture" : Format(L"Extension %d", part);
                if (!own.empty() && Find(c, "EXTVER")) m.name += L" " + Wide(Text(c, "EXTVER"));
                m.facts = Facts(c);
                for (auto& r : common) if (std::none_of(m.facts.begin(), m.facts.end(), [&](auto& q) { return q.key == r.key; })) m.facts.push_back(r);
                if (const std::string bayer = Text(c, "BAYERPAT"); !bayer.empty()) m.facts.push_back({L"Colour mosaic", Wide(bayer) + L", shown grey"});
                for (int i = 3; i <= int(n.size()) && i < 6; ++i) {
                    const std::string s = std::to_string(i), t = Text(c, ("CTYPE" + s).c_str());
                    if (!t.empty() && !m.colour) m.facts.push_back({Format(L"Axis %d", i), Wide(t) + (Text(c, ("CUNIT" + s).c_str()).empty() ? L"" : L", " + Wide(Text(c, ("CUNIT" + s).c_str())))});
                }
                for (auto& k : c) {
                    if (m.cards.size() == 300) { m.cards.push_back({L"\u2026", Format(L"%zu more lines", c.size() - 300)}); break; }
                    m.cards.push_back({k.key.empty() ? L" " : Wide(k.key), Wide(k.value) + (k.note.empty() ? L"" : L"  /  " + Wide(k.note)), true});
                }
                doc.images.push_back(std::move(m));
            }
        } else if (type == "BINTABLE" && Text(c, "ZIMAGE") == "T") ++doc.packed;
        else if (type == "BINTABLE" || type == "TABLE") ++doc.tables;
        else if (picture && total > 1) ++doc.lines;
        const uint64_t skip = (uint64_t(bytes) + 2879) / 2880 * 2880;
        if (skip > f.size - std::min(at, f.size)) break;
        at += skip;
    }
    return !doc.images.empty();
}

bool ReadRadiance(const File& f, Doc& doc) {
    Bytes b(f, 0);
    std::string s;
    if (!b.Line(s, 200) || s.rfind("#?", 0)) return false;
    Image m;
    m.name = L"Picture"; m.bits = -32; m.colour = true; m.topDown = true;
    double exposure = 1;
    for (int n = 0;; ++n) {
        if (n > 2000 || !b.Line(s)) return false;
        if (s.empty()) break;
        const size_t e = s.find('=');
        if (e == std::string::npos || s[0] == '#') { if (m.cards.size() < 100) m.cards.push_back({L"Note", Wide(s), true}); continue; }
        const std::string key = Trim(s.substr(0, e)), value = Trim(s.substr(e + 1));
        if (key == "FORMAT") { if (value == "32-bit_rle_xyze") doc.xyz = true; else if (value != "32-bit_rle_rgbe") return false; }
        else if (key == "EXPOSURE") { if (const double v = Number(value); v > 0 && std::isfinite(v)) exposure *= v; }
        else if (key == "SOFTWARE") m.facts.push_back({L"Made with", Wide(value)});
        if (m.cards.size() < 100) m.cards.push_back({Wide(key), Wide(value), true});
    }
    if (exposure != 1) m.facts.push_back({L"Recorded exposure", Format(L"%g (not applied)", exposure)});
    if (!b.Line(s, 200)) return false;
    char ya = 0, xa = 0, tail = 0;
    if (sscanf_s(s.c_str(), "%cY %d %cX %d%c", &ya, 1, &m.h, &xa, 1, &m.w, &tail, 1) != 4 || ya != '-' || xa != '+') return false;   // the usual direction only
    if (m.w < 1 || m.h < 1 || m.w > kMaxSide || m.h > kMaxSide) return false;
    m.at = b.Pos();
    doc.images.push_back(std::move(m));
    return true;
}
bool ReadPfm(const File& f, Doc& doc) {
    Bytes b(f, 0);
    std::string s, all;
    if (!b.Line(s, 100)) return false;
    const std::string mark = Trim(s);
    if (mark != "PF" && mark != "Pf") return false;
    double n[3];
    int have = 0;
    while (have < 3) {
        if (!b.Line(s, 1000)) return false;
        if (!s.empty() && s[0] == '#') continue;
        const char* p = s.c_str();
        for (char* e = nullptr; have < 3; p = e) { const double v = strtod(p, &e); if (e == p) break; n[have++] = v; }
    }
    if (!(n[0] >= 1 && n[1] >= 1 && n[0] <= kMaxSide && n[1] <= kMaxSide) || !n[2] || !std::isfinite(n[2])) return false;
    Image m;
    m.name = L"Picture"; m.bits = -32; m.w = int(n[0]); m.h = int(n[1]); m.colour = mark == "PF"; m.at = b.Pos();
    m.cut = double(m.at) + 4. * n[0] * n[1] * (m.colour ? 3 : 1) > double(f.size);
    if (std::abs(n[2]) != 1) m.facts.push_back({L"Recorded scale", Format(L"%g (not applied)", std::abs(n[2]))});
    doc.little = n[2] < 0;
    doc.images.push_back(std::move(m));
    return true;
}

// The next row of a Radiance picture as RGBE, both ways of writing it.
bool Rgbe(Bytes& b, int w, std::vector<uint8_t>& row) {
    row.assign(size_t(w) * 4, 0);
    uint8_t h[4];
    for (auto& x : h) x = uint8_t(b.Get());
    if (b.end) return false;
    if (w >= 8 && w < 32768 && h[0] == 2 && h[1] == 2 && (h[2] << 8 | h[3]) == w) {
        for (int k = 0; k < 4; ++k)
            for (int x = 0; x < w;) {
                int n = b.Get();
                if (b.end || !n) return false;
                if (n > 128) {
                    n -= 128;
                    const uint8_t v = uint8_t(b.Get());
                    if (n > w - x) return false;
                    while (n--) row[size_t(x++) * 4 + k] = v;
                } else {
                    if (n > w - x) return false;
                    while (n--) row[size_t(x++) * 4 + k] = uint8_t(b.Get());
                }
            }
        return !b.end;
    }
    int shift = 0;
    for (int x = 0;;) {
        if (h[0] == 1 && h[1] == 1 && h[2] == 1) {   // the pixel before, again
            const int64_t n = int64_t(h[3]) << shift;
            if (!x || shift > 16 || n > w - x) return false;
            for (int64_t i = 0; i < n; ++i, ++x) memcpy(&row[size_t(x) * 4], &row[size_t(x - 1) * 4], 4);
            shift += 8;
        } else { memcpy(&row[size_t(x++) * 4], h, 4); shift = 0; }
        if (x >= w) return !b.end;
        for (auto& v : h) v = uint8_t(b.Get());
        if (b.end) return false;
    }
}
void Linear(const Doc& doc, const std::vector<uint8_t>& row, int w, std::vector<double>& out) {
    out.resize(size_t(w) * 3);
    for (int x = 0; x < w; ++x) {
        const uint8_t* p = &row[size_t(x) * 4];
        const double k = p[3] ? std::ldexp(1., p[3] - 136) : 0;
        double* d = &out[size_t(x) * 3];
        for (int i = 0; i < 3; ++i) d[i] = p[i] * k;
        if (doc.xyz) {
            const double X = d[0], Y = d[1], Z = d[2];
            d[0] = 3.2406 * X - 1.5372 * Y - .4986 * Z; d[1] = -.9689 * X + 1.8758 * Y + .0415 * Z; d[2] = .0557 * X - .2040 * Y + 1.0570 * Z;
        }
    }
}

template <class T> T Big(const uint8_t* p) {
    T v;
    memcpy(&v, p, sizeof v);
    if constexpr (sizeof v == 2) return T(_byteswap_ushort(uint16_t(v)));
    else if constexpr (sizeof v == 4) return T(_byteswap_ulong(uint32_t(v)));
    else return T(_byteswap_uint64(uint64_t(v)));
}
void Convert(const Image& m, const uint8_t* p, int n, double* out, int step) {
    for (int i = 0; i < n; ++i, out += step) {
        double v = 0;
        int64_t whole = 0;
        switch (m.bits) {
        case 8: whole = p[i]; break;
        case 16: whole = Big<int16_t>(p + i * 2); break;
        case 32: whole = Big<int32_t>(p + i * 4); break;
        case 64: whole = Big<int64_t>(p + size_t(i) * 8); break;
        case -32: v = std::bit_cast<float>(Big<uint32_t>(p + i * 4)); break;
        default: v = std::bit_cast<double>(Big<uint64_t>(p + size_t(i) * 8));
        }
        if (m.bits > 0) v = m.hasBlank && whole == m.blank ? kNone : double(whole);
        v = v * m.scale + m.zero;
        *out = std::isfinite(v) ? v : kNone;
    }
}
// false: this row lies behind the end of a cut file.
bool There(const Doc& doc, const Image& m, uint64_t plane, int y) {
    const uint64_t line = uint64_t(m.topDown ? y : m.h - 1 - y), row = uint64_t(m.w) * uint64_t(std::abs(m.bits) / 8) * (doc.kind == Doc::Pfm && m.colour ? 3 : 1);
    return !m.cut || m.at + ((doc.kind == Doc::Pfm ? 0 : plane * uint64_t(m.h)) + line + 1) * row <= doc.size;
}
// A row of FITS or PFM; one past the end of a cut file has no values.
bool Plain(const Doc& doc, const File& f, const Image& m, uint64_t plane, int y, std::vector<uint8_t>& raw, std::vector<double>& out) {
    const int ch = m.colour ? 3 : 1;
    const size_t each = size_t(std::abs(m.bits) / 8);
    const uint64_t line = uint64_t(m.topDown ? y : m.h - 1 - y);
    out.assign(size_t(m.w) * ch, kNone);
    if (doc.kind == Doc::Pfm) {
        raw.resize(out.size() * 4);
        if (!f.Read(m.at + line * raw.size(), raw.data(), raw.size())) return m.cut;
        for (size_t i = 0; i < out.size(); ++i) {
            uint32_t v;
            memcpy(&v, &raw[i * 4], 4);
            const float x = std::bit_cast<float>(doc.little ? v : _byteswap_ulong(v));
            if (std::isfinite(x)) out[i] = x;
        }
        return true;
    }
    raw.resize(size_t(m.w) * each);
    for (int k = 0; k < ch; ++k) {
        const uint64_t at = m.at + ((plane + uint64_t(k)) * uint64_t(m.h) + line) * raw.size();
        if (f.Read(at, raw.data(), raw.size())) Convert(m, raw.data(), m.w, out.data() + k, ch);
        else if (!m.cut) return false;
    }
    return true;
}
float Mtf(float m, float x) { return x <= 0 ? 0.f : x >= 1 ? 1.f : (m - 1) * x / ((2 * m - 1) * x - m); }
} // namespace

bool Read(const std::wstring& path, Doc& doc, const Stop& stop) {
    File f(path);
    if (f.size < 16 || stop()) return false;
    doc.path = path; doc.size = f.size; doc.time = f.time;
    char c[2]{};
    if (!f.Read(0, c, 2)) return false;
    if (c[0] == 'S') { doc.kind = Doc::Fits; return ReadFits(f, doc, stop); }
    if (c[0] == '#') { doc.kind = Doc::Radiance; return ReadRadiance(f, doc); }
    if (c[0] == 'P') { doc.kind = Doc::Pfm; return ReadPfm(f, doc); }
    return false;
}

bool Row(const Doc& doc, int image, uint64_t plane, int y, std::vector<double>& out) {
    File f(doc.path);
    const Image& m = doc.images.at(image);
    if (f.size != doc.size || f.time != doc.time || y < 0 || y >= m.h || plane >= m.planes) return false;
    std::vector<uint8_t> raw;
    if (doc.kind != Doc::Radiance) return Plain(doc, f, m, plane, y, raw, out);
    if (size_t(y) >= doc.rows.size()) return false;
    Bytes b(f, doc.rows[size_t(y)]);
    if (!Rgbe(b, m.w, raw)) return false;
    Linear(doc, raw, m.w, out);
    return true;
}

bool Reduce(Doc& doc, int image, uint64_t plane, int px, const Stop& stop, Reduced& out) {
    File f(doc.path);
    if (f.size != doc.size || f.time != doc.time) return false;
    Image& m = doc.images.at(image);
    if (plane >= m.planes) return false;
    const int ch = m.colour ? 3 : 1;
    double k = std::min(1., double(std::clamp(px, 1, 8192)) / std::max(m.w, m.h));
    k = std::min(k, std::sqrt((ch == 3 ? 12e6 : 24e6) / (double(m.w) * m.h)));
    out.image = image; out.plane = plane; out.ch = ch;
    const int w = out.w = std::max(1, int(m.w * k + .5)), h = out.h = std::max(1, int(m.h * k + .5));
    out.v.assign(size_t(w) * h * ch, std::numeric_limits<float>::quiet_NaN());
    std::vector<int> to(size_t(m.w));
    for (int x = 0; x < m.w; ++x) to[size_t(x)] = int(int64_t(x) * w / m.w);
    std::vector<double> row, sum(size_t(w) * ch);
    std::vector<uint32_t> num(size_t(w) * ch);
    std::vector<uint8_t> raw;
    Levels& l = out.l;
    double total = 0, glow = 0;
    uint64_t lit = 0;
    l.min = DBL_MAX; l.max = -DBL_MAX;
    Bytes b(f, m.at);
    const bool first = doc.kind == Doc::Radiance;
    std::vector<uint64_t> rows;
    int oy = 0;
    auto flush = [&] {
        for (size_t i = 0; i < sum.size(); ++i) {
            if (num[i]) out.v[size_t(oy) * w * ch + i] = float(std::clamp(sum[i] / num[i], -1e37, 1e37));
            sum[i] = 0; num[i] = 0;
        }
    };
    for (int y = 0; y < m.h; ++y) {
        if (stop()) return false;
        if (first) {
            rows.push_back(b.Pos());
            if (!Rgbe(b, m.w, raw)) { if (!y) return false; rows.pop_back(); if (!m.cut) m.cut = true; break; }
            Linear(doc, raw, m.w, row);
        } else if (!There(doc, m, plane, y)) { l.none += uint64_t(m.w); continue; }
        else if (!Plain(doc, f, m, plane, y, raw, row)) return false;
        if (const int t = int(int64_t(y) * h / m.h); t != oy) { flush(); oy = t; }
        for (int x = 0; x < m.w; ++x) {
            const double* p = &row[size_t(x) * ch];
            const size_t o = size_t(to[size_t(x)]) * ch;
            bool any = false;
            for (int i = 0; i < ch; ++i) {
                const double v = p[i];
                if (v != v) continue;
                any = true;
                sum[o + i] += v; ++num[o + i];
                total += v; ++l.count;
                if (v < l.min) l.min = v;
                if (v > l.max) l.max = v;
            }
            if (!any) ++l.none;
        }
    }
    flush();
    if (first) {
        l.none += uint64_t(m.h - int(rows.size())) * uint64_t(m.w);
        if (doc.rows.empty()) doc.rows = std::move(rows);   // known since the first time: others may be reading them
    }
    if (!l.count) { l.min = l.max = 0; return !m.cut && !stop(); }
    l.mean = total / double(l.count);
    Percentiles(out.v, l);
    if (ch == 3) {
        for (size_t i = 0; i + 2 < out.v.size(); i += 3) {
            const float y = .2126f * out.v[i] + .7152f * out.v[i + 1] + .0722f * out.v[i + 2];
            if (y > 0 && std::isfinite(y)) { glow += std::log(double(y)); ++lit; }
        }
        l.glow = lit ? float(std::exp(glow / double(lit))) : 0;
    }
    return !stop();
}

void Percentiles(const std::vector<float>& v, Levels& l) {
    std::vector<float> s;
    size_t step = v.size() / 400000 + 1;
    while (step > 1 && (step % 2 == 0 || step % 3 == 0)) ++step;   // runs through all colours and columns
    for (size_t i = 0; i < v.size(); i += step) if (std::isfinite(v[i])) s.push_back(v[i]);
    if (s.empty()) return;
    auto at = [&](double q) { auto it = s.begin() + ptrdiff_t(q * double(s.size() - 1) + .5); std::nth_element(s.begin(), it, s.end()); return *it; };
    l.p[0] = at(.0005); l.p[1] = at(.005); l.p[2] = at(.995); l.p[3] = at(.9995);
    l.median = at(.5);
    for (auto& x : s) x = std::abs(x - l.median);
    l.spread = 1.4826f * at(.5);
}

Curve MakeCurve(const Levels& l, Stretch how, double storedLo, double storedHi) {
    Curve c;
    c.how = how;
    const float lowest = float(std::clamp(l.min, -1e37, 1e37)), highest = float(std::clamp(l.max, -1e37, 1e37));
    switch (how) {
    case Stretch::Stored: c.lo = float(storedLo); c.hi = float(storedHi); break;
    case Stretch::Middle: c.lo = l.p[1]; c.hi = l.p[2]; break;
    case Stretch::Auto: c.lo = l.p[0]; c.hi = l.p[3]; break;
    default: c.lo = lowest; c.hi = highest;
    }
    if (!(c.hi > c.lo)) { c.lo = lowest; c.hi = highest; }
    if (how == Stretch::Auto && c.hi > c.lo) {
        // What astronomy programs do: the background goes to a dark grey, faint things next to it come out. Only ever brighter.
        const float r = c.hi - c.lo, mid = (l.median - c.lo) / r;
        const float dark = std::clamp(mid - 2.8f * l.spread / r, 0.f, 1.f), m = dark < 1 ? (mid - dark) / (1 - dark) : 0;
        if (m > 0 && m < .25f) { c.dark = dark; c.mid = Mtf(.25f, m); }
    }
    return c;
}
float Curve::operator()(float v) const {
    if (!(hi > lo)) return .5f;   // the same number everywhere
    const float t = std::clamp((v - lo) / (hi - lo), 0.f, 1.f);
    switch (how) {
    case Stretch::Root: return std::sqrt(t);
    case Stretch::Log: return std::log(1000 * t + 1) / 6.908755f;
    case Stretch::Auto: return Mtf(mid, (t - dark) / (1 - dark));
    default: return t;
    }
}
int AutoExposure(const Levels& l) {
    if (!(l.glow > 0) || (l.glow > .01f && l.glow < 1.5f)) return 0;
    return std::clamp(int(std::lround(std::log2(.18f / l.glow))), -30, 30);
}
float Light(float x, float gain, bool soft) {
    x *= gain;
    if (!(x > 0)) return 0;
    if (soft && x > .6f) x = 1 - .4f * std::exp((.6f - x) / .4f);   // the slope goes on without a break
    return x >= 1 ? 1.f : x < .0031308f ? 12.92f * x : 1.055f * std::pow(x, 1 / 2.4f) - .055f;
}

void Paint(const Doc& doc, const Reduced& r, const Choice& q, thumbs::Pixels& out) {
    const Image& m = doc.images.at(r.image);
    out.w = r.w; out.h = r.h;
    out.alpha = r.l.none > 0;
    out.bgra.resize(size_t(r.w) * r.h * 4);
    const bool light = r.ch == 3 && doc.kind != Doc::Fits;
    const double top = m.bits > 0 ? (m.bits == 8 ? 255. : std::ldexp(1., m.bits) - 1) : 1;
    // Unsigned numbers are stored with an offset of half the range; the rest begins at 0.
    const Curve c = MakeCurve(r.l, q.how, 0, m.bits == 16 && m.zero == 0 ? 32767. * m.scale : m.bits > 0 ? top * m.scale : 1);
    const float gain = std::exp2(float(q.ev));
    for (size_t i = 0; i < size_t(r.w) * r.h; ++i) {
        const float* v = &r.v[i * r.ch];
        uint8_t* d = &out.bgra[i * 4];
        bool any = false;
        for (int k = 0; k < 3; ++k) {
            const float x = v[r.ch == 3 ? k : 0];
            float s = 0;
            if (x == x) { any = true; s = light ? Light(x, gain, q.soft) : c(x); if (q.invert && !light) s = 1 - s; }
            d[2 - k] = uint8_t(s * 255 + .5f);
        }
        d[3] = any ? 255 : 0;
        if (!any) d[0] = d[1] = d[2] = 0;
    }
}
} // namespace glimpse::img::range
#endif
