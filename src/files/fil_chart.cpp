// Pluto "files" module - DrawingML charts drawn from the values saved in them: columns, bars, lines, areas, pies, rings, points and radar.
#include "fil_sheet.h"
#include "fil_slides.h"

namespace glimpse::fil::slides {
namespace {

using namespace opc;
constexpr double kPi = 3.14159265358979323846;

struct Series {
    std::wstring name;
    std::vector<std::wstring> cats;
    std::vector<double> vals, xs, sizes;      // NaN: no value there
    std::wstring format;
    Fill fill;
    Stroke line;
    bool lineSet = false, marker = false, labels = false, percent = false;
    std::map<int, Fill> points;
};
struct Group { std::string kind; bool flat = false, second = false; int stack = 0; double hole = 0, gap = 1.5, overlap = 0; std::vector<Series> s; };   // stack: 0 side by side 1 stacked 2 to 100 %
struct Axis { bool shown = true, grid = false, reversed = false, right = false; double lo = NAN, hi = NAN, step = NAN, log = 0; std::wstring format, title; };

class Charter {
public:
    Charter(const Tree& t, D2D1_RECT_F r, const ChartStyle& st, std::vector<Shape>& out) : t_(t), r_(r), st_(st), out_(out) {}

    bool Draw() {
        const uint32_t root = t_.Root(), chart = t_.Kid(root, "chart"), plot = t_.Kid(chart, "plotArea");
        if (!plot) return false;
        ReadGroups(plot);
        size_t n = 0;
        for (auto& g : groups_) n += g.s.size();
        if (!n) return false;
        w_ = r_.right - r_.left;
        h_ = r_.bottom - r_.top;
        if (w_ < 30 || h_ < 30) return false;
        size_ = std::clamp(std::min(w_ / 45, h_ / 24), 7.f, 12.f);
        if (const auto v = t_.At(t_.Path(root, {"txPr", "p", "pPr", "defRPr"}), "sz"); !v.empty()) size_ = float(std::clamp(Num(v) / 100, 5.0, 40.0));
        Fill back;
        Stroke edge;
        const uint32_t sp = t_.Kid(root, "spPr");
        st_.fill(sp, back);
        st_.line(t_.Kid(sp, "ln"), edge);
        if (back.kind != Fill::None || edge.fill.kind != Fill::None) Box(r_, back, edge);
        D2D1_RECT_F in = D2D1::RectF(r_.left + 8, r_.top + 6, r_.right - 8, r_.bottom - 6);
        Title(chart, in);
        Legend(chart, in);
        if (const uint32_t p = t_.Kid(plot, "spPr")) plotBox_ = p;
        const std::string& k = groups_[0].kind;
        if (k == "pie" || k == "doughnut") Pie(groups_[0], in);
        else if (k == "radar") Radar(groups_[0], in);
        else Plot(in);
        return true;
    }

private:
    // ---------------------------------------------------------------- reading
    std::vector<uint32_t> Kids(uint32_t n, std::string_view name) const { std::vector<uint32_t> v; for (uint32_t k = n ? t_[n].kid : 0; k; k = t_[k].next) if (t_.Name(k) == name) v.push_back(k); return v; }
    std::string V(uint32_t n, std::string_view kid) const { return t_.At(t_.Kid(n, kid), "val"); }
    bool Yes(uint32_t n, std::string_view kid) const { const uint32_t k = t_.Kid(n, kid); if (!k) return false; const auto v = t_.At(k, "val"); return v.empty() || v == "1" || v == "true"; }
    uint32_t Cache(uint32_t n) const {   // cat, val, tx: the values saved from the workbook
        for (const char* ref : {"numRef", "strRef", "multiLvlStrRef"}) if (const uint32_t r = t_.Kid(n, ref)) for (const char* c : {"numCache", "strCache", "multiLvlStrCache"}) if (const uint32_t k = t_.Kid(r, c)) return !strcmp(c, "multiLvlStrCache") ? t_.Kid(k, "lvl") : k;
        for (const char* c : {"numLit", "strLit"}) if (const uint32_t k = t_.Kid(n, c)) return k;
        return 0;
    }
    std::wstring Text(uint32_t n) const { std::string s; if (n) t_.Words(n, s); return Wide(s); }
    std::vector<double> Numbers(uint32_t n, std::wstring* format = nullptr) const {
        std::vector<double> v;
        const uint32_t c = Cache(n);
        if (format) *format = Text(t_.Kid(c, "formatCode"));
        const int count = std::clamp(atoi(V(c, "ptCount").c_str()), 0, 20000);
        v.assign(size_t(count), NAN);
        for (uint32_t p : Kids(c, "pt")) { const int i = atoi(t_.At(p, "idx").c_str()); if (i >= 0 && i < 20000) { if (size_t(i) >= v.size()) v.resize(size_t(i) + 1, NAN); std::string s; if (const uint32_t x = t_.Kid(p, "v")) t_.Words(x, s); char* e = nullptr; const double d = strtod(s.c_str(), &e); if (e != s.c_str() && std::isfinite(d)) v[size_t(i)] = d; } }
        return v;
    }
    std::vector<std::wstring> Names(uint32_t n) const {
        std::vector<std::wstring> v;
        const uint32_t c = Cache(n);
        const std::wstring f = Text(t_.Kid(c, "formatCode"));
        for (uint32_t p : Kids(c, "pt")) {
            const int i = atoi(t_.At(p, "idx").c_str());
            if (i < 0 || i >= 20000) continue;
            if (size_t(i) >= v.size()) v.resize(size_t(i) + 1);
            std::wstring s = Text(t_.Kid(p, "v"));
            if (t_.Name(c) == "numCache" && !f.empty() && f != L"General") { wchar_t* e = nullptr; const double d = wcstod(s.c_str(), &e); if (e != s.c_str() && !*e) s = sheet::FormatNumber(d, f, false); }
            v[size_t(i)] = s;
        }
        return v;
    }
    void ReadGroups(uint32_t plot) {
        std::map<std::string, Axis> axes;
        std::vector<std::string> values;   // ids of the value axes, in order
        for (uint32_t k = t_[plot].kid; k; k = t_[k].next) {
            const auto name = t_.Name(k);
            if (name != "valAx" && name != "catAx" && name != "dateAx" && name != "serAx") continue;
            Axis a;
            a.shown = !Yes(k, "delete");
            a.grid = t_.Kid(k, "majorGridlines") != 0;
            const uint32_t sc = t_.Kid(k, "scaling");
            a.reversed = V(sc, "orientation") == "maxMin";
            if (const auto v = V(sc, "min"); !v.empty()) a.lo = Num(v);
            if (const auto v = V(sc, "max"); !v.empty()) a.hi = Num(v);
            if (const auto v = V(sc, "logBase"); !v.empty()) a.log = Num(v);
            if (const auto v = V(k, "majorUnit"); !v.empty()) a.step = Num(v);
            a.right = V(k, "axPos") == "r";
            if (V(k, "tickLblPos") == "none") a.shown = false;
            if (const uint32_t f = t_.Kid(k, "numFmt"); f && !On(t_[f].attrs, "sourceLinked")) a.format = Wide(t_.At(f, "formatCode"));
            a.title = Text(t_.Path(k, {"title", "tx", "rich"}));
            const std::string id = V(k, "axId");
            axes[id] = a;
            if (name == "valAx") values.push_back(id); else if (name != "serAx" && cat_.title.empty() && !haveCat_) { cat_ = a; haveCat_ = true; }
        }
        int colour = 0;
        for (uint32_t k = t_[plot].kid; k; k = t_[k].next) {
            std::string name(t_.Name(k));
            if (name.size() < 6 || !name.ends_with("Chart")) continue;
            Group g;
            name.resize(name.size() - 5);
            if (name.ends_with("3D")) name.resize(name.size() - 2);
            g.kind = name == "ofPie" ? "pie" : name == "stock" ? "line" : name;
            if (g.kind != "bar" && g.kind != "line" && g.kind != "area" && g.kind != "pie" && g.kind != "doughnut" && g.kind != "scatter" && g.kind != "bubble" && g.kind != "radar") continue;
            g.flat = V(k, "barDir") == "bar";
            const auto stack = V(k, "grouping");
            g.stack = stack == "stacked" ? 1 : stack == "percentStacked" ? 2 : 0;
            if (const auto v = V(k, "gapWidth"); !v.empty()) g.gap = std::clamp(Num(v) / 100, 0.0, 5.0);
            if (const auto v = V(k, "overlap"); !v.empty()) g.overlap = std::clamp(Num(v) / 100, -1.0, 1.0);
            if (g.kind == "doughnut") g.hole = std::clamp(Num(V(k, "holeSize"), 50) / 100, 0.1, 0.9);
            const bool vary = Yes(k, "varyColors");
            const auto style = V(k, "scatterStyle");
            for (uint32_t id : Kids(k, "axId")) { const auto v = t_.At(id, "val"); if (values.size() > 1 && v == values[1]) g.second = true; if (!values.empty() && g.kind == "scatter" && v == values[0] && values.size() == 2) g.second = false; }
            if (g.kind == "scatter" || g.kind == "bubble") g.second = false;
            const uint32_t all = t_.Kid(k, "dLbls");
            for (uint32_t s : Kids(k, "ser")) {
                if (g.s.size() >= 255) break;
                Series x;
                const uint32_t tx = t_.Kid(s, "tx");
                x.name = Text(t_.Kid(tx, "v"));
                if (x.name.empty()) for (uint32_t p : Kids(Cache(tx), "pt")) x.name += (x.name.empty() ? L"" : L" ") + Text(t_.Kid(p, "v"));
                x.cats = Names(t_.Kid(s, "cat"));
                x.vals = Numbers(t_.Kid(s, t_.Kid(s, "yVal") ? "yVal" : "val"), &x.format);
                x.xs = Numbers(t_.Kid(s, "xVal"));
                x.sizes = Numbers(t_.Kid(s, "bubbleSize"));
                const auto idx = V(s, "idx");
                x.fill.kind = Fill::Solid;
                x.fill.color = Palette(idx.empty() ? colour : atoi(idx.c_str()));
                ++colour;
                const uint32_t sp = t_.Kid(s, "spPr"), ln = t_.Kid(sp, "ln");
                Fill f;
                if (st_.fill(sp, f)) x.fill = f;
                x.line.width = 2.4f;
                x.line.fill = {};
                if (ln) { st_.line(ln, x.line); x.lineSet = t_.Kid(ln, "noFill") || t_.Kid(ln, "solidFill") || t_.Kid(ln, "gradFill"); }
                if (g.kind == "line" || g.kind == "scatter" || g.kind == "radar") {
                    if (!x.lineSet) { if (g.kind == "scatter" && style == "marker") x.line.fill = {}; else { x.line.fill.kind = Fill::Solid; x.line.fill.color = Palette(idx.empty() ? colour - 1 : atoi(idx.c_str())); } }
                    const auto sym = V(t_.Kid(s, "marker"), "symbol");
                    x.marker = sym.empty() ? g.kind == "scatter" || (g.kind == "line" && Yes(k, "marker")) : sym != "none";
                    x.fill = x.line.fill;
                    if (Fill m; st_.fill(t_.Path(s, {"marker", "spPr"}), m) && m.kind == Fill::Solid) x.fill = m;
                    else if (x.fill.kind == Fill::None) { x.fill.kind = Fill::Solid; x.fill.color = Palette(idx.empty() ? colour - 1 : atoi(idx.c_str())); }
                }
                const bool pie = g.kind == "pie" || g.kind == "doughnut";
                if ((pie && (vary || !t_.Kid(k, "varyColors"))) || (vary && g.kind == "bar" && Kids(k, "ser").size() == 1)) for (size_t i = 0; i < x.vals.size() && i < 2000; ++i) { x.points[int(i)].kind = Fill::Solid; x.points[int(i)].color = Palette(int(i)); }
                for (uint32_t p : Kids(s, "dPt")) if (Fill q; st_.fill(t_.Kid(p, "spPr"), q)) x.points[atoi(V(p, "idx").c_str())] = q;
                const uint32_t l = t_.Kid(s, "dLbls") ? t_.Kid(s, "dLbls") : all;
                x.labels = Yes(l, "showVal");
                x.percent = Yes(l, "showPercent");
                if (const uint32_t f2 = t_.Kid(l, "numFmt"); f2 && !On(t_[f2].attrs, "sourceLinked")) x.format = Wide(t_.At(f2, "formatCode"));
                if (!x.vals.empty()) g.s.push_back(std::move(x));
            }
            if (!g.s.empty()) groups_.push_back(std::move(g));
        }
        if (!values.empty()) val_ = axes[values[0]];
        if (values.size() > 1) { val2_ = axes[values[1]]; if (groups_.size() && (groups_[0].kind == "scatter" || groups_[0].kind == "bubble")) { cat_ = val_; val_ = val2_; } }
    }
    uint32_t Palette(int i) const {
        const uint32_t c = st_.accent[size_t(std::max(0, i)) % 6];
        const int round = std::max(0, i) / 6;
        if (!round) return c;
        const float k = round % 2 ? 0.6f : 1.f;   // the next six darker, then lighter
        uint32_t o = 0;
        for (int s = 16; s >= 0; s -= 8) { const float u = float(c >> s & 255); o |= uint32_t(round % 2 ? u * k : u + (255 - u) * 0.4f) << s; }
        return o;
    }

