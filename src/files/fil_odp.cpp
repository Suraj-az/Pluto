// Pluto "files" module - OpenDocument presentations and drawings (odp, otp, odg, otg).
#include "fil_odf.h"
#include "fil_slides.h"

namespace glimpse::fil::slides {
namespace {

using namespace opc;
using odf::Length;
using odf::Ref;

class Odp final : public Reader {
public:
    explicit Odp(const page::Stop& stop) : p_(stop), d_(p_) {}

    bool Open(const std::wstring& path, Deck& d, std::wstring& err) override {
        if (!p_.z.Open(path, 100000, &err)) return false;
        if (!d_.Open("")) { err = L"not an OpenDocument file"; return false; }
        const Tree& t = d_.Content();
        const auto kind = t.Name(d_.Body());
        if (kind != "presentation" && kind != "drawing") { err = L"not a presentation or drawing"; return false; }
        for (uint32_t k = t[d_.Body()].kid; k; k = t[k].next) if (t.Name(k) == "page") pages_.push_back(k);
        if (pages_.empty()) { err = L"no pages"; return false; }
        const Ref m = d_.Named("master-page", t.At(pages_[0], "draw:master-page-name"));
        const Ref l = m ? d_.Named("page-layout", m.t->At(m.n, "style:page-layout-name")) : Ref{};
        if (l) { d.w = Length(d_.Prop({l}, "page-layout-properties", "fo:page-width"), d.w); d.h = Length(d_.Prop({l}, "page-layout-properties", "fo:page-height"), d.h); }
        w_ = d.w = std::clamp(d.w, 48.f, 12000.f);
        h_ = d.h = std::clamp(d.h, 48.f, 12000.f);
        d.count = pages_.size();
        d.status = kind == "drawing" ? L"OpenDocument drawing" : L"OpenDocument presentation";
        d.one = kind == "drawing" ? L"page" : L"slide";
        return true;
    }

