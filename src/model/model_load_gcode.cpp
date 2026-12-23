// Pluto "model" module - G-code of 3D printers and milling machines, text or Prusa's binary form.
//
// The moves are followed the way a machine would: straight moves, arcs, drilling cycles, absolute or relative positions,
// inches or millimetres, shifted origins. Whatever a file asks for beyond that (loops, variables, macros, cutter compensation)
// is counted and named in the info panel instead of being guessed at. Slicers note layers and kinds of line in comments; without
// them a layer is a new height at which material is laid down.
#include "model/model_common.h"
#include "model/model_path.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace glimpse::model {

namespace {
constexpr size_t kMaxMoves = 8u << 20;
constexpr double kPi = 3.14159265358979;

uint16_t Half(float v) {   // small positive numbers only
    if (v < 6.2e-5f) return 0;
    uint32_t u;
    std::memcpy(&u, &v, 4);
    const uint32_t e = (u >> 23) - 112;
    return e > 30 ? 0x7BFF : uint16_t(e << 10 | (u >> 13 & 0x3FF));
}
float Whole(uint16_t h) {
    if (!h) return 0;
    const uint32_t u = (uint32_t(h >> 10) + 112) << 23 | uint32_t(h & 0x3FF) << 13;
    float v;
    std::memcpy(&v, &u, 4);
    return v;
}
constexpr uint32_t Rgb(uint32_t v) { return (v >> 16 & 255) | (v & 0xFF00) | (v & 255) << 16 | 0xFF000000u; }

// The kinds of line of the usual slicers. First match wins.
struct Kind { const char* word; uint32_t rgb; };
constexpr Kind kKinds[] = {
    {"custom", 0x7D8FA3}, {"overhang", 0x3F6FD8}, {"bridge", 0x4D8FCC}, {"interface", 0x2F9E6E}, {"support", 0x55B567}, {"skirt", 0x2C8C85}, {"brim", 0x2C8C85},
    {"raft", 0x2C8C85}, {"tower", 0x8FA65A}, {"wipe", 0x8FA65A}, {"iron", 0xE98BB0}, {"top", 0xE2574C}, {"bottom", 0x9A6BD0}, {"skin", 0xD9635A}, {"internal solid", 0x9A6BD0},
    {"solid", 0x9A6BD0}, {"internal perimeter", 0xF2CC55}, {"inner", 0xF2CC55}, {"external", 0xF08A3C}, {"outer", 0xF08A3C}, {"perimeter", 0xF2CC55}, {"wall", 0xF2CC55},
    {"gap", 0xDDE3EA}, {"infill", 0xB5493C}, {"fill", 0xB5493C}};
uint32_t KindColor(const std::string& low) {
    for (auto& k : kKinds) if (low.find(k.word) != std::string::npos) return Rgb(k.rgb);
    return Rgb(0xF08A3C);
}
std::wstring KindName(std::string s) {   // Cura writes WALL-OUTER
    static const std::pair<const char*, const wchar_t*> cura[] = {{"WALL-OUTER", L"Outer wall"}, {"WALL-INNER", L"Inner wall"}, {"SKIN", L"Top and bottom"}, {"FILL", L"Infill"}, {"SKIRT", L"Skirt or brim"},
        {"SUPPORT", L"Support"}, {"SUPPORT-INTERFACE", L"Support interface"}, {"PRIME-TOWER", L"Prime tower"}};
    for (auto& c : cura) if (s == c.first) return c.second;
    std::wstring w = FromFileBytes(s.substr(0, 60));
    if (w == L"Custom") w = L"Start and end";
    return w;
}

// ---------------------------------------------------------------- Prusa's binary G-code: blocks, compressed one by one
uint32_t U32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint32_t U16(const uint8_t* p) { return p[0] | p[1] << 8; }

bool Heatshrink(const uint8_t* p, size_t n, int window, int look, size_t want, std::string& out) {
    size_t bit = 0;
    const size_t bits = n * 8, base = out.size();
    auto take = [&](int c) { uint32_t v = 0; while (c--) { v = v << 1 | (p[bit >> 3] >> (7 - (bit & 7)) & 1); ++bit; } return v; };
    while (out.size() - base < want) {
        if (bit + 1 > bits) return false;
        if (take(1)) { if (bit + 8 > bits) return false; out += char(take(8)); continue; }
        if (bit + size_t(window + look) > bits) return false;
        const size_t back = take(window) + 1, len = take(look) + 1;
        for (size_t i = 0; i < len && out.size() - base < want; ++i) out += back > out.size() - base ? '\0' : out[out.size() - back];
    }
    return true;
}

void MeatPack(const std::string& in, std::string& out) {   // two frequent characters in one byte
    static const char table[] = "0123456789. \nGX";
    bool packed = false, noSpace = false;
    int cmd = 0, full = 0;          // command bytes seen; plain characters still to come
    char held = 0;                  // the second character of the last pair, which waits for the first one to arrive in full
    auto one = [&](unsigned char c) {
        if (!packed) { out += char(c); return; }
        if (full) { out += char(c); --full; if (held) { out += held; held = 0; } return; }
        const int lo = c & 15, hi = c >> 4;
        auto of = [&](int v) { return v == 11 && noSpace ? 'E' : table[v]; };
        if (lo == 15 && hi == 15) { full = 2; return; }
        if (lo == 15) { full = 1; held = of(hi); return; }
        out += of(lo);
        if (lo == 12) return;       // the rest of a pair after a line end is only filling
        if (hi == 15) { full = 1; return; }
        out += of(hi);
    };
    for (unsigned char c : in) {
        if (cmd == 2) {
            cmd = 0;
            if (c == 251) packed = true; else if (c == 250) packed = false; else if (c == 249) packed = noSpace = false; else if (c == 247) noSpace = true; else if (c == 246) noSpace = false;
            continue;
        }
        if (c == 0xFF) { ++cmd; continue; }
        if (cmd) { cmd = 0; one(0xFF); }
        one(c);
    }
}

// The program as text; what is known about it in front, as the comments of a text file.
bool Unpack(const uint8_t* p, size_t n, std::string& out, std::wstring& err, const LoadCtx& ctx) {
    const uint32_t sum = n >= 10 ? U16(p + 8) : 9;
    if (sum > 1) { err = L"a binary G-code file of an unknown kind"; return false; }
    std::string code, raw;
    for (size_t at = 10; at + 8 <= n && !ctx.Cancelled();) {
        const uint32_t type = U16(p + at), pack = U16(p + at + 2), size = U32(p + at + 4);
        at += 8;
        uint32_t stored = size;
        if (pack) { if (n - at < 4) break; stored = U32(p + at); at += 4; }
        const size_t extra = type == 5 ? 6 : 2;
        if (n - at < extra || n - at - extra < stored) break;
        const uint32_t enc = U16(p + at);
        const uint8_t* d = p + at + extra;
        at += extra + stored + (sum ? 4 : 0);
        if (type > 4) continue;     // a picture of the print
        if (size > (256u << 20) || out.size() + code.size() + size > kModelInputBytes) { err = L"a damaged binary G-code file"; return false; }
        raw.clear();
        if (!pack) raw.assign(reinterpret_cast<const char*>(d), stored);
        else if (pack == 1) {
            std::vector<uint8_t> z;
            if (stored < 6 || !Inflate(d + 2, stored - 6, z, size)) { err = L"a damaged binary G-code file"; return false; }   // zlib around it
            raw.assign(z.begin(), z.end());
        } else if (pack > 3 || !Heatshrink(d, stored, pack == 2 ? 11 : 12, 4, size, raw)) { err = L"a damaged binary G-code file"; return false; }
        if (type == 1) { if (enc) MeatPack(raw, code); else code += raw; code += '\n'; }
        else for (size_t a = 0; a < raw.size();) {
            const size_t b = std::min(raw.find('\n', a), raw.size());
            if (const size_t eq = raw.find('=', a); eq < b) out += "; " + raw.substr(a, eq - a) + " = " + raw.substr(eq + 1, b - eq - 1) + "\n";
            a = b + 1;
        }
        ctx.Progress(0.3f * float(at) / float(n));
    }
    if (code.empty()) { err = L"no G-code in the file"; return false; }
    out += code;
    return true;
}

// ---------------------------------------------------------------- what the slicer noted about the whole job
std::string Trim(const char* a, const char* b) {
    while (a < b && (*a == ' ' || *a == '\t' || *a == ';')) ++a;
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r')) --b;
    return {a, b};
}
std::string Low(std::string s) { for (char& c : s) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c; return s; }

struct About {
    bool inMm = false;
    std::string by, time, filament, grams, type, printer, height, nozzle;
    void Line(const std::string& t) {
        const std::string l = Low(t);
        auto after = [&](const char* k, std::string& to) {
            const size_t n = std::strlen(k);
            if (!to.empty() || l.compare(0, n, k)) return false;
            size_t i = n;
            while (i < t.size() && (t[i] == ' ' || t[i] == '=' || t[i] == ':')) ++i;
            if (i == n || i >= t.size() || t[i] == '#' || t[i] == '{' || t[i] == '[') return false;   // a slicer that left its own blanks in
            to = t.substr(i, 80);
            return true;
        };
        for (const char* k : {"estimated printing time (normal mode)", "estimated printing time", "build time", "print time", "time"}) if (after(k, time)) return;
        if (const size_t i = l.find("total estimated time:"); i != std::string::npos && time.empty()) { time = Trim(t.c_str() + i + 21, t.c_str() + t.size()); return; }
        for (const char* k : {"total filament used [g]", "total filament weight [g]", "filament used [g]"}) if (after(k, grams)) return;
        for (const char* k : {"filament used [mm]", "total filament length [mm]", "filament used"}) if (after(k, filament)) { if (std::strstr(k, "[mm]")) inMm = true; return; }
        if (after("filament_type", type) || after("printer_model", printer) || after("target_machine.name", printer) || after("layer_height", height) || after("layer height", height) || after("nozzle_diameter", nozzle)) return;
        if (!by.empty()) return;
        if (after("generated by", by) || after("generated with", by) || after("sliced by", by) || after("producer", by)) { if (const size_t i = by.find(" on "); i != std::string::npos) by.resize(i); return; }
        for (const char* k : {"bambustudio", "orcaslicer", "simplify3d", "ideamaker", "kisslicer"}) if (!l.compare(0, std::strlen(k), k) && t.size() < 60 && l.find('=') == std::string::npos) { by = t; return; }
        if (!l.compare(0, 14, "g-code generat")) after("g-code generated by", by);
    }
    void Scan(const char* a, const char* end) {
        while (a < end) {
            const char* e = static_cast<const char*>(std::memchr(a, '\n', size_t(end - a)));
            if (!e) e = end;
            if (*a == ';' && e - a > 4 && e - a < 400) Line(Trim(a, e));
            a = e + 1;
        }
    }
};

// ---------------------------------------------------------------- the program
struct Reader {
    Reader(const char* a, const char* b, double join, const LoadCtx& c) : begin(a), end(b), join(join), ctx(c) {}
    const char *begin, *end;
    double join;                       // moves shorter than this are joined with the next one (very large files)
    const LoadCtx& ctx;