    // ---------------------------------------------------------------- drawing
    void Box(D2D1_RECT_F r, const Fill& f, const Stroke& l) {
        Shape s;
        s.r = r;
        s.fill = f;
        s.line = l;
        s.outline = shape::Preset("rect", {}, (r.right - r.left) * 9525.0, (r.bottom - r.top) * 9525.0);
        out_.push_back(std::move(s));
    }
    // points in chart coordinates; the shape covers the whole chart
    void Draw(shape::Path p, const Fill& f, const Stroke& l) {
        if (p.cmds.empty()) return;
        Shape s;
        s.r = r_;
        s.fill = f;
        s.line = l;
        if (f.kind == Fill::None) p.fill = '0';
        for (auto& c : p.cmds) for (int i = 0; i < 6; ++i) c.v[i] -= i % 2 ? r_.top : r_.left;
        s.outline.text = D2D1::RectF(0, 0, w_, h_);
        s.outline.paths.push_back(std::move(p));
        out_.push_back(std::move(s));
    }
    static Fill Solid(uint32_t c, float a = 1) { Fill f; f.kind = Fill::Solid; f.color = c; f.alpha = a; return f; }
    void Line(float x1, float y1, float x2, float y2, float alpha) { shape::Path p; p.cmds = {{'M', {x1, y1}}, {'L', {x2, y2}}}; Stroke s; s.fill = Solid(st_.text, alpha); s.width = 0.75f; Draw(p, {}, s); }
    void Say(const std::wstring& text, D2D1_RECT_F r, int align, int anchor, float size, bool bold = false, uint32_t color = kNone, float turn = 0) {
        if (text.empty() || out_.size() > 15000) return;
        Shape s;
        s.r = r;
        s.turn = turn;
        s.anchor = uint8_t(anchor);
        for (float& i : s.inset) i = 0;
        Block b;
        b.text = text;
        for (auto& c : b.text) if (c < L' ' || c == 0xFFFC) c = L' ';
        b.align = uint8_t(align);
        page::Look l;
        l.font = st_.font;
        l.size = size;
        l.bold = bold;
        l.color = color == kNone ? st_.text : color;
        b.runs.push_back({0, uint32_t(b.text.size()), l});
        s.wrap = align == 1 && turn == 0 && r.right - r.left > size * 4;
        s.text.push_back(std::move(b));
        out_.push_back(std::move(s));
    }
    float Dip(float pt) const { return pt * 96 / 72 * 1.25f; }
    float Wide(const std::wstring& s) const { return float(s.size()) * size_ * 0.75f; }
    static std::wstring Wide(const std::string& s) { return opc::Wide(s); }

