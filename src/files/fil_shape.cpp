// Pluto "files" module - see fil_shape.h. The table of presets is packed in fil_shapes_data.cpp.
#include "fil_shape.h"
#include <mutex>
#include <unordered_map>

namespace glimpse::fil::shape {
extern const size_t kPresetSize, kPresetPacked;
extern const unsigned char kPresets[];
namespace {

constexpr double kPi = 3.14159265358979323846, kDeg = 60000;

std::vector<std::string_view> Split(std::string_view s, char c) {
    std::vector<std::string_view> v;
    for (size_t p = 0; p <= s.size();) { const size_t e = std::min(s.find(c, p), s.size()); v.push_back(s.substr(p, e - p)); p = e + 1; }
    return v;
}
std::vector<std::string_view> Words(std::string_view s) { auto v = Split(s, ' '); std::erase_if(v, [](auto x) { return x.empty(); }); return v; }

class Guides {
public:
    Guides(double w, double h) : w_(w), h_(h) {}
    void Set(std::string_view name, double v) { v_[std::string(name)] = std::isfinite(v) ? v : 0; }
    double Get(std::string_view n) const {
        if (n.empty()) return 0;
        if (const auto it = v_.find(std::string(n)); it != v_.end()) return it->second;
        if (isdigit(static_cast<unsigned char>(n[0])) || n[0] == '-' || n[0] == '+') {
            const std::string s(n);
            char* e = nullptr;
            const double v = strtod(s.c_str(), &e);
            if (!*e) return v;
        }
        const double s = std::min(w_, h_);
        if (n == "w" || n == "r") return w_;
        if (n == "h" || n == "b") return h_;
        if (n == "l" || n == "t") return 0;
        if (n == "hc") return w_ / 2;
        if (n == "vc") return h_ / 2;
        if (n == "ss") return s;
        if (n == "ls") return std::max(w_, h_);
        if (n == "cd2") return 180 * kDeg;
        if (n == "cd4") return 90 * kDeg;
        if (n == "cd8") return 45 * kDeg;
        if (n == "3cd4") return 270 * kDeg;
        if (n == "3cd8") return 135 * kDeg;
        if (n == "5cd8") return 225 * kDeg;
        if (n == "7cd8") return 315 * kDeg;
        auto part = [&](std::string_view k, double of) { const double d = atof(std::string(n.substr(k.size())).c_str()); return d > 0 ? of / d : 0; };
        if (n.starts_with("ssd")) return part("ssd", s);
        if (n.starts_with("wd")) return part("wd", w_);
        if (n.starts_with("hd")) return part("hd", h_);
        return 0;
    }
    double Eval(std::string_view formula) const {
        const auto p = Words(formula);
        if (p.empty()) return 0;
        const auto op = p[0];
        const double x = p.size() > 1 ? Get(p[1]) : 0, y = p.size() > 2 ? Get(p[2]) : 0, z = p.size() > 3 ? Get(p[3]) : 0;
        auto rad = [](double a) { return a / kDeg * kPi / 180; };
        if (op == "val") return x;
        if (op == "*/") return z ? x * y / z : 0;
        if (op == "+-") return x + y - z;
        if (op == "+/") return z ? (x + y) / z : 0;
        if (op == "?:") return x > 0 ? y : z;
        if (op == "abs") return std::fabs(x);
        if (op == "at2") return std::atan2(y, x) * 180 / kPi * kDeg;
        if (op == "cat2") return x * std::cos(std::atan2(z, y));
        if (op == "sat2") return x * std::sin(std::atan2(z, y));
        if (op == "cos") return x * std::cos(rad(y));
        if (op == "sin") return x * std::sin(rad(y));
        if (op == "tan") return x * std::tan(rad(y));
        if (op == "max") return std::max(x, y);
        if (op == "min") return std::min(x, y);
        if (op == "mod") return std::sqrt(x * x + y * y + z * z);
        if (op == "pin") return y < x ? x : y > z ? z : y;
        if (op == "sqrt") return x > 0 ? std::sqrt(x) : 0;
        return Get(op);
    }

private:
    double w_, h_;
    std::unordered_map<std::string, double> v_;
};

class Pen {
public:
    Pen(Path& p, double kx, double ky) : p_(p), kx_(kx), ky_(ky) {}
    void Move(double x, double y) { Put('M', x, y); sx_ = x; sy_ = y; }
    void Line(double x, double y) { Put('L', x, y); }
    void Cubic(double a, double b, double c, double d, double x, double y) { p_.cmds.push_back({'C', {F(a, kx_), F(b, ky_), F(c, kx_), F(d, ky_), F(x, kx_), F(y, ky_)}}); x_ = x; y_ = y; }
    void Quad(double a, double b, double x, double y) { Cubic(x_ + (a - x_) * 2 / 3, y_ + (b - y_) * 2 / 3, x + (a - x) * 2 / 3, y + (b - y) * 2 / 3, x, y); }
    void Close() { p_.cmds.push_back({'Z', {}}); x_ = sx_; y_ = sy_; }
    // From where the pen is; angles as seen (1/60000 degree), clockwise.
    void Arc(double rx, double ry, double start, double swing) {
        if (rx <= 0 || ry <= 0 || !swing) return;
        auto on = [&](double a) {   // the angle seen -> the ellipse's own
            const double r = a / kDeg * kPi / 180, t = std::atan2(rx * std::sin(r), ry * std::cos(r));
            return t + std::round((r - t) / (2 * kPi)) * 2 * kPi;
        };
        const double a0 = on(start), a1 = std::fabs(swing) >= 360 * kDeg ? a0 + std::copysign(2 * kPi, swing) : on(start + swing);
        Ellipse(x_ - rx * std::cos(a0), y_ - ry * std::sin(a0), rx, ry, a0, a1);
    }
    void Ellipse(double cx, double cy, double rx, double ry, double a0, double a1) {
        const int n = std::clamp(int(std::ceil(std::fabs(a1 - a0) / (kPi / 2) - 1e-6)), 1, 16);
        const double d = (a1 - a0) / n, k = 4.0 / 3 * std::tan(d / 4);
        for (int i = 0; i < n; ++i) {
            const double a = a0 + d * i, b = a + d;
            Cubic(cx + rx * (std::cos(a) - k * std::sin(a)), cy + ry * (std::sin(a) + k * std::cos(a)), cx + rx * (std::cos(b) + k * std::sin(b)), cy + ry * (std::sin(b) - k * std::cos(b)), cx + rx * std::cos(b), cy + ry * std::sin(b));
        }
    }
    double X() const { return x_; }
    double Y() const { return y_; }

private:
    static float F(double v, double k) { return std::isfinite(v) ? float(std::clamp(v * k, -1e6, 1e6)) : 0; }
    void Put(char op, double x, double y) { p_.cmds.push_back({op, {F(x, kx_), F(y, ky_)}}); x_ = x; y_ = y; }
    Path& p_;
    double kx_, ky_, x_ = 0, y_ = 0, sx_ = 0, sy_ = 0;
};

char Fill(std::string_view f) { return f == "none" ? '0' : f == "lighten" ? 'l' : f == "lightenLess" ? 'L' : f == "darken" ? 'd' : f == "darkenLess" ? 'D' : 'n'; }

const std::unordered_map<std::string_view, std::string_view>& Table() {
    static std::string all;
    static std::unordered_map<std::string_view, std::string_view> t;
    static std::once_flag once;
    std::call_once(once, [] {
        zip::Inflate(kPresets, kPresetPacked, all, kPresetSize);
        for (auto line : Split(all, '\n')) if (const size_t p = line.find('|'); p != std::string_view::npos) t.emplace(line.substr(0, p), line.substr(p + 1));
    });
    return t;
}
constexpr double kDip = 1 / 9525.0;

} // namespace

Outline Preset(const std::string& name, const Adjust& adjust, double w, double h) {
    Outline o;
    const auto& t = Table();
    auto it = t.find(name);
    if (it == t.end()) it = t.find("rect");
    if (it == t.end()) return o;
    const auto part = Split(it->second, '|');
    Guides g(w, h);
    for (auto x : Split(part[0], ';')) {
        const size_t e = x.find('=');
        if (e == std::string_view::npos) continue;
        const auto n = x.substr(0, e);
        const auto a = std::find_if(adjust.begin(), adjust.end(), [&](auto& p) { return p.first == n; });
        g.Set(n, a != adjust.end() ? a->second : g.Eval(x.substr(e + 1)));
    }
    if (const auto r = part.size() > 1 ? Words(part[1]) : std::vector<std::string_view>(); r.size() == 4) o.text = D2D1::RectF(float(g.Get(r[0]) * kDip), float(g.Get(r[1]) * kDip), float(g.Get(r[2]) * kDip), float(g.Get(r[3]) * kDip));
    else o.text = D2D1::RectF(0, 0, float(w * kDip), float(h * kDip));
    for (size_t i = 2; i < part.size(); ++i) {
        const auto cmds = Split(part[i], ',');
        const auto head = Words(cmds[0]);
        if (head.size() < 4) continue;
        const double pw = atof(std::string(head[0]).c_str()), ph = atof(std::string(head[1]).c_str());
        Path p;
        p.fill = Fill(head[2]);
        p.stroke = head[3] != "0";
        Pen pen(p, (pw > 0 ? w / pw : 1) * kDip, (ph > 0 ? h / ph : 1) * kDip);
        for (size_t k = 1; k < cmds.size(); ++k) {
            const auto a = Words(cmds[k]);
            if (a.empty()) continue;
            auto v = [&](size_t n) { return n < a.size() ? g.Get(a[n]) : 0; };
            switch (a[0][0]) {
            case 'M': pen.Move(v(1), v(2)); break;
            case 'L': pen.Line(v(1), v(2)); break;
            case 'C': pen.Cubic(v(1), v(2), v(3), v(4), v(5), v(6)); break;
            case 'Q': pen.Quad(v(1), v(2), v(3), v(4)); break;
            case 'A': pen.Arc(v(1), v(2), v(3), v(4)); break;
            case 'Z': pen.Close(); break;
            }
        }
        o.paths.push_back(std::move(p));
    }
    return o;
}

Outline Custom(const opc::Tree& t, uint32_t n, double w, double h) {
    Outline o;
    Guides g(w, h);
    for (const char* list : {"avLst", "gdLst"}) if (const uint32_t l = t.Kid(n, list)) for (uint32_t k = t[l].kid; k; k = t[k].next) if (t.Name(k) == "gd") g.Set(t.At(k, "name"), g.Eval(t.At(k, "fmla")));
    o.text = D2D1::RectF(0, 0, float(w * kDip), float(h * kDip));
    if (const uint32_t r = t.Kid(n, "rect"); r && !t.At(r, "r").empty()) {
        o.text = D2D1::RectF(float(g.Get(t.At(r, "l")) * kDip), float(g.Get(t.At(r, "t")) * kDip), float(g.Get(t.At(r, "r")) * kDip), float(g.Get(t.At(r, "b")) * kDip));
        if (o.text.right <= o.text.left || o.text.bottom <= o.text.top) o.text = D2D1::RectF(0, 0, float(w * kDip), float(h * kDip));
    }
    const uint32_t paths = t.Kid(n, "pathLst");
    size_t total = 0;
    for (uint32_t k = paths ? t[paths].kid : 0; k; k = t[k].next) {
        if (t.Name(k) != "path") continue;
        const double pw = opc::Num(t.At(k, "w")), ph = opc::Num(t.At(k, "h"));
        Path p;
        p.fill = Fill(t.At(k, "fill"));
        p.stroke = opc::On(t[k].attrs, "stroke", true);
        Pen pen(p, (pw > 0 ? w / pw : 1) * kDip, (ph > 0 ? h / ph : 1) * kDip);
        for (uint32_t c = t[k].kid; c && total < 200000; c = t[c].next, ++total) {
            double v[6] = {};
            int i = 0;
            for (uint32_t q = t[c].kid; q && i < 6; q = t[q].next) if (t.Name(q) == "pt") { v[i++] = g.Get(t.At(q, "x")); v[i++] = g.Get(t.At(q, "y")); }
            const auto op = t.Name(c);
            if (op == "moveTo") pen.Move(v[0], v[1]);
            else if (op == "lnTo") pen.Line(v[0], v[1]);
            else if (op == "cubicBezTo") pen.Cubic(v[0], v[1], v[2], v[3], v[4], v[5]);
            else if (op == "quadBezTo") pen.Quad(v[0], v[1], v[2], v[3]);
            else if (op == "arcTo") pen.Arc(g.Get(t.At(c, "wR")), g.Get(t.At(c, "hR")), g.Get(t.At(c, "stAng")), g.Get(t.At(c, "swAng")));
            else if (op == "close") pen.Close();
        }
        if (!p.cmds.empty()) o.paths.push_back(std::move(p));
    }
    return o;
}

Outline Svg(const std::string& d, double vx, double vy, double vw, double vh, float w, float h) {
    Outline o;
    o.text = D2D1::RectF(0, 0, w, h);
    Path p;
    Pen pen(p, vw > 0 ? w / vw : 1, vh > 0 ? h / vh : 1);
    const char* s = d.c_str();
    auto number = [&](double& v) {
        while (*s == ' ' || *s == ',' || *s == '\n' || *s == '\t' || *s == '\r') ++s;
        char* e = nullptr;
        if (!(isdigit(static_cast<unsigned char>(*s)) || *s == '-' || *s == '+' || *s == '.')) return false;
        v = strtod(s, &e);
        if (e == s) return false;
        s = e;
        return true;
    };
    double lx = 0, ly = 0;   // the last control point, for S and T
    char was = 0;
    for (size_t n = 0; *s && n < 200000; ++n) {
        while (*s == ' ' || *s == ',' || *s == '\n' || *s == '\t' || *s == '\r') ++s;
        if (!*s) break;
        char op = was;
        if (isalpha(static_cast<unsigned char>(*s))) op = *s++;
        else if (!op) break;
        if (op == 'z' || op == 'Z') { pen.Close(); was = 0; continue; }
        const bool rel = op >= 'a';
        const double bx = rel ? pen.X() : vx, by = rel ? pen.Y() : vy;   // the pen counts from the view box's corner
        const char u = char(toupper(op));
        const int need = u == 'H' || u == 'V' ? 1 : u == 'C' ? 6 : u == 'S' || u == 'Q' ? 4 : u == 'A' ? 7 : 2;
        double v[7] = {};
        bool ok = true;
        for (int i = 0; i < need && ok; ++i) ok = number(v[i]);
        if (!ok) break;
        auto X = [&](double a) { return rel ? bx + a : a - vx; };
        auto Y = [&](double a) { return rel ? by + a : a - vy; };
        const double px = pen.X(), py = pen.Y();
        const bool smooth = strchr("CcSsQqTt", was ? was : 'M') != nullptr;
        switch (u) {
        case 'M': pen.Move(X(v[0]), Y(v[1])); break;
        case 'L': pen.Line(X(v[0]), Y(v[1])); break;
        case 'H': pen.Line(X(v[0]), py); break;
        case 'V': pen.Line(px, Y(v[0])); break;
        case 'C': pen.Cubic(X(v[0]), Y(v[1]), X(v[2]), Y(v[3]), X(v[4]), Y(v[5])); lx = X(v[2]); ly = Y(v[3]); break;
        case 'S': { const double a = smooth ? 2 * px - lx : px, b = smooth ? 2 * py - ly : py; pen.Cubic(a, b, X(v[0]), Y(v[1]), X(v[2]), Y(v[3])); lx = X(v[0]); ly = Y(v[1]); break; }
        case 'Q': pen.Quad(X(v[0]), Y(v[1]), X(v[2]), Y(v[3])); lx = X(v[0]); ly = Y(v[1]); break;
        case 'T': { lx = smooth ? 2 * px - lx : px; ly = smooth ? 2 * py - ly : py; pen.Quad(lx, ly, X(v[0]), Y(v[1])); break; }
        case 'A': pen.Line(X(v[5]), Y(v[6])); break;   // rare here: LibreOffice writes curves
        }
        was = op == 'M' ? 'L' : op == 'm' ? 'l' : op;
    }
    if (!p.cmds.empty()) o.paths.push_back(std::move(p));
    return o;
}

ComPtr<ID2D1PathGeometry> Geometry(ID2D1Factory1* f, const Path& p) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    if (!f || FAILED(f->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) return nullptr;
    s->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
    bool open = false;
    D2D1_POINT_2F start{};
    auto begin = [&](D2D1_POINT_2F at) { s->BeginFigure(at, D2D1_FIGURE_BEGIN_FILLED); open = true; start = at; };
    for (auto& c : p.cmds) {
        switch (c.op) {
        case 'M': if (open) s->EndFigure(D2D1_FIGURE_END_OPEN); begin({c.v[0], c.v[1]}); break;
        case 'L': if (!open) begin(start); s->AddLine({c.v[0], c.v[1]}); break;
        case 'C': if (!open) begin(start); s->AddBezier({{c.v[0], c.v[1]}, {c.v[2], c.v[3]}, {c.v[4], c.v[5]}}); break;
        case 'Z': if (open) s->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; break;
        }
    }
    if (open) s->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(s->Close()) ? g : nullptr;
}

} // namespace glimpse::fil::shape