    struct Bag {
        std::string key;
        std::wstring name;
        uint32_t rgba = 0;
        std::vector<PathSeg> segs;
        std::vector<uint32_t> end;
    };
    std::vector<Bag> kinds;            // material that is laid down, by kind of line
    Bag rapid, feed;                   // moves without material: G0, and G1 to G3
    std::vector<uint32_t> rapidLine, feedLine;   // until it is clear that this is a print
    std::vector<Toolpath::Step> steps;
    size_t moves = 0;
    bool print = false, tooMany = false, sawMm = false, sawInch = false;
    std::map<std::wstring, uint64_t> skipped;    // what was not followed, and how often
    std::map<int, uint64_t> offsets, tools;
    double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};

    double pos[3] = {}, off[3] = {}, e = 0;
    bool known[2] = {};                // X, Y: nobody says where a machine starts
    double unit = 1;
    bool abs = true, absE = true, absArc = false;
    int plane = 17, motion = 0;
    const wchar_t* lost = nullptr;     // the kind of move going on, if it isn't followed
    double from[3] = {};               // where the joined move starts
    bool open = false;
    int openKind = -1;
    double openE = 0;
    // layers
    bool tagged = false;
    double layerZ = -1e30, width = 0, height = 0, prevZ = 0;
    bool newLayer = false, early = false;
    int kind = -1;
    // drilling
    double cycR = 0, cycZ = 0;
    bool toR = false;