    void Title(uint32_t chart, D2D1_RECT_F& in) {
        const uint32_t t = t_.Kid(chart, "title");
        std::wstring s = Text(t_.Path(t, {"tx", "rich"}));
        if (s.empty() && t) for (uint32_t p : Kids(Cache(t_.Kid(t, "tx")), "pt")) s += Text(t_.Kid(p, "v"));
        size_t n = 0;
        for (auto& g : groups_) n += g.s.size();
        if (s.empty() && !Yes(chart, "autoTitleDeleted") && n == 1 && (t || groups_[0].kind == "pie")) s = groups_[0].s[0].name;
        if (s.empty()) return;
        float size = size_ * 1.35f;
        if (const uint32_t r = t_.Find(t, "defRPr")) if (const auto v = t_.At(r, "sz"); !v.empty()) size = float(std::clamp(Num(v) / 100, 5.0, 60.0));
        if (const uint32_t r = t_.Find(t, "rPr")) if (const auto v = t_.At(r, "sz"); !v.empty()) size = float(std::clamp(Num(v) / 100, 5.0, 60.0));
        const float lines = std::ceil(float(s.size()) * size * 0.72f / std::max(1.f, in.right - in.left)), h = Dip(size) * std::clamp(lines, 1.f, 3.f);
        Say(s, D2D1::RectF(in.left, in.top, in.right, in.top + h), 1, 0, size);
        in.top += h + 4;
    }
    void Legend(uint32_t chart, D2D1_RECT_F& in) {
        const uint32_t l = t_.Kid(chart, "legend");
        if (!l) return;
        std::vector<std::pair<std::wstring, Fill>> e;
        const bool pie = groups_[0].kind == "pie" || groups_[0].kind == "doughnut";
        if (pie) { const Series& s = groups_[0].s[0]; for (size_t i = 0; i < s.vals.size() && i < 60; ++i) { const auto p = s.points.find(int(i)); e.push_back({i < s.cats.size() ? s.cats[i] : std::to_wstring(i + 1), p == s.points.end() ? s.fill : p->second}); } }
        else for (auto& g : groups_) for (auto& s : g.s) e.push_back({s.name.empty() ? L"Series " + std::to_wstring(e.size() + 1) : s.name, (g.kind == "line" || g.kind == "radar") && s.line.fill.kind != Fill::None ? s.line.fill : s.fill});
        for (uint32_t d : Kids(l, "legendEntry")) if (Yes(d, "delete")) if (const size_t i = size_t(atoi(V(d, "idx").c_str())); i < e.size()) e[i].first.clear();
        std::erase_if(e, [](auto& x) { return x.first.empty(); });
        if (e.empty()) return;
        const auto pos = V(l, "legendPos");
        const float row = Dip(size_), box = size_ * 0.9f;
        auto item = [&](float x, float y, float w, auto& q) { Box(D2D1::RectF(x, y + (row - box) / 2, x + box, y + (row + box) / 2), q.second, {}); Say(q.first, D2D1::RectF(x + box + 4, y, x + w, y + row), 0, 1, size_); };
        if (pos == "b" || pos == "t") {
            float wide = 0;
            for (auto& q : e) wide = std::max(wide, Wide(q.first) + box + 16);
            const float W = in.right - in.left;
            wide = std::min(wide, W);
            const int cols = std::max(1, int(W / wide)), rows = std::min(int((e.size() + size_t(cols) - 1) / size_t(cols)), std::max(1, int((in.bottom - in.top) * 0.35f / row)));
            const float y0 = pos == "b" ? in.bottom - row * float(rows) : in.top;
            for (int r = 0; r < rows; ++r) {
                const int here = std::min(cols, int(e.size()) - r * cols);
                const float x0 = in.left + (W - wide * float(here)) / 2;
                for (int c = 0; c < here; ++c) item(x0 + wide * float(c), y0 + row * float(r), wide - 6, e[size_t(r * cols + c)]);
            }
            if (pos == "b") in.bottom = y0 - 6; else in.top = y0 + row * float(rows) + 6;
            return;
        }
        float wide = 0;
        for (auto& q : e) wide = std::max(wide, Wide(q.first) + box + 10);
        wide = std::min(wide, (in.right - in.left) * 0.35f);
        const int rows = std::min(int(e.size()), std::max(1, int((in.bottom - in.top) / row)));
        const float x = pos == "l" ? in.left : in.right - wide, y = pos == "tr" ? in.top : (in.top + in.bottom - row * float(rows)) / 2;
        for (int r = 0; r < rows; ++r) item(x, y + row * float(r), wide, e[size_t(r)]);
        if (pos == "l") in.left += wide + 8; else in.right -= wide + 8;
    }
    static std::wstring Number(double v, const std::wstring& f) { return sheet::FormatNumber(std::fabs(v) < 1e-12 ? 0 : v, f.empty() ? L"General" : f, false); }