    std::unique_ptr<Slide> Next() override {
        auto s = std::make_unique<Slide>();
        const size_t i = next_++;
        if (i >= pages_.size()) return s;
        out_ = s.get();
        const Tree& t = d_.Content();
        const uint32_t n = pages_[i];
        const auto style = d_.Chain("drawing-page", t.At(n, "draw:style-name"));
        s->hidden = d_.Prop(style, "drawing-page-properties", "presentation:visibility") == "hidden";
        s->title = Wide(t.At(n, "draw:name"));
        const std::wstring name = s->title;
        s->back.kind = Fill::Solid;
        s->back.color = 0xFFFFFF;
        const Ref m = d_.Named("master-page", t.At(n, "draw:master-page-name"));
        if (m) Paint(d_.Chain("drawing-page", m.t->At(m.n, "draw:style-name")), "drawing-page-properties", s->back);
        if (d_.Prop(style, "drawing-page-properties", "presentation:background-visible") != "false" || !d_.Prop(style, "drawing-page-properties", "draw:fill").empty()) Paint(style, "drawing-page-properties", s->back);
        number_ = int(i) + 1;
        shown_.clear();
        for (const char* c : {"footer", "page-number", "date-time", "header"}) if (d_.Prop(style, "drawing-page-properties", (std::string("presentation:display-") + c).c_str()) == "true") shown_.push_back(c);
        fields_ = {{"page-number", std::to_wstring(number_)}, {"page-count", std::to_wstring(pages_.size())}, {"page-name", name.empty() ? L"Slide " + std::to_wstring(number_) : name}};
        for (const char* c : {"footer", "date-time", "header"}) if (const auto use = t.At(n, std::string("presentation:use-") + c + "-name"); !use.empty())
            for (uint32_t k = t[d_.Body()].kid; k; k = t[k].next) if (t.Name(k) == std::string(c) + "-decl" && t.At(k, "presentation:name") == use) { std::string s; t.Words(k, s); fields_[c] = Wide(s); }
        if (m && d_.Prop(style, "drawing-page-properties", "presentation:background-objects-visible") != "false") Children(*m.t, m.n, D2D1::Matrix3x2F::Identity(), true, 0);
        s->title.clear();
        Children(t, n, D2D1::Matrix3x2F::Identity(), false, 0);
        if (s->title.empty()) s->title = name;
        for (auto& c : s->title) if (c < L' ') c = L' ';
        out_ = nullptr;
        return s;
    }

private:
    // rotate(a) translate(x y) ... : a matrix from the shape's own place to the page
    static D2D1::Matrix3x2F Transform(const std::string& v) {
        auto m = D2D1::Matrix3x2F::Identity();
        for (size_t p = 0; (p = v.find_first_not_of(" ,", p)) != std::string::npos;) {
            const size_t o = v.find('(', p), c = v.find(')', p);
            if (o == std::string::npos || c == std::string::npos || c < o) break;
            std::string op = v.substr(p, o - p);
            while (!op.empty() && op.back() == ' ') op.pop_back();
            std::vector<std::string> a;
            for (size_t q = o + 1; q < c;) { const size_t b = v.find_first_not_of(" ,", q); if (b >= c || b == std::string::npos) break; const size_t e = std::min(v.find_first_of(" ,)", b), c); a.push_back(v.substr(b, e - b)); q = e; }
            auto num = [&](size_t i) { return i < a.size() ? strtof(a[i].c_str(), nullptr) : 0.f; };
            auto len = [&](size_t i) { return i < a.size() ? Length(a[i], num(i)) : 0.f; };
            D2D1::Matrix3x2F k = D2D1::Matrix3x2F::Identity();
            if (op == "rotate") k = D2D1::Matrix3x2F::Rotation(-num(0) * 57.29577951f);
            else if (op == "translate") k = D2D1::Matrix3x2F::Translation(len(0), len(1));
            else if (op == "scale") k = D2D1::Matrix3x2F::Scale(num(0), a.size() > 1 ? num(1) : num(0));
            else if (op == "skewX") k = D2D1::Matrix3x2F::Skew(-num(0) * 57.29577951f, 0);
            else if (op == "skewY") k = D2D1::Matrix3x2F::Skew(0, -num(0) * 57.29577951f);
            else if (op == "matrix" && a.size() >= 6) k = D2D1::Matrix3x2F(num(0), num(1), num(2), num(3), len(4), len(5));
            m = m * k;
            p = c + 1;
        }
        return m;
    }
    std::vector<Ref> StyleOf(const Tree& t, uint32_t n) const {
        if (const auto p = t.At(n, "presentation:style-name"); !p.empty()) return d_.Chain("presentation", p);
        return d_.Chain("graphic", t.At(n, "draw:style-name"));
    }
    void Paint(const std::vector<Ref>& st, const char* element, Fill& f) {
        const auto kind = d_.Prop(st, element, "draw:fill");
        if (kind.empty()) return;
        const auto op = d_.Prop(st, element, "draw:opacity");
        const float alpha = op.empty() ? 1.f : float(std::clamp(Num(op) / 100, 0.0, 1.0));
        if (kind == "none") { f = {}; return; }
        if (kind == "gradient") {
            const Ref g = d_.Named("gradient", d_.Prop(st, element, "draw:fill-gradient-name"));
            if (!g) return;
            f = {};
            f.kind = Fill::Gradient;
            const auto style = g.t->At(g.n, "draw:style");
            const uint32_t a = odf::Color(g.t->At(g.n, "draw:start-color")), z = odf::Color(g.t->At(g.n, "draw:end-color"));
            const auto turn = g.t->At(g.n, "draw:angle");
            const float deg = turn.find("deg") != std::string::npos ? float(Num(turn)) : float(Num(turn)) / 10;
            f.angle = 90 - deg;   // theirs runs from top to bottom at 0, counter-clockwise
            if (style == "axial") f.stops = {{0, z, alpha}, {0.5f, a, alpha}, {1, z, alpha}};
            else if (style == "linear" || style.empty()) f.stops = {{0, a, alpha}, {1, z, alpha}};
            else { f.radial = true; f.stops = {{0, z, alpha}, {1, a, alpha}}; }
            return;
        }
        if (kind == "bitmap") {
            const Ref g = d_.Named("fill-image", d_.Prop(st, element, "draw:fill-image-name"));
            std::wstring part = g ? Wide(g.t->At(g.n, "xlink:href")) : L"";
            if (part.rfind(L"./", 0) == 0) part.erase(0, 2);
            if (part.empty() || !p_.z.Find(part.c_str())) return;
            f = {};
            f.kind = Fill::Picture;
            f.alpha = alpha;
            f.picture = Picture({part, {}});
            return;
        }
        const uint32_t c = odf::Color(d_.Prop(st, element, kind == "hatch" ? "svg:stroke-color" : "draw:fill-color"));
        f = {};
        f.kind = Fill::Solid;
        f.color = c == kNone ? 0x729FCF : c;
        f.alpha = kind == "hatch" ? alpha * 0.3f : alpha;
    }
    void Line(const std::vector<Ref>& st, Stroke& s) const {
        auto p = [&](const char* a) { return d_.Prop(st, "graphic-properties", a); };
        const auto kind = p("draw:stroke");
        if (kind == "none") return;
        if (kind.empty()) return;
        const uint32_t c = odf::Color(p("svg:stroke-color"));
        s.fill.kind = Fill::Solid;
        s.fill.color = c == kNone ? 0 : c;
        if (const auto o = p("svg:stroke-opacity"); !o.empty()) s.fill.alpha = float(std::clamp(Num(o) / 100, 0.0, 1.0));
        s.width = std::max(0.f, Length(p("svg:stroke-width"), 1));
        s.dash = kind == "dash" ? 1 : 0;
        s.head = p("draw:marker-start").empty() ? 0 : 1;
        s.tail = p("draw:marker-end").empty() ? 0 : 1;
    }