    void Skip(const wchar_t* what) { ++skipped[what]; }
    uint64_t Lost() const {
        uint64_t n = 0;
        for (auto& k : skipped) for (const wchar_t* w : {L"Variables", L"Subprograms", L"Curves", L"Threads"}) if (k.first.rfind(w, 0) == 0) n += k.second;
        return n;
    }

    int KindOf(const std::string& name) {
        for (size_t i = 0; i < kinds.size(); ++i) if (kinds[i].key == name) return int(i);
        if (kinds.size() >= 40) return int(kinds.size()) - 1;
        Bag b;
        b.key = name;
        b.name = name.empty() ? L"Printed" : KindName(name);
        b.rgba = KindColor(Low(name));
        b.end.assign(steps.empty() ? 0 : steps.size() - 1, 0);
        kinds.push_back(std::move(b));
        return int(kinds.size()) - 1;
    }

    std::vector<Bag*> All() { std::vector<Bag*> v{&rapid, &feed}; for (auto& k : kinds) v.push_back(&k); return v; }

    void Flush(uint32_t line) {
        if (!open) return;
        open = false;
        const double d[3] = {pos[0] - from[0], pos[1] - from[1], pos[2] - from[2]};
        const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len < 1e-7) return;
        if (moves >= kMaxMoves) { tooMany = true; return; }
        ++moves;
        PathSeg s{};
        for (int k = 0; k < 3; ++k) { const int to = k == 0 ? 0 : k == 1 ? 2 : 1; const float f = k == 1 ? -1.f : 1.f; s.a[to] = f * float(from[k]); s.b[to] = f * float(pos[k]); }
        if (openKind < 0) {
            Bag& b = openKind == -1 ? rapid : feed;
            b.segs.push_back(s);
            if (!print) (openKind == -1 ? rapidLine : feedLine).push_back(line);
            return;
        }
        if (!print) { print = true; std::vector<uint32_t>().swap(rapidLine); std::vector<uint32_t>().swap(feedLine); }
        // ---- a new layer?
        if (newLayer && early) { early = newLayer = false; layerZ = pos[2]; steps[0].z = float(pos[2]); }   // the lines before the first layer go with it
        if (steps.empty() || newLayer || (!tagged && (pos[2] > layerZ + 0.045 || pos[2] < layerZ - 0.045))) {
            if (!steps.empty()) prevZ = pos[2] > layerZ ? layerZ : 0;
            layerZ = pos[2];
            early = tagged && !newLayer;
            newLayer = false;
            steps.push_back({float(pos[2]), line});
            if (steps.size() > 1) { for (Bag* b : All()) b->end.resize(steps.size() - 1, uint32_t(b->segs.size())); }
        }
        const double h = height > 0 ? height : std::clamp(pos[2] - prevZ, 0.05, 1.0);
        double w = width;
        if (w <= 0) w = openE * 2.405 / (len * h);   // from the amount of 1.75 mm filament
        w = std::clamp(w, 0.12, 2.5);
        Bag& b = kinds[size_t(openKind)];
        s.w = Half(float(w));
        s.h = Half(float(h));
        // Material lies under the nozzle.
        s.a[1] -= float(h / 2); s.b[1] -= float(h / 2);
        b.segs.push_back(s);
    }

    void To(const double t[3], int as, double de, uint32_t line) {   // as: -1 rapid, -2 feed, else the kind of line
        const bool there = known[0] && known[1];
        if (open && (as != openKind || !join)) Flush(line);
        if (!open) { std::memcpy(from, pos, sizeof from); openKind = as; openE = 0; open = there; }
        openE += de;
        std::memcpy(pos, t, sizeof pos);
        const double d2 = (pos[0] - from[0]) * (pos[0] - from[0]) + (pos[1] - from[1]) * (pos[1] - from[1]) + (pos[2] - from[2]) * (pos[2] - from[2]);
        if (open && d2 >= join * join) Flush(line);
    }

    // An arc in the plane (u, v), the third axis w moving along with it.
    void Arc(const double t[3], bool cw, const double c[2], int u, int v, int w, double turns, int as, double de, uint32_t line) {
        const double s[3] = {pos[0], pos[1], pos[2]};
        const double r0 = std::hypot(s[u] - c[0], s[v] - c[1]), r1 = std::hypot(t[u] - c[0], t[v] - c[1]);
        const double a0 = std::atan2(s[v] - c[1], s[u] - c[0]);
        double a = std::atan2(t[v] - c[1], t[u] - c[0]) - a0;
        if (cw) { while (a >= -1e-9) a -= 2 * kPi; while (a < -2 * kPi - 1e-9) a += 2 * kPi; }
        else { while (a <= 1e-9) a += 2 * kPi; while (a > 2 * kPi + 1e-9) a -= 2 * kPi; }
        a += (cw ? -2 : 2) * kPi * std::clamp(turns - 1, 0.0, 200.0);
        const double r = std::max(r0, r1), step = 2 * std::acos(1 - std::min(0.01 / std::max(r, 0.011), 1.0));
        const int n = int(std::clamp(std::ceil(std::fabs(a) / std::max(step, 0.01)), 1.0, 20000.0));
        for (int i = 1; i <= n; ++i) {
            const double f = double(i) / n, q = a0 + a * f, rr = r0 + (r1 - r0) * f;
            double p[3] = {t[0], t[1], t[2]};
            if (i < n) { p[u] = c[0] + rr * std::cos(q); p[v] = c[1] + rr * std::sin(q); p[w] = s[w] + (t[w] - s[w]) * f; }
            To(p, as, de / n, line);
        }
    }

    void Comment(const char* a, const char* b) {
        std::string t = Trim(a, b);
        if (t.empty() || t.size() > 120) return;
        const char c = char(t[0] | 32);
        auto is = [&](const char* k) { return !t.compare(0, std::strlen(k), k); };
        auto num = [&](size_t i) { return std::atof(t.c_str() + i); };
        if (c == 't' && is("TYPE:")) kind = KindOf(Trim(t.c_str() + 5, t.c_str() + t.size()));
        else if (c == 'f' && (is("FEATURE:") || is("feature "))) kind = KindOf(Trim(t.c_str() + 8, t.c_str() + t.size()));
        else if (c == 'w' && is("WIDTH:")) width = num(6);
        else if (c == 'h' && is("HEIGHT:")) height = num(7);
        else if (c == 'l' && is("LINE_WIDTH:")) width = num(11);
        else if (c == 'l' && is("LAYER_HEIGHT:")) height = num(13);
        else if (tagged && IsLayer(t.c_str(), t.size())) newLayer = true;
    }
    static bool IsLayer(const char* p, size_t n) {
        auto is = [&](const char* k) { const size_t l = std::strlen(k); return n >= l && !std::memcmp(p, k, l); };
        return is("LAYER_CHANGE") || is("CHANGE_LAYER") || is("BEGIN_LAYER_OBJECT") || (is("LAYER:") && n > 6 && (p[6] == '-' || unsigned(p[6] - '0') < 10)) || (is("layer ") && n > 6 && unsigned(p[6] - '0') < 10 && std::string(p, std::min<size_t>(n, 40)).find("Z") != std::string::npos);
    }
    void FindTags() {
        for (const char* p = begin; p < end && !tagged;) {
            const char* q = static_cast<const char*>(std::memchr(p, ';', size_t(end - p)));
            if (!q) break;
            if (q == begin || q[-1] == '\n') { const char* a = q + 1; while (a < end && *a == ' ') ++a; tagged = IsLayer(a, size_t(std::min<ptrdiff_t>(end - a, 60))); }
            const char* nl = static_cast<const char*>(std::memchr(q, '\n', size_t(end - q)));
            p = nl ? nl + 1 : end;
        }
    }

    bool Run(std::wstring& err) {
        FindTags();
        const char* p = begin;
        uint32_t line = 0;
        while (p < end && !tooMany) {
            ++line;
            if (!(line & 0x3FFF)) { if (ctx.Cancelled()) { err = L"cancelled"; return false; } ctx.Progress(0.3f + 0.6f * float(double(p - begin) / double(end - begin))); }
            const char* nl = static_cast<const char*>(std::memchr(p, '\n', size_t(end - p)));
            const char* e2 = nl ? nl : end;
            if (!Line(p, e2, line)) break;
            p = nl ? nl + 1 : end;
        }
        Flush(line);
        lines = line;
        return true;
    }
    uint32_t lines = 0;

    // false: the program ends here
    bool Line(const char* p, const char* stop, uint32_t line) {
        double val[26];
        uint32_t has = 0;
        int gs[12], gn = 0;            // G words, times ten (G92.1 = 921)
        bool endsHere = false, words = false, notMove = false;
        while (p < stop) {
            char c = *p;
            if (c == ' ' || c == '\t' || c == '\r') { ++p; continue; }
            if (c == ';') { Comment(p + 1, stop); break; }
            if (c == '(') { while (p < stop && *p != ')') ++p; ++p; continue; }
            if (c == '%' || c == '*' || c == ':') break;
            if (c == '/') { ++p; continue; }          // a line the operator may leave out
            if (c == '#' || c == '[' || c == '=') { Skip(L"Variables and sums"); return true; }
            c = char(c & ~32);
            if (c < 'A' || c > 'Z') { ++p; continue; }
            ++p;
            if (c == 'O') {
                while (p < stop && unsigned(*p - '0') < 10) ++p;
                while (p < stop && (*p == ' ' || *p == '\r')) ++p;
                if (p == stop || *p == '(' || *p == ';') return true;   // only the number of the program
                Skip(L"Subprograms and loops (O words)");
                return true;
            }
            while (p < stop && *p == ' ') ++p;
            if (p < stop && (*p == '#' || *p == '[' || *p == '<')) { Skip(L"Variables and sums"); return true; }
            if (!words && p < stop && ((*p | 32) >= 'a' && (*p | 32) <= 'z' || *p == '_') && (p[-1] | 32) >= 'a') { Skip(L"Printer macros"); return true; }
            // ---- the number. No exponent: an E is the filament.
            const char* q = p;
            bool neg = false;
            if (q < stop && (*q == '-' || *q == '+')) neg = *q++ == '-';
            double v = 0;
            const char* d0 = q;
            while (q < stop && unsigned(*q - '0') < 10) v = v * 10 + (*q++ - '0');
            const bool whole = q > d0;
            const char* f0 = q;
            if (q < stop && *q == '.') { double k = 0.1; ++q; f0 = q; while (q < stop && unsigned(*q - '0') < 10) { v += (*q++ - '0') * k; k *= 0.1; } }
            const bool given = whole || q > f0;
            p = q;
            if (neg) v = -v;
            if (c == 'N') continue;
            if (!words) notMove = c == 'M' || c == 'T';   // M201 X9000 sets a speed
            words = true;
            if (c == 'G') { if (given && gn < 12) gs[gn++] = int(std::lround(v * 10)); continue; }
            if (c == 'M') {
                const int m = int(v);
                if (m == 82) absE = true;
                else if (m == 83) absE = false;
                else if (m == 2 || m == 30) endsHere = !print;
                else if (m == 98 || m == 97) Skip(L"Subprograms (M98)");
                if (m == 117 || m == 118 || m == 23 || m == 28 || m == 32 || m == 486 || m == 862) return true;   // text follows
                continue;
            }
            if (c == 'T') { if (given && v >= 0 && v < 256) ++tools[int(v)]; continue; }
            if (!given) v = 0;
            has |= 1u << (c - 'A');
            val[c - 'A'] = v;
        }
        auto on = [&](char c) { return (has >> (c - 'A') & 1) != 0; };
        auto get = [&](char c) { return val[c - 'A']; };
        const uint32_t xyz = 7u << ('X' - 'A');
        if (notMove && !gn) return !endsHere;
        int move = -1;
        bool moveGiven = false, machine = false;
        for (int i = 0; i < gn; ++i) {
            const int g = gs[i];
            switch (g) {
            case 0: case 10: case 20: case 30: move = g / 10; moveGiven = true; break;
            case 730: case 810: case 820: case 830: case 840: case 850: case 860: case 890: move = g / 10; moveGiven = true; break;
            case 800: motion = 80; break;
            case 170: case 180: case 190: plane = g / 10; break;
            case 200: case 700: unit = 25.4; sawInch = true; break;
            case 210: case 710: unit = 1; sawMm = true; break;
            case 900: abs = true; break;
            case 910: abs = false; break;
            case 901: absArc = true; break;
            case 911: absArc = false; break;
            case 980: toR = false; break;
            case 990: toR = true; break;
            case 410: case 420: case 411: case 421: Skip(L"Cutter radius compensation (G41, G42)"); break;
            case 160: case 510: case 520: case 680: Skip(L"Turned, scaled or shifted coordinates (G16, G51, G52, G68)"); has = 0; break;
            case 120: case 130: Skip(L"Round pockets (G12, G13)"); has = 0; break;
            case 650: Skip(L"Subprograms (G65)"); has = 0; break;
            case 540: case 550: case 560: case 570: case 580: case 590: ++offsets[g / 10]; break;
            case 530: machine = true; break;
            case 50: case 51: case 52: case 310: case 330: case 331: case 382: case 383: case 384: case 385: case 760: case 870: case 880:
                Skip(lost = g / 10 == 5 ? L"Curves (G5)" : g / 10 == 38 || g == 310 ? L"Probing (G31, G38)" : g / 10 == 33 || g == 760 ? L"Threads (G33, G76)" : L"Some drilling cycles (G87, G88)");
                motion = 80;
                has = 0;
                break;
            case 280: case 300: case 281: case 301: {
                // Home. Printers have their origin there, a milling machine is somewhere else.
                if (g % 10) { has = 0; break; }
                Flush(line);
                const bool any = (has & xyz) != 0;
                if (!any || on('X')) { known[0] = false; pos[0] = off[0] = 0; }
                if (!any || on('Y')) { known[1] = false; pos[1] = off[1] = 0; }
                if ((!any || on('Z')) && !(sawInch || !offsets.empty())) pos[2] = off[2] = 0;
                has = 0;
                break;
            }
            case 920: {
                Flush(line);
                const bool any = (has & xyz) || on('E') || on('A') || on('B') || on('C');
                for (int k = 0; k < 3; ++k) if (!any || on(char('X' + k))) off[k] = pos[k] - (any ? get(char('X' + k)) * unit : 0);
                if (!any || on('E')) e = any ? get('E') * unit : 0;
                has = 0;
                break;
            }
            case 921: case 922: for (double& o : off) o = 0; has = 0; break;
            case 40: case 100: case 110: case 290: case 291: case 292: has = 0; break;   // wait, retract, set tables, level the bed
            default: break;
            }
        }
        if (moveGiven) { motion = move; lost = nullptr; }
        if (has & (1u << 0 | 1u << 1 | 1u << 2) && motion < 80 && !print) Skip(L"Turning axes (A, B, C)");
        const bool moving = (has & xyz) || ((motion == 2 || motion == 3) && (on('I') || on('J') || on('K')));
        if (!moving && !(on('E') && (motion == 1 || motion == 0))) return !endsHere;
        if (machine) { Skip(L"Moves in machine coordinates (G53)"); Flush(line); known[0] = known[1] = false; return !endsHere; }
        double t[3];
        for (int k = 0; k < 3; ++k) {
            const char c = char('X' + k);
            t[k] = !on(c) ? pos[k] : abs ? get(c) * unit + off[k] : pos[k] + get(c) * unit;
        }
        double de = 0;
        if (on('E')) { const double v = get('E') * unit; if (abs && absE) { de = v - e; e = v; } else { de = v; e += v; } }
        for (int k = 0; k < 2; ++k) if (!known[k] && (on(char('X' + k)) || on('Z') || moving)) {
            // The first place that is named: there is no line to it. A file without X or without Y stays at 0 there.
            if (on(char('X' + k))) { Flush(line); if (abs) pos[k] = t[k]; known[k] = true; if (!known[1 - k] && !on(char('X' + 1 - k))) known[1 - k] = true; }
        }
        const bool xy = t[0] != pos[0] || t[1] != pos[1];
        if (motion == 80) { if (lost) Skip(lost); return !endsHere; }   // such a curve goes on in the next lines
        if (offsets.empty()) offsets[54] = 1;   // where a machine starts
        if (motion >= 73) {            // drilling: over the hole, down to R, down to Z, up again
            const double startZ = pos[2];
            double z0 = abs ? off[2] : startZ;
            if (on('R')) cycR = abs ? get('R') * unit + z0 : startZ + get('R') * unit;
            if (on('Z')) cycZ = abs ? get('Z') * unit + z0 : (on('R') ? cycR : startZ) + get('Z') * unit;
            const double up = toR ? cycR : std::max(startZ, cycR);
            double q[3] = {pos[0], pos[1], std::max(startZ, cycR)};
            To(q, -1, 0, line);
            const int holes = on('L') && !abs ? int(std::clamp(get('L'), 1.0, 500.0)) : 1;
            for (int i = 0; i < holes; ++i) {
                if (!i) { q[0] = t[0]; q[1] = t[1]; }
                else { q[0] = pos[0] + (on('X') ? get('X') * unit : 0); q[1] = pos[1] + (on('Y') ? get('Y') * unit : 0); }
                To(q, -1, 0, line);
                q[2] = cycR; To(q, -1, 0, line);
                q[2] = cycZ; To(q, -2, 0, line);
                q[2] = up; To(q, -1, 0, line);
            }
            return !endsHere;
        }
        int as = motion == 0 ? -1 : -2;
        const bool curve = motion == 2 || motion == 3;
        if (de > 1e-9 && (xy || curve)) { if (kind < 0) kind = KindOf(""); as = kind; }
        if (!curve) { if (moving) To(t, as, std::max(de, 0.0), line); return !endsHere; }
        const int u = plane == 17 ? 0 : plane == 18 ? 2 : 1, v = plane == 17 ? 1 : plane == 18 ? 0 : 2, w = 3 - u - v;
        double c[2] = {pos[u], pos[v]};
        const char cu = char('I' + u), cv = char('I' + v);
        if (on(cu) || on(cv)) {
            if (absArc) { if (on(cu)) c[0] = get(cu) * unit + off[u]; if (on(cv)) c[1] = get(cv) * unit + off[v]; }
            else { if (on(cu)) c[0] += get(cu) * unit; if (on(cv)) c[1] += get(cv) * unit; }
        } else if (on('R')) {
            const double r = get('R') * unit, dx = t[u] - pos[u], dy = t[v] - pos[v], d = std::hypot(dx, dy);
            if (d < 1e-9) { Skip(L"Arcs that can't be worked out"); std::memcpy(pos, t, sizeof pos); return !endsHere; }
            const double hh = std::sqrt(std::max(0.0, r * r - d * d / 4)) * ((motion == 2) == (r > 0) ? 1 : -1);
            c[0] = (pos[u] + t[u]) / 2 + hh * dy / d;
            c[1] = (pos[v] + t[v]) / 2 - hh * dx / d;
        } else { Skip(L"Arcs that can't be worked out"); Flush(line); To(t, as, std::max(de, 0.0), line); return !endsHere; }
        Arc(t, motion == 2, c, u, v, w, on('P') && !print ? get('P') : 1, as, std::max(de, 0.0), line);
        return !endsHere;
    }
};