    struct Scale { double lo = 0, hi = 1, step = 0.2, log = 0; double At(double v) const { return log > 1 ? (v > 0 ? (std::log(v) - std::log(lo)) / (std::log(hi) - std::log(lo)) : 0) : (v - lo) / (hi - lo); } };
    static Scale Fit(double lo, double hi, const Axis& a, bool zero, int most) {
        Scale s;
        if (!(lo <= hi)) { lo = 0; hi = 1; }
        if (a.log > 1) {
            s.log = a.log;
            s.lo = std::isfinite(a.lo) && a.lo > 0 ? a.lo : std::pow(a.log, std::floor(std::log(std::max(lo, 1e-9)) / std::log(a.log)));
            s.hi = std::isfinite(a.hi) && a.hi > s.lo ? a.hi : std::pow(a.log, std::ceil(std::log(std::max(hi, s.lo * a.log)) / std::log(a.log)));
            return s;
        }
        if (zero || (lo > 0 && lo < hi * 5 / 6)) lo = std::min(lo, 0.0);
        if (zero || (hi < 0 && hi > lo * 5 / 6)) hi = std::max(hi, 0.0);
        if (hi == lo) { hi += std::fabs(hi) > 0 ? std::fabs(hi) : 1; }
        const double a0 = std::isfinite(a.lo) ? a.lo : lo, a1 = std::isfinite(a.hi) ? a.hi : hi, raw = std::max(1e-300, (a1 > a0 ? a1 - a0 : 1) / most), p = std::pow(10, std::floor(std::log10(raw))), m = raw / p;
        s.step = std::isfinite(a.step) && a.step > 0 && (a1 - a0) / a.step < 200 ? a.step : p * (m <= 1 ? 1 : m <= 2 ? 2 : m <= 5 ? 5 : 10);
        s.lo = std::isfinite(a.lo) ? a.lo : std::floor(lo / s.step + 1e-9) * s.step;
        s.hi = std::isfinite(a.hi) ? a.hi : std::ceil(hi / s.step - 1e-9) * s.step;
        if (!std::isfinite(a.hi) && hi > 0 && (s.hi - hi) < (s.hi - s.lo) * 0.03) s.hi += s.step;
        if (!(s.hi > s.lo)) s.hi = s.lo + s.step;
        return s;
    }
    static std::vector<double> Ticks(const Scale& s) {
        std::vector<double> v;
        if (s.log > 1) for (double x = s.lo; x <= s.hi * 1.0001 && v.size() < 60; x *= s.log) v.push_back(x);
        else for (int i = 0; i < 250; ++i) { const double x = s.lo + s.step * i; if (x > s.hi + s.step * 1e-6) break; v.push_back(x); }
        return v;
    }