    static bool More(const Tree& t, uint32_t k) { while ((k = t[k].next) != 0) if (t.Name(k) == "image") return true; return false; }
    void Children(const Tree& t, uint32_t n, const D2D1::Matrix3x2F& group, bool under, int depth) {
        for (uint32_t k = n && depth < 30 ? t[n].kid : 0; k; k = t[k].next) {
            if (out_->shapes.size() >= 20000 || p_.stop()) return;
            const auto name = t.Name(k);
            if (name.empty() || name == "forms" || name == "animations" || name == "par" || name == "event-listeners") continue;
            if (name == "notes") { if (!under) Notes(t, k); continue; }
            if (name == "g" || name == "a") { const auto tr = t.At(k, "draw:transform"); Children(t, k, tr.empty() ? group : Transform(tr) * group, under, depth + 1); continue; }
            if (under) if (const auto c = t.At(k, "presentation:class"); !c.empty() && std::find(shown_.begin(), shown_.end(), c) == shown_.end()) continue;   // a place to fill, not something to see
            if (t.At(k, "presentation:placeholder") == "true") continue;
            One(t, k, group, name);
        }
    }
    void One(const Tree& t, uint32_t n, const D2D1::Matrix3x2F& group, std::string_view name) {
        static const std::string_view known[] = {"frame", "custom-shape", "rect", "ellipse", "circle", "line", "connector", "path", "polygon", "polyline", "measure", "caption", "regular-polygon"};
        if (std::find(std::begin(known), std::end(known), name) == std::end(known)) return;
        Shape s;
        const auto st = StyleOf(t, n);
        float x = Length(t.At(n, "svg:x")), y = Length(t.At(n, "svg:y")), w = Length(t.At(n, "svg:width")), h = Length(t.At(n, "svg:height"));
        const bool line = name == "line" || name == "connector" || name == "measure";
        if (line) {
            const float x1 = Length(t.At(n, "svg:x1")), y1 = Length(t.At(n, "svg:y1")), x2 = Length(t.At(n, "svg:x2")), y2 = Length(t.At(n, "svg:y2"));
            x = std::min(x1, x2); y = std::min(y1, y2); w = std::fabs(x2 - x1); h = std::fabs(y2 - y1);
            shape::Path p;
            double v[4] = {};
            const auto d = t.At(n, "svg:d");
            if (!d.empty() && sscanf_s(t.At(n, "svg:viewBox").c_str(), "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]) == 4) s.outline = shape::Svg(d, v[0], v[1], v[2], v[3], w, h);
            else { p.cmds = {{'M', {x1 - x, y1 - y}}, {'L', {x2 - x, y2 - y}}}; s.outline.paths.push_back(p); s.outline.text = D2D1::RectF(0, 0, w, h); }
        }
        // draw:transform: the size stays, the place and the turn come from the matrix
        D2D1::Matrix3x2F m = group;
        if (const auto tr = t.At(n, "draw:transform"); !tr.empty()) m = Transform(tr) * group;
        const D2D1_POINT_2F c = m.TransformPoint(D2D1::Point2F(x + w / 2, y + h / 2));
        const float kx = std::sqrt(m._11 * m._11 + m._12 * m._12), ky = std::sqrt(m._21 * m._21 + m._22 * m._22);
        s.turn = std::atan2(m._12, m._11) * 57.29577951f;
        s.flipV = m.Determinant() < 0;
        w *= kx; h *= ky;
        s.r = D2D1::RectF(c.x - w / 2, c.y - h / 2, c.x + w / 2, c.y + h / 2);

        Paint(st, "graphic-properties", s.fill);
        Line(st, s.line);
        if (name != "frame" && !line && s.fill.kind == Fill::None && d_.Prop(st, "graphic-properties", "draw:fill").empty()) { s.fill.kind = Fill::Solid; s.fill.color = 0x729FCF; }
        if (line) s.fill = {};
        Outline(t, n, name, s, w, h);
        auto pad = [&](const char* a, float& v) { const auto g = d_.Prop(st, "graphic-properties", a), all = d_.Prop(st, "graphic-properties", "fo:padding"); v = Length(g, Length(all, v)); };
        pad("fo:padding-left", s.inset[0]); pad("fo:padding-top", s.inset[1]); pad("fo:padding-right", s.inset[2]); pad("fo:padding-bottom", s.inset[3]);
        const auto va = d_.Prop(st, "graphic-properties", "draw:textarea-vertical-align");
        s.anchor = va == "middle" ? 1 : va == "bottom" ? 2 : 0;
        s.wrap = !(d_.Prop(st, "graphic-properties", "fo:wrap-option") == "no-wrap" || (d_.Prop(st, "graphic-properties", "draw:auto-grow-width") == "true" && name != "frame"));

        page::Page words;
        odf::Writer write(p_, d_, words);
        write.shape = st;
        write.base.size = 18;
        write.base.color = 0;
        write.frames = false;
        write.fields = fields_;
        if (name == "frame") {
            bool shown = false;
            for (uint32_t k = t[n].kid; k && !shown; k = t[k].next) {
                const auto what = t.Name(k);
                if (what == "text-box") { write.Blocks(t, k, s.text); shown = true; }
                else if (what == "table") {
                    write.shape.clear();
                    std::vector<Block> b;
                    page::Page rows;
                    odf::Writer table(p_, d_, rows);
                    table.base = write.base;
                    // the writer takes the children of what it is given
                    table.Blocks(t, n, b);
                    Take(rows, b, s);
                    for (float& i : s.inset) i = 0;
                    s.anchor = 0;
                    if (s.fill.kind == Fill::Solid && s.fill.color == 0x729FCF) s.fill = {};   // the default of every shape, which tables don't take
                    s.line = {};
                    shown = true;
                }
                else if (what == "image") {
                    std::wstring part = Wide(t.At(k, "xlink:href"));
                    if (part.rfind(L"./", 0) == 0) part.erase(0, 2);
                    if (part.empty() || !p_.z.Find(part.c_str())) continue;
                    if (part.size() > 4 && !_wcsicmp(part.c_str() + part.size() - 4, L".svg") && k == t.Kid(n, "image") && More(t, k)) continue;   // the same picture follows as pixels
                    s.fill = {};
                    s.fill.kind = Fill::Picture;
                    page::Picture pic{part, {}};
                    s.fill.picture = Picture(pic);
                    if (const auto o = d_.Prop(st, "graphic-properties", "draw:image-opacity"); !o.empty()) s.fill.alpha = float(std::clamp(Num(o) / 100, 0.0, 1.0));
                    shown = true;
                }
            }
            if (!shown) { if (t.Kid(n, "object") || t.Kid(n, "object-ole")) s.note = L"Embedded object"; else if (t.Kid(n, "plugin")) s.note = L"Media"; else return; }
        } else write.Blocks(t, n, s.text);
        for (auto& l : words.links) { const int i = Link(l.rfind(L"#", 0) == 0 ? PageOf(l.substr(1)) : l); map_.push_back(i); }
        for (auto& b : s.text) for (auto& r : b.runs) if (r.look.link >= 0) r.look.link = size_t(r.look.link) < map_.size() ? map_[size_t(r.look.link)] : -1;
        map_.clear();
        if (!words.tables.empty() && out_->tables.empty()) {}   // tables inside text boxes don't exist in the format
        const auto cls = t.At(n, "presentation:class");
        if (cls == "title" && out_->title.empty()) for (auto& b : s.text) { b.kind = Block::Title; out_->title += (out_->title.empty() || b.text.empty() ? L"" : L" ") + b.text; }
        if (s.note.empty() && s.fill.kind == Fill::None && s.line.fill.kind == Fill::None && s.text.empty()) return;
        out_->shapes.push_back(std::move(s));
    }
    std::wstring PageOf(const std::wstring& name) const {
        const Tree& t = d_.Content();
        for (size_t i = 0; i < pages_.size(); ++i) if (Wide(t.At(pages_[i], "draw:name")) == name || L"page" + std::to_wstring(i + 1) == name) return L"#" + std::to_wstring(i + 1);
        return L"";
    }
    void Take(page::Page& from, std::vector<Block>& blocks, Shape& s) {
        for (auto& b : blocks) {
            if (b.kind == Block::Grid && b.table >= 0) {
                page::Table t = std::move(from.tables[size_t(b.table)]);
                t.pad = 9.6f;
                t.vpad = 4.8f;
                b.table = int(out_->tables.size());
                out_->tables.push_back(std::move(t));
                s.text.push_back(std::move(b));
            }
        }
    }
    void Outline(const Tree& t, uint32_t n, std::string_view name, Shape& s, float w, float h) {
        if (!s.outline.paths.empty()) return;
        const double ew = w * 9525.0, eh = h * 9525.0;
        if (name == "ellipse" || name == "circle") { s.outline = shape::Preset("ellipse", {}, ew, eh); return; }
        if (name == "path" || name == "polygon" || name == "polyline") {
            double v[4] = {0, 0, w, h};
            sscanf_s(t.At(n, "svg:viewBox").c_str(), "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]);
            std::string d = t.At(n, "svg:d");
            if (name != "path") { d = "M " + t.At(n, "draw:points"); if (name == "polygon") d += " Z"; }
            s.outline = shape::Svg(d, v[0], v[1], v[2], v[3], w, h);
            return;
        }
        if (name == "custom-shape") {
            const uint32_t g = t.Kid(n, "enhanced-geometry");
            std::string type = t.At(g, "draw:type");
            if (type.rfind("ooxml-", 0) == 0) type.erase(0, 6);
            static const std::map<std::string, const char*> same = {{"rectangle", "rect"}, {"round-rectangle", "roundRect"}, {"isosceles-triangle", "triangle"}, {"right-triangle", "rtTriangle"}, {"cross", "plus"}, {"right-arrow", "rightArrow"}, {"left-arrow", "leftArrow"}, {"up-arrow", "upArrow"}, {"down-arrow", "downArrow"},
                {"left-right-arrow", "leftRightArrow"}, {"up-down-arrow", "upDownArrow"}, {"star4", "star4"}, {"star5", "star5"}, {"star8", "star8"}, {"star24", "star24"}, {"smiley", "smileyFace"}, {"pentagon-right", "homePlate"}, {"ring", "donut"}, {"can", "can"}, {"cube", "cube"}, {"paper", "foldedCorner"}, {"lightning", "lightningBolt"},
                {"forbidden", "noSmoking"}, {"block-arc", "blockArc"}, {"left-bracket", "leftBracket"}, {"right-bracket", "rightBracket"}, {"left-brace", "leftBrace"}, {"right-brace", "rightBrace"}, {"rectangular-callout", "wedgeRectCallout"}, {"round-rectangular-callout", "wedgeRoundRectCallout"}, {"round-callout", "wedgeEllipseCallout"},
                {"cloud-callout", "cloudCallout"}, {"flowchart-process", "flowChartProcess"}, {"flowchart-decision", "flowChartDecision"}, {"flowchart-data", "flowChartInputOutput"}, {"flowchart-terminator", "flowChartTerminator"}, {"flowchart-document", "flowChartDocument"}, {"flowchart-connector", "flowChartConnector"},
                {"flowchart-predefined-process", "flowChartPredefinedProcess"}, {"flowchart-alternate-process", "flowChartAlternateProcess"}, {"flowchart-preparation", "flowChartPreparation"}, {"flowchart-magnetic-disk", "flowChartMagneticDisk"}, {"quad-arrow", "quadArrow"}, {"circular-arrow", "circularArrow"}, {"diamond", "diamond"}, {"parallelogram", "parallelogram"}, {"trapezoid", "flowChartManualOperation"}, {"pentagon", "pentagon"}, {"sun", "sun"}, {"moon", "moon"}, {"heart", "heart"}, {"frame", "frame"}, {"quad-bevel", "bevel"}, {"vertical-scroll", "verticalScroll"}, {"horizontal-scroll", "horizontalScroll"}, {"brace-pair", "bracePair"}, {"bracket-pair", "bracketPair"}, {"bang", "irregularSeal1"}, {"line-callout-1", "borderCallout1"}, {"line-callout-2", "borderCallout2"}, {"octagon", "octagon"}, {"hexagon", "hexagon"}};
            if (const auto i = same.find(type); i != same.end()) type = i->second;
            // The path as written, when it is plain drawing: the formulas of the others are the presets' own.
            const std::string path = t.At(g, "draw:enhanced-path");
            if (type == "non-primitive" || type.empty()) {
                std::string d;
                bool plain = !path.empty();
                for (size_t i = 0; i < path.size() && plain; ++i) { const char c = path[i]; if (c == 'N' || c == 'F' || c == 'S') continue; if (isalpha(static_cast<unsigned char>(c)) && !strchr("MLCZQe", c)) plain = false; if (c == '?' || c == '$') plain = false; d += c; }
                double v[4] = {0, 0, 21600, 21600};
                sscanf_s(t.At(g, "svg:viewBox").c_str(), "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]);
                if (plain) { s.outline = shape::Svg(d, v[0], v[1], v[2], v[3], w, h); if (!s.outline.paths.empty()) return; }
                type = "rect";
            }
            if (t.At(g, "draw:mirror-horizontal") == "true") s.flipH = true;
            if (t.At(g, "draw:mirror-vertical") == "true") s.flipV = !s.flipV;
            shape::Adjust a;
            if (t.At(g, "draw:type").rfind("ooxml-", 0) == 0) { const auto mod = t.At(g, "draw:modifiers"); const char* q = mod.c_str(); for (int i = 1; *q && i < 9; ++i) { char* e = nullptr; const double v = strtod(q, &e); if (e == q) break; a.push_back({i == 1 ? "adj" : "adj" + std::to_string(i), v}); if (i == 1) a.push_back({"adj1", v}); q = e; } }
            else if (type == "roundRect") { const double v = atof(t.At(g, "draw:modifiers").c_str()); a.push_back({"adj", v / 21600 * 100000}); }
            s.outline = shape::Preset(type, a, ew, eh);
            return;
        }
        const float r = Length(t.At(n, "draw:corner-radius"));
        s.outline = r > 0 && name != "frame" ? shape::Preset("roundRect", {{"adj", r / std::max(1.f, std::min(w, h)) * 100000}}, ew, eh) : shape::Preset("rect", {}, ew, eh);
    }
    void Notes(const Tree& t, uint32_t n) {
        for (uint32_t k = t[n].kid; k; k = t[k].next) if (t.Name(k) == "frame" && t.At(k, "presentation:class") == "notes") if (const uint32_t b = t.Kid(k, "text-box")) {
            page::Page words;
            std::vector<Block> v;
            odf::Writer w(p_, d_, words);
            w.Blocks(t, b, v);
            for (auto& x : v) if (!x.text.empty()) out_->notes += (out_->notes.empty() ? L"" : L"\n") + x.text;
        }
    }

    Package p_;
    odf::Document d_;
    std::vector<uint32_t> pages_;
    std::vector<int> map_;
    std::vector<std::string> shown_;                       // of the master's own fields
    std::map<std::string, std::wstring> fields_;
    size_t next_ = 0;
    int number_ = 1;
    float w_ = 960, h_ = 540;
    Slide* out_ = nullptr;
};

} // namespace

std::unique_ptr<Reader> ReadOdp(const page::Stop& stop) { return std::make_unique<Odp>(stop); }

} // namespace glimpse::fil::slides