// One value per filament: the same one once, amounts added up.
std::wstring Each(const std::string& s, bool add) {
    std::vector<std::string> v;
    double sum = 0;
    size_t n = 0;
    for (size_t a = 0; a <= s.size();) {
        const size_t b = std::min(s.find_first_of(",;", a), s.size());
        const std::string t = Trim(s.c_str() + a, s.c_str() + b);
        if (!t.empty()) { ++n; sum += std::atof(t.c_str()); if (std::find(v.begin(), v.end(), t) == v.end()) v.push_back(t); }
        a = b + 1;
    }
    if (add && n > 1) return Format(L"%.2f", sum);
    std::string o;
    for (auto& t : v) o += (o.empty() ? "" : ", ") + t;
    return FromFileBytes(o);
}
std::wstring Dur(const std::string& s) {   // Cura gives seconds
    if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos) return FromFileBytes(s);
    const long t = std::lround(std::atof(s.c_str()));
    return t >= 3600 ? Format(L"%ldh %ldm", t / 3600, t / 60 % 60) : t >= 60 ? Format(L"%ldm %lds", t / 60, t % 60) : Format(L"%lds", t);
}
} // namespace

bool LoadGcode(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile f;
    if (!f.Open(path) || !f.Size()) { err = L"cannot read the file"; return false; }
    const char *a = reinterpret_cast<const char*>(f.Data()), *b = a + f.Size();
    std::string unpacked;
    const bool binary = f.Size() > 10 && !std::memcmp(a, "GCDE", 4);
    if (binary) {
        if (!Unpack(f.Data(), f.Size(), unpacked, err, ctx)) return false;
        a = unpacked.data(); b = a + unpacked.size();
    } else if (std::memchr(a, 0, size_t(std::min<ptrdiff_t>(b - a, 4096)))) { err = L"not G-code"; return false; }   // .nc is also NetCDF
    // Very large files: the shortest moves are joined, so that the whole job is still there.
    std::unique_ptr<Reader> r;
    double joined = 0;
    for (double join : {0.0, 0.1, 0.3, 1.0}) {
        r = std::make_unique<Reader>(a, b, joined = join, ctx);
        if (!r->Run(err)) return false;
        if (!r->tooMany) break;
    }
    if (!r->moves) { err = L"no moves in the file"; return false; }
    if (!r->print && r->feed.segs.empty()) { err = L"no work in the file, only moves"; return false; }
    if (r->Lost() > r->moves / 4 + 1) { err = L"a program that works out its moves while it runs"; return false; }   // the text says more than a few stray lines

    auto tp = std::make_shared<Toolpath>();
    tp->print = r->print;
    const double scale = r->sawInch && !r->sawMm ? 1 / 25.4 : 1;
    s.units = scale == 1 ? L"mm" : L"inches";
    s.upAxis = L"Z up";
    if (r->print) {
        tp->steps = std::move(r->steps);
        for (auto* k : r->All()) k->end.resize(tp->steps.size(), uint32_t(k->segs.size()));
        for (auto& k : r->kinds) {
            if (k.segs.empty()) continue;
            for (auto& g : k.segs) g.rgba = k.rgba;
            const int part = s.AddPart(k.key.empty() && r->kinds.size() > 1 ? L"Start and end" : k.name);   // before the slicer names a kind
            tp->runs.push_back({part, false, std::move(k.segs), std::move(k.end)});
        }
    } else {
        // A milling program has no layers: the slider goes through its lines.
        const size_t n = r->feed.segs.size() + r->rapid.segs.size(), steps = std::min<size_t>(n, 1000);
        size_t i = 0, j = 0;
        for (size_t k = 1; k <= steps; ++k) {
            const size_t to = n * k / steps;
            uint32_t line = 0;
            while (i + j < to) {
                const bool cut = j >= r->rapidLine.size() || (i < r->feedLine.size() && r->feedLine[i] <= r->rapidLine[j]);
                line = cut ? r->feedLine[i++] : r->rapidLine[j++];
            }
            r->feed.end.push_back(uint32_t(i));
            r->rapid.end.push_back(uint32_t(j));
            tp->steps.push_back({0, line});
        }
        // Deeper cuts are darker.
        float top = -1e30f, low = 1e30f;
        for (auto& g : r->feed.segs) for (float y : {g.a[1], g.b[1]}) { top = std::max(top, y); low = std::min(low, y); }
        if (low < 0 && top > 0) top = 0;
        for (auto& g : r->feed.segs) {
            const float t = top > low ? std::clamp((top - std::min(g.a[1], g.b[1])) / (top - low), 0.f, 1.f) : 0.f;
            auto mix = [&](int x, int y) { return uint32_t(std::lround(x + (y - x) * t)); };
            g.rgba = mix(0xF2, 0xC8) | mix(0xB5, 0x4A) << 8 | mix(0x4A, 0x3A) << 16 | 0xFF000000u;
        }
        if (!r->feed.segs.empty()) { const int part = s.AddPart(L"Cutting"); tp->runs.push_back({part, true, std::move(r->feed.segs), std::move(r->feed.end)}); }
    }
    if (!r->rapid.segs.empty() || (r->print && !r->feed.segs.empty())) {
        tp->travel = s.AddPart(r->print ? L"Travel" : L"Rapid moves");
        for (auto* k : {&r->rapid, &r->feed}) {
            if (k->segs.empty()) continue;
            for (auto& g : k->segs) g.rgba = Rgb(0x5C93D1);
            tp->runs.push_back({tp->travel, true, std::move(k->segs), std::move(k->end)});
        }
    }
    // ---- size: of the work, and for the camera without the lines a printer draws beside it to get going
    for (int k = 0; k < 3; ++k) { s.bmin[k] = s.fmin[k] = 1e30f; s.bmax[k] = s.fmax[k] = -1e30f; }
    const bool work = tp->runs.front().part != tp->travel;
    auto grow = [&](bool frame, float* l, float* h) {
        bool any = false;
        for (auto& g : tp->runs) {
            const std::wstring& n = s.parts[size_t(g.part)];
            if (work && g.part == tp->travel) continue;
            if (frame && (n == L"Start and end" || n.find(L"kirt") != std::wstring::npos)) continue;
            for (auto& q : g.segs) {
                const float w = Whole(q.w) / 2, t = Whole(q.h) / 2;   // the material around the line
                for (const float* p : {q.a, q.b}) { any = true; for (int k = 0; k < 3; ++k) { const float e = k == 1 ? t : w; l[k] = std::min(l[k], p[k] - e); h[k] = std::max(h[k], p[k] + e); } }
            }
        }
        return any;
    };
    for (auto& g : tp->runs) { if (scale != 1) for (auto& q : g.segs) for (int k = 0; k < 3; ++k) { q.a[k] = float(q.a[k] * scale); q.b[k] = float(q.b[k] * scale); }
        if (scale != 1) for (auto& q : g.segs) { q.w = Half(float(Whole(q.w) * scale)); q.h = Half(float(Whole(q.h) * scale)); }
        g.count = uint32_t(g.segs.size()); }
    grow(false, s.bmin, s.bmax);
    if (!grow(true, s.fmin, s.fmax)) { std::memcpy(s.fmin, s.bmin, sizeof s.fmin); std::memcpy(s.fmax, s.bmax, sizeof s.fmax); }

    // ---- words
    About ab;
    ab.Scan(a, a + std::min<ptrdiff_t>(b - a, 256 << 10));
    if (b - a > 256 << 10) ab.Scan(b - std::min<ptrdiff_t>(b - a - (256 << 10), 512 << 10), b);
    s.format = binary ? L"G-code (binary)" : L"G-code";
    s.creator = FromFileBytes(ab.by);
    auto row = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) s.info.push_back({k, v}); };
    row(L"Made by", s.creator);
    if (r->print) {
        row(L"Printer", FromFileBytes(ab.printer));
        row(L"Printing time", Dur(ab.time));
        std::wstring fil = Each(ab.type, false), used = Each(ab.filament, true);
        if (ab.inMm && !used.empty()) used += L" mm";
        if (std::wstring g = Each(ab.grams, true); !g.empty() && _wtof(g.c_str()) > 0) used += (used.empty() ? L"" : L", ") + g + L" g";
        row(L"Filament", fil + (fil.empty() || used.empty() ? L"" : L" · ") + used);
        const std::wstring lh = FromFileBytes(ab.height);
        row(L"Layer height", lh.empty() ? lh : lh.find(L"mm") == std::wstring::npos ? lh + L" mm" : lh);
        row(L"Nozzle", ab.nozzle.empty() ? L"" : Each(ab.nozzle, false) + L" mm");
        row(L"Layers from", r->tagged ? L"The slicer's comments" : L"The heights at which material is laid down");
    }
    if (r->tools.size() > 1) row(L"Tools", std::to_wstring(r->tools.size()));
    row(L"Lines", std::to_wstring(r->lines));
    if (joined > 0) row(L"Simplified", r->tooMany ? Format(L"Only the first %zu million moves are shown", kMaxMoves >> 20) : Format(L"Moves shorter than %g mm are joined", joined));
    if (r->offsets.size() > 1) r->skipped[L"Several work offsets (G54 to G59): drawn on top of each other"] = r->offsets.size();
    if (!r->skipped.empty()) {
        std::vector<std::pair<std::wstring, std::wstring>> rows;
        for (auto& k : r->skipped) rows.push_back({k.first, Format(L"%llu \u00D7", (unsigned long long)k.second)});
        s.infoLists.push_back({L"Not followed", std::move(rows)});
    }
    Material m;
    for (float& v : m.base) v = 1;
    m.roughness = 0.55f;
    s.materials.push_back(m);
    m.unlit = true;
    s.materials.push_back(m);
    s.path = std::move(tp);
    return true;
}

} // namespace glimpse::model