    void Plot(D2D1_RECT_F in) {
        const bool xy = groups_[0].kind == "scatter" || groups_[0].kind == "bubble", flat = groups_[0].kind == "bar" && groups_[0].flat;
        size_t n = 0;
        double lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY}, xlo = INFINITY, xhi = -INFINITY;
        bool zero[2] = {}, hundred[2] = {}, used[2] = {};
        bool bars = false;
        std::vector<std::wstring> cats;
        for (auto& g : groups_) {
            const int a = g.second;
            used[a] = true;
            if (g.kind == "bar" || g.kind == "area") zero[a] = true;
            if (g.kind == "bar") bars = true;
            if (g.stack == 2) hundred[a] = true;
            size_t m = 0;
            for (auto& s : g.s) { m = std::max(m, s.vals.size()); if (s.cats.size() > cats.size()) cats = s.cats; }
            n = std::max(n, m);
            for (size_t i = 0; i < m; ++i) {
                double up = 0, down = 0, sum = 0;
                for (auto& s : g.s) if (i < s.vals.size() && std::isfinite(s.vals[i])) sum += std::fabs(s.vals[i]);
                for (auto& s : g.s) {
                    if (i >= s.vals.size() || !std::isfinite(s.vals[i])) continue;
                    double v = s.vals[i];
                    if (g.stack == 2) v = sum ? v / sum : 0;
                    if (g.stack) { (v < 0 ? down : up) += v; v = v < 0 ? down : up; }
                    lo[a] = std::min(lo[a], v);
                    hi[a] = std::max(hi[a], v);
                    if (xy) { const double x = i < s.xs.size() && std::isfinite(s.xs[i]) ? s.xs[i] : double(i + 1); xlo = std::min(xlo, x); xhi = std::max(xhi, x); }
                }
            }
        }
        n = std::max(n, cats.size());
        if (!n) return;
        if (!used[0]) { lo[0] = lo[1]; hi[0] = hi[1]; }
        const float row = Dip(size_);
        const float ph = in.bottom - in.top, pw = in.right - in.left;
        const int most = std::clamp(int((flat ? pw / (size_ * 6) : ph / (row * 1.6f))), 2, 10);
        const Axis* ax[2] = {&val_, &val2_};
        Scale sc[2];
        std::wstring fmt[2];
        for (int a = 0; a < 2; ++a) {
            sc[a] = Fit(lo[a], hi[a], *ax[a], zero[a], most);
            if (hundred[a]) { if (!std::isfinite(ax[a]->hi)) sc[a].hi = std::min(sc[a].hi, 1.0); if (!std::isfinite(ax[a]->lo)) sc[a].lo = std::max(sc[a].lo, -1.0); }
            fmt[a] = ax[a]->format;
            if (fmt[a].empty()) { if (hundred[a]) fmt[a] = L"0%"; else for (auto& g : groups_) if (int(g.second) == a && !g.s.empty()) { fmt[a] = g.s[0].format; break; } }
        }
        Scale xs = xy ? Fit(xlo, xhi, cat_, false, std::clamp(int(pw / (size_ * 6)), 2, 10)) : Scale{};
        // room for the names along the axes
        auto widest = [&](int a) { float w = 0; for (double v : Ticks(sc[a])) w = std::max(w, Wide(Number(v, fmt[a]))); return w + 6; };
        if (!val_.title.empty() && !flat) { Say(val_.title, D2D1::RectF(in.left + row / 2 - ph / 2, (in.top + in.bottom - row) / 2, in.left + row / 2 + ph / 2, (in.top + in.bottom + row) / 2), 1, 1, size_, true, kNone, 270); in.left += row + 2; }
        const std::wstring& below = flat ? val_.title : cat_.title;
        if (!below.empty()) { Say(below, D2D1::RectF(in.left, in.bottom - row, in.right, in.bottom), 1, 1, size_, true); in.bottom -= row; }
        D2D1_RECT_F p = in;
        float names = 0;
        for (auto& c : cats) names = std::max(names, Wide(c));
        bool tilt = false;
        if (flat) { if (cat_.shown) p.left += std::min(names + 8, (in.right - in.left) * 0.4f); if (val_.shown) p.bottom -= row; }
        else {
            if (val_.shown && used[0]) (val_.right ? p.right : p.left) += val_.right ? -widest(0) : widest(0);
            if (used[1] && val2_.shown && !xy) p.right -= widest(1);
            if (cat_.shown) {
                const float slot = (p.right - p.left) / float(n);
                tilt = !xy && names > slot * 1.9f && slot > size_ * 1.4f && names > size_ * 4;
                p.bottom -= tilt ? std::min(names + 6, (in.bottom - in.top) * 0.35f) : !xy && names > slot * 0.95f && slot > size_ * 4 ? row * 2 : row;
            }
        }
        if (p.right - p.left < 10 || p.bottom - p.top < 10) return;
        Fill back;
        Stroke edge;
        st_.fill(plotBox_, back);
        st_.line(t_.Kid(plotBox_, "ln"), edge);
        if (back.kind != Fill::None || edge.fill.kind != Fill::None) Box(p, back, edge);
        const float W = p.right - p.left, H = p.bottom - p.top;
        auto along = [&](double v, int a) { double k = std::clamp(sc[a].At(v), -0.02, 1.02); if (ax[a]->reversed) k = 1 - k; return flat ? p.left + float(k) * W : p.bottom - float(k) * H; };
        for (int a = 0; a < 2; ++a) {
            if (!used[a] || (a == 1 && xy)) continue;
            for (double v : Ticks(sc[a])) {
                const float q = along(v, a);
                if (ax[a]->grid) { if (flat) Line(q, p.top, q, p.bottom, 0.15f); else Line(p.left, q, p.right, q, 0.15f); }
                if (!ax[a]->shown) continue;
                const std::wstring s = Number(v, fmt[a]);
                if (flat) Say(s, D2D1::RectF(q - 60, p.bottom + 2, q + 60, p.bottom + row), 1, 0, size_);
                else if (a == 1 || val_.right) Say(s, D2D1::RectF(p.right + 5, q - row / 2, p.right + 100, q + row / 2), 0, 1, size_);
                else Say(s, D2D1::RectF(p.left - 120, q - row / 2, p.left - 5, q + row / 2), 2, 1, size_);
            }
        }
        const bool middle = bars || std::none_of(groups_.begin(), groups_.end(), [](auto& g) { return g.kind == "area"; });
        auto across = [&](double i) {   // the middle of category i
            double k = middle || n < 2 ? (i + 0.5) / double(n) : i / double(n - 1);
            if (flat ? !cat_.reversed : cat_.reversed) k = 1 - k;
            return flat ? p.top + float(k) * H : p.left + float(k) * W;
        };
        auto ofX = [&](double v) { double k = xs.At(v); if (cat_.reversed) k = 1 - k; return p.left + float(k) * W; };
        const float zeroAt = along(std::clamp(0.0, sc[0].lo, sc[0].hi), 0);
        if (cat_.shown) {
            if (xy) for (double v : Ticks(xs)) { const float q = ofX(v); if (cat_.grid) Line(q, p.top, q, p.bottom, 0.15f); Say(Number(v, cat_.format), D2D1::RectF(q - 60, p.bottom + 2, q + 60, p.bottom + row), 1, 0, size_); }
            else {
                const float slot = (flat ? H : W) / float(n), need = flat || tilt ? row * 0.8f : names <= slot * 1.9f && slot > size_ * 4 ? slot : names + 4;
                const size_t step = std::max<size_t>(1, size_t(std::ceil(need / std::max(0.1f, slot))));
                for (size_t i = 0; i < n; i += step) {
                    const std::wstring s = i < cats.size() ? cats[i] : cats.empty() ? std::to_wstring(i + 1) : L"";
                    const float q = across(double(i)), half = slot * float(step) / 2;
                    if (flat) Say(s, D2D1::RectF(in.left, q - row, p.left - 5, q + row), 2, 1, size_);
                    else if (tilt) { const float len = in.bottom - p.bottom - 4; Say(s, D2D1::RectF(q - len / 2, p.bottom + 3 + len / 2 - row / 2, q + len / 2, p.bottom + 3 + len / 2 + row / 2), 2, 1, size_, false, kNone, 270); }
                    else Say(s, D2D1::RectF(q - half, p.bottom + 2, q + half, in.bottom), 1, 0, size_);
                }
            }
            if (flat) Line(zeroAt, p.top, zeroAt, p.bottom, 0.45f); else Line(p.left, zeroAt, p.right, zeroAt, 0.45f);
        }
        if (xy && val_.shown) Line(p.left, p.top, p.left, p.bottom, 0.45f);

        struct Tag { std::wstring s; float x, y; int side; uint32_t color; };
        std::vector<Tag> tags;
        // areas below, then columns, then lines and points
        for (int pass = 0; pass < 3; ++pass) for (auto& g : groups_) {
            const int layer = g.kind == "area" ? 0 : g.kind == "bar" ? 1 : 2;
            if (layer != pass) continue;
            const int a = g.second;
            std::vector<double> up(n, 0), down(n, 0), sum(n, 0);
            for (auto& s : g.s) for (size_t i = 0; i < s.vals.size(); ++i) if (std::isfinite(s.vals[i])) sum[i] += std::fabs(s.vals[i]);
            const double slot = (flat ? H : W) / double(n), many = g.stack ? 1 : double(g.s.size()), lap = g.stack ? 0 : g.overlap;
            const double bw = slot / (many - (many - 1) * lap + g.gap);
            for (size_t k = 0; k < g.s.size(); ++k) {
                const Series& s = g.s[k];
                const std::wstring f = s.format;
                std::vector<D2D1_POINT_2F> run, base;
                shape::Path line, fill;
                bool open = false;
                std::map<uint64_t, std::pair<Fill, shape::Path>> sets;
                for (size_t i = 0; i < s.vals.size(); ++i) {
                    double v = s.vals[i];
                    if (!std::isfinite(v)) { open = false; if (g.kind != "area") continue; v = 0; }
                    double from = 0;
                    if (g.stack == 2) v = sum[i] ? v / sum[i] : 0;
                    if (g.stack) { auto& acc = v < 0 ? down[i] : up[i]; from = acc; acc += v; v = acc; }
                    const double shown = s.vals[i];
                    if (g.kind == "bar") {
                        const float q0 = along(std::clamp(from, std::min(sc[a].lo, sc[a].hi), std::max(sc[a].lo, sc[a].hi)), a), q1 = along(v, a);
                        const double at = g.stack ? 0 : (double(k) - (many - 1) / 2) * bw * (1 - lap);
                        const float mid = across(double(i)) + float(flat ? -at : at) * (flat && cat_.reversed ? -1 : 1), b0 = mid - float(bw / 2), b1 = mid + float(bw / 2);
                        const auto pt = s.points.find(int(i));
                        const Fill& pf = pt == s.points.end() ? s.fill : pt->second;
                        auto& set = sets[pt == s.points.end() ? 0 : i + 1];
                        set.first = pf;
                        const D2D1_RECT_F r = flat ? D2D1::RectF(q0, b0, q1, b1) : D2D1::RectF(b0, q1, b1, q0);
                        for (auto c : {shape::Cmd{'M', {r.left, r.top}}, shape::Cmd{'L', {r.right, r.top}}, shape::Cmd{'L', {r.right, r.bottom}}, shape::Cmd{'L', {r.left, r.bottom}}, shape::Cmd{'Z', {}}}) set.second.cmds.push_back(c);
                        if (s.labels) tags.push_back({Number(shown, f), flat ? (g.stack ? (q0 + q1) / 2 : q1) : mid, flat ? mid : g.stack ? (q0 + q1) / 2 : q1, g.stack ? 0 : flat ? (shown < 0 ? 3 : 1) : shown < 0 ? 4 : 2, g.stack && pf.kind == Fill::Solid && Dark(pf.color) ? 0xFFFFFF : kNone});
                        continue;
                    }
                    const float x = xy ? ofX(i < s.xs.size() && std::isfinite(s.xs[i]) ? s.xs[i] : double(i + 1)) : across(double(i)), y = along(v, a);
                    if (g.kind == "area") { run.push_back({x, y}); base.push_back({x, along(std::max(from, sc[a].lo), a)}); continue; }
                    if (g.kind == "bubble") { double big = 0; for (auto& q : g.s) for (double z : q.sizes) if (std::isfinite(z)) big = std::max(big, z); const double z = i < s.sizes.size() && std::isfinite(s.sizes[i]) ? s.sizes[i] : 1; Dot(fill, x, y, float(std::min(W, H) * 0.12 * std::sqrt(std::max(0.0, z) / std::max(1e-9, big)))); }
                    else {
                        line.cmds.push_back({open ? 'L' : 'M', {x, y}});
                        open = true;
                        if (s.marker) Dot(fill, x, y, std::max(2.2f, s.line.width * 1.3f));
                    }
                    if (s.labels) tags.push_back({Number(shown, f), x, y, 2, kNone});
                }
                for (auto& [key, set] : sets) Draw(set.second, set.first, s.lineSet ? s.line : Stroke{});
                if (g.kind == "area" && run.size() > 1) {
                    for (size_t i = 0; i < run.size(); ++i) fill.cmds.push_back({i ? 'L' : 'M', {run[i].x, run[i].y}});
                    for (size_t i = base.size(); i-- > 0;) fill.cmds.push_back({'L', {base[i].x, base[i].y}});
                    fill.cmds.push_back({'Z', {}});
                    Draw(fill, s.fill, s.lineSet ? s.line : Stroke{});
                    continue;
                }
                if (!line.cmds.empty() && s.line.fill.kind != Fill::None) Draw(line, {}, s.line);
                if (!fill.cmds.empty()) { Fill b = s.fill; if (g.kind == "bubble") b.alpha *= 0.8f; Draw(fill, b, {}); }
            }
        }
        if (tags.size() < 400) for (auto& q : tags) {
            const float hw = 60;
            if (q.side == 1) Say(q.s, D2D1::RectF(q.x + 3, q.y - row / 2, q.x + 2 * hw, q.y + row / 2), 0, 1, size_);
            else if (q.side == 3) Say(q.s, D2D1::RectF(q.x - 2 * hw, q.y - row / 2, q.x - 3, q.y + row / 2), 2, 1, size_);
            else { const float y = q.side == 2 ? q.y - row - 1 : q.side == 4 ? q.y + 1 : q.y - row / 2; Say(q.s, D2D1::RectF(q.x - hw, y, q.x + hw, y + row), 1, 1, size_, false, q.color); }
        }
    }
    static bool Dark(uint32_t c) { return 0.3 * (c >> 16 & 255) + 0.59 * (c >> 8 & 255) + 0.11 * (c & 255) < 150; }
    static void Dot(shape::Path& p, float x, float y, float r) {
        const float k = r * 0.5523f;
        for (auto c : {shape::Cmd{'M', {x + r, y}}, shape::Cmd{'C', {x + r, y + k, x + k, y + r, x, y + r}}, shape::Cmd{'C', {x - k, y + r, x - r, y + k, x - r, y}}, shape::Cmd{'C', {x - r, y - k, x - k, y - r, x, y - r}}, shape::Cmd{'C', {x + k, y - r, x + r, y - k, x + r, y}}, shape::Cmd{'Z', {}}}) p.cmds.push_back(c);
    }
    static void Arc(shape::Path& p, float cx, float cy, float r, double a, double b) {
        const int n = std::clamp(int(std::ceil(std::fabs(b - a) / (kPi / 2))), 1, 8);
        const double d = (b - a) / n, k = 4.0 / 3 * std::tan(d / 4);
        for (int i = 0; i < n; ++i) { const double u = a + d * i, v = u + d; auto X = [&](double c) { return cx + float(r * c); }; auto Y = [&](double c) { return cy + float(r * c); };
            p.cmds.push_back({'C', {X(std::cos(u) - k * std::sin(u)), Y(std::sin(u) + k * std::cos(u)), X(std::cos(v) + k * std::sin(v)), Y(std::sin(v) - k * std::cos(v)), X(std::cos(v)), Y(std::sin(v))}}); }
    }
    void Pie(const Group& g, D2D1_RECT_F in) {
        const size_t rings = g.hole ? g.s.size() : 1;
        bool outside = false;
        for (auto& s : g.s) outside |= s.labels || s.percent;
        const float R = std::max(8.f, std::min(in.right - in.left, in.bottom - in.top) / 2 * 0.94f), cx = (in.left + in.right) / 2, cy = (in.top + in.bottom) / 2, hole = R * float(g.hole), wide = (R - hole) / float(rings);
        for (size_t k = 0; k < rings; ++k) {
            const Series& s = g.s[k];
            double sum = 0;
            for (double v : s.vals) if (std::isfinite(v)) sum += std::fabs(v);
            if (sum <= 0) continue;
            const float r1 = hole + wide * float(k + 1), r0 = g.hole ? hole + wide * float(k) : 0;
            double a = -kPi / 2;
            for (size_t i = 0; i < s.vals.size() && i < 2000; ++i) {
                if (!std::isfinite(s.vals[i]) || !s.vals[i]) continue;
                const double part = std::fabs(s.vals[i]) / sum, b = a + part * 2 * kPi;
                shape::Path p;
                auto at = [&](float r, double q) { return shape::Cmd{'L', {cx + r * float(std::cos(q)), cy + r * float(std::sin(q))}}; };
                shape::Cmd m = r0 > 0 ? at(r0, a) : shape::Cmd{'M', {cx, cy}};
                m.op = 'M';
                p.cmds.push_back(m);
                p.cmds.push_back(at(r1, a));
                Arc(p, cx, cy, r1, a, b);
                if (r0 > 0) { p.cmds.push_back(at(r0, b)); Arc(p, cx, cy, r0, b, a); }
                p.cmds.push_back({'Z', {}});
                const auto pt = s.points.find(int(i));
                const Fill& f = pt == s.points.end() ? s.fill : pt->second;
                Stroke l;
                if (s.lineSet) l = s.line; else { l.fill = Solid(0xFFFFFF); l.width = 1; }
                Draw(p, f, l);
                if ((s.labels || s.percent) && part > 0.025) {
                    const float rr = r0 > 0 ? (r0 + r1) / 2 : r1 * 0.68f, x = cx + rr * float(std::cos((a + b) / 2)), y = cy + rr * float(std::sin((a + b) / 2)), row = Dip(size_);
                    Say(s.percent ? Number(part, s.labels || s.format.find(L'%') == std::wstring::npos ? L"0%" : s.format) : Number(s.vals[i], s.format), D2D1::RectF(x - 50, y - row / 2, x + 50, y + row / 2), 1, 1, size_, false, f.kind == Fill::Solid && Dark(f.color) ? 0xFFFFFF : 0);
                }
                a = b;
            }
        }
    }
    void Radar(const Group& g, D2D1_RECT_F in) {
        size_t n = 0;
        double lo = 0, hi = 0;
        for (auto& s : g.s) { n = std::max(n, s.vals.size()); for (double v : s.vals) if (std::isfinite(v)) { lo = std::min(lo, v); hi = std::max(hi, v); } }
        if (n < 3) return;
        const Scale sc = Fit(lo, hi, val_, true, 5);
        const float row = Dip(size_), R = std::max(8.f, std::min(in.right - in.left, in.bottom - in.top) / 2 - row), cx = (in.left + in.right) / 2, cy = (in.top + in.bottom) / 2;
        auto at = [&](size_t i, double v) { const double a = -kPi / 2 + 2 * kPi * double(i) / double(n), r = R * std::clamp(sc.At(v), 0.0, 1.0); return D2D1::Point2F(cx + float(r * std::cos(a)), cy + float(r * std::sin(a))); };
        for (double v : Ticks(sc)) for (size_t i = 0; i < n; ++i) { const auto a = at(i, v), b = at((i + 1) % n, v); Line(a.x, a.y, b.x, b.y, 0.15f); }
        for (size_t i = 0; i < n; ++i) { const auto a = at(i, sc.hi); Line(cx, cy, a.x, a.y, 0.15f); if (i < g.s[0].cats.size()) Say(g.s[0].cats[i], D2D1::RectF(a.x - 60 + (a.x - cx) * 0.12f, a.y - row / 2 + (a.y - cy) / R * row * 0.6f, a.x + 60 + (a.x - cx) * 0.12f, a.y + row / 2 + (a.y - cy) / R * row * 0.6f), 1, 1, size_); }
        for (auto& s : g.s) { shape::Path p; for (size_t i = 0; i < s.vals.size(); ++i) { const auto q = at(i, std::isfinite(s.vals[i]) ? s.vals[i] : 0); p.cmds.push_back({i ? 'L' : 'M', {q.x, q.y}}); } p.cmds.push_back({'Z', {}}); Draw(p, {}, s.line); }
    }

    const Tree& t_;
    D2D1_RECT_F r_;
    const ChartStyle& st_;
    std::vector<Shape>& out_;
    std::vector<Group> groups_;
    Axis cat_, val_, val2_;
    bool haveCat_ = false;
    uint32_t plotBox_ = 0;
    float w_ = 0, h_ = 0, size_ = 10;
};

} // namespace

bool DrawChart(const Tree& t, const D2D1_RECT_F& r, const ChartStyle& st, std::vector<Shape>& out) {
    const size_t was = out.size();
    if (Charter(t, r, st, out).Draw()) return true;
    out.resize(was);
    return false;
}

} // namespace glimpse::fil::slides
