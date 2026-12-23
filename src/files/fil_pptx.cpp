// Pluto "files" module - PowerPoint presentations (pptx, pptm, ppsx, potx): each slide with what it takes from its layout, master and theme.
#include "fil_slides.h"

namespace glimpse::fil::slides {
namespace {

using namespace opc;
using page::Look;
using page::Run;
constexpr double kDip = 1 / 9525.0;

struct Ink { uint32_t c = 0; float a = 1; bool ok = false; };
void ToHsl(uint32_t c, double& h, double& s, double& l) {
    const double r = (c >> 16 & 255) / 255.0, g = (c >> 8 & 255) / 255.0, b = (c & 255) / 255.0, hi = std::max({r, g, b}), lo = std::min({r, g, b}), d = hi - lo;
    l = (hi + lo) / 2;
    s = d == 0 ? 0 : d / (1 - std::fabs(2 * l - 1));
    h = d == 0 ? 0 : hi == r ? std::fmod((g - b) / d + 6, 6) : hi == g ? (b - r) / d + 2 : (r - g) / d + 4;
    h /= 6;
}
uint32_t FromHsl(double h, double s, double l) {
    h = h - std::floor(h); s = std::clamp(s, 0.0, 1.0); l = std::clamp(l, 0.0, 1.0);
    const double c = (1 - std::fabs(2 * l - 1)) * s, x = c * (1 - std::fabs(std::fmod(h * 6, 2) - 1)), m = l - c / 2;
    const int i = int(h * 6) % 6;
    const double r = i == 0 || i == 5 ? c : i == 1 || i == 4 ? x : 0, g = i == 1 || i == 2 ? c : i == 0 || i == 3 ? x : 0, b = i == 3 || i == 4 ? c : i == 2 || i == 5 ? x : 0;
    auto u = [&](double v) { return uint32_t(std::lround((v + m) * 255)); };
    return u(r) << 16 | u(g) << 8 | u(b);
}

struct Part {
    std::wstring path;
    std::unique_ptr<Tree> t;
    Rels rels;
    const Rel* First(const char* type) const { for (auto& [id, r] : rels) if (!r.outside && r.type == type) return &r; return nullptr; }
};
struct At { const Part* p = nullptr; uint32_t n = 0; explicit operator bool() const { return n != 0; } };

struct Level {   // how a paragraph of one outline level looks
    Block b;
    Look look;
    int bullet = 0;                       // 0 none 1 character 2 number 3 picture
    std::wstring sign, font;
    std::string number;
    int start = 1;
    uint32_t color = kNone;
    float size = 1;
    float beforePct = 0, afterPct = 0;
};
// Slide coordinates of a group's children.
struct Place {
    double sx = 1, sy = 1, ox = 0, oy = 0;
    struct Turn { double cx, cy, deg; bool h, v; };
    std::vector<Turn> turns;              // the groups around, innermost first
};

class Pptx final : public Reader {
public:
    explicit Pptx(const page::Stop& stop) : p_(stop) {}

    bool Open(const std::wstring& path, Deck& d, std::wstring& err) override {
        if (!p_.z.Open(path, 100000, &err)) return false;
        std::wstring main = L"ppt/presentation.xml";
        for (auto& [id, r] : p_.Links(L"")) if (r.type == "officeDocument") main = r.target;
        pres_ = Load(main);
        if (!pres_ || pres_->t->Name(pres_->t->Root()) != "presentation") { err = L"not a presentation"; return false; }
        const Tree& t = *pres_->t;
        const uint32_t root = t.Root(), size = t.Kid(root, "sldSz");
        w_ = d.w = float(std::clamp(Num(t.At(size, "cx"), 9144000) * kDip, 48.0, 6000.0));
        h_ = d.h = float(std::clamp(Num(t.At(size, "cy"), 6858000) * kDip, 48.0, 6000.0));
        first_ = atoi(t.At(root, "firstSlideNum").c_str());
        if (t.At(root, "firstSlideNum").empty()) first_ = 1;
        if (const uint32_t l = t.Kid(root, "sldIdLst")) for (uint32_t k = t[l].kid; k; k = t[k].next) if (t.Name(k) == "sldId") if (auto r = pres_->rels.find(RelId(t[k].attrs)); r != pres_->rels.end() && !r->second.outside) order_.push_back(r->second.target);
        if (order_.empty()) for (auto& [id, r] : pres_->rels) if (r.type == "slideMaster" && !r.outside) { order_.push_back(r.target); template_ = true; break; }   // a template without slides: its master
        if (order_.empty()) { err = L"no slides"; return false; }
        if (auto r = pres_->First("tableStyles")) tables_ = Load(r->target);
        d.count = order_.size();
        d.status = L"PowerPoint presentation";
        return true;
    }

    std::unique_ptr<Slide> Next() override {
        auto s = std::make_unique<Slide>();
        const size_t i = next_++;
        if (i >= order_.size()) return s;
        number_ = int(i) + first_;
        const auto slide = Load(order_[i], false);
        if (!slide) return s;
        out_ = s.get();
        const Tree& t = *slide->t;
        s->hidden = t.At(t.Root(), "show") == "0";
        layout_ = master_ = nullptr;
        slide_ = slide.get();
        if (template_) master_ = slide_;
        else if (auto r = slide->First("slideLayout")) layout_ = Load(r->target).get();
        if (!master_ && layout_) if (auto r = layout_->First("slideMaster")) master_ = Load(r->target).get();
        theme_ = nullptr;
        if (master_) if (auto r = master_->First("theme")) theme_ = Load(r->target).get();
        Colours();
        Background();
        const bool own = On(t[t.Root()].attrs, "showMasterSp", true), below = !layout_ || On((*layout_->t)[layout_->t->Root()].attrs, "showMasterSp", true);
        if (master_ && master_ != slide_ && own && below) Shapes(*master_, true);
        if (layout_ && own) Shapes(*layout_, true);
        Shapes(*slide_, false);
        if (s->title.empty()) for (auto& x : s->shapes) { for (auto& b : x.text) if (!b.text.empty()) { s->title = b.text; break; } if (!s->title.empty()) break; }
        for (auto& c : s->title) if (c < L' ') c = L' ';
        if (auto r = slide->First("notesSlide")) if (const auto n = Load(r->target, false)) Notes(*n, s->notes);
        out_ = nullptr;
        slide_ = nullptr;
        return s;
    }

private:
    std::shared_ptr<Part> Load(const std::wstring& path, bool keep = true) {
        if (const auto i = parts_.find(path); i != parts_.end()) return i->second;
        std::string xml;
        auto part = std::make_shared<Part>();
        if (!p_.Read(path, xml, 48u << 20)) return keep ? parts_[path] = nullptr : nullptr;
        part->path = path;
        part->t = std::make_unique<Tree>(std::move(xml));
        part->rels = p_.Links(path);
        if (keep) parts_[path] = part;
        return part;
    }

    // ---------------------------------------------------------------- colours
    void Colours() {
        scheme_.clear();
        major_ = minor_ = L"";
        if (theme_) {
            const Tree& t = *theme_->t;
            const uint32_t e = t.Kid(t.Root(), "themeElements"), c = t.Kid(e, "clrScheme"), f = t.Kid(e, "fontScheme");
            for (uint32_t k = c ? t[c].kid : 0; k; k = t[k].next) if (const uint32_t v = t.Kid(k, "sysClr")) scheme_[std::string(t.Name(k))] = Hex(t.At(v, "lastClr"), 0); else if (const uint32_t r = t.Kid(k, "srgbClr")) scheme_[std::string(t.Name(k))] = Hex(t.At(r, "val"), 0);
            major_ = Wide(t.At(t.Path(f, {"majorFont", "latin"}), "typeface"));
            minor_ = Wide(t.At(t.Path(f, {"minorFont", "latin"}), "typeface"));
        }
        map_ = {{"bg1", "lt1"}, {"tx1", "dk1"}, {"bg2", "lt2"}, {"tx2", "dk2"}};
        auto use = [&](const Tree& t, uint32_t m) { for (const char* k : {"bg1", "tx1", "bg2", "tx2", "accent1", "accent2", "accent3", "accent4", "accent5", "accent6", "hlink", "folHlink"}) if (const auto v = t.At(m, k); m && !v.empty()) map_[k] = v; };
        if (master_) use(*master_->t, master_->t->Kid(master_->t->Root(), "clrMap"));
        for (const Part* p : {static_cast<const Part*>(layout_), static_cast<const Part*>(slide_)}) if (p) use(*p->t, p->t->Path(p->t->Root(), {"clrMapOvr", "overrideClrMapping"}));
    }
    static uint32_t Hex(const std::string& v, uint32_t missing) { return v.size() == 6 ? uint32_t(strtoul(v.c_str(), nullptr, 16)) : missing; }
    uint32_t Scheme(const std::string& name) const {
        const auto m = map_.find(name);
        const auto s = scheme_.find(m == map_.end() ? name : m->second);
        if (s != scheme_.end()) return s->second;
        return name == "lt1" || name == "bg1" ? 0xFFFFFF : name == "accent1" ? 0x4472C4 : name == "hlink" ? 0x0563C1 : 0;
    }
    Ink ColorIn(const Tree& t, uint32_t n) const {   // the colour element inside n
        for (uint32_t k = n ? t[n].kid : 0; k; k = t[k].next) if (const Ink i = Color(t, k); i.ok) return i;
        return {};
    }
    Ink Color(const Tree& t, uint32_t k) const {
        Ink i;
        const auto name = t.Name(k);
        const auto v = t.At(k, "val");
        if (name == "srgbClr") i.c = Hex(v, 0);
        else if (name == "sysClr") i.c = Hex(t.At(k, "lastClr"), v == "window" ? 0xFFFFFF : 0);
        else if (name == "schemeClr") i.c = v == "phClr" ? ph_ : Scheme(v);
        else if (name == "scrgbClr") { auto u = [&](const char* a) { const double x = std::clamp(Num(t.At(k, a)) / 100000, 0.0, 1.0); return uint32_t(std::lround((x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055) * 255)); }; i.c = u("r") << 16 | u("g") << 8 | u("b"); }
        else if (name == "hslClr") i.c = FromHsl(Num(t.At(k, "hue")) / 21600000, Num(t.At(k, "sat")) / 100000, Num(t.At(k, "lum")) / 100000);
        else if (name == "prstClr") {
            static const std::map<std::string, uint32_t> named = {{"black", 0}, {"white", 0xFFFFFF}, {"red", 0xFF0000}, {"green", 0x008000}, {"blue", 0x0000FF}, {"yellow", 0xFFFF00}, {"gray", 0x808080}, {"grey", 0x808080}, {"orange", 0xFFA500}, {"purple", 0x800080}, {"cyan", 0x00FFFF}, {"magenta", 0xFF00FF},
                {"silver", 0xC0C0C0}, {"navy", 0x000080}, {"teal", 0x008080}, {"maroon", 0x800000}, {"olive", 0x808000}, {"lime", 0x00FF00}, {"ltGray", 0xD3D3D3}, {"dkGray", 0xA9A9A9}, {"dkBlue", 0x00008B}, {"dkRed", 0x8B0000}, {"dkGreen", 0x006400}, {"ltBlue", 0xADD8E6}, {"brown", 0xA52A2A}, {"pink", 0xFFC0CB}, {"gold", 0xFFD700}, {"tomato", 0xFF6347}, {"cornflowerBlue", 0x6495ED}, {"steelBlue", 0x4682B4}};
            const auto f = named.find(v);
            i.c = f == named.end() ? 0x808080 : f->second;
        }
        else return i;
        i.ok = true;
        for (uint32_t m = t[k].kid; m; m = t[m].next) {
            const auto op = t.Name(m);
            const double x = Num(t.At(m, "val")) / 100000;
            double h, s, l;
            if (op == "alpha") i.a = float(std::clamp(x, 0.0, 1.0));
            else if (op == "alphaMod") i.a = float(std::clamp(i.a * x, 0.0, 1.0));
            else if (op == "shade" || op == "tint") {   // toward black or white, in linear light
                auto lin = [](double v2) { return v2 <= 0.04045 ? v2 / 12.92 : std::pow((v2 + 0.055) / 1.055, 2.4); };
                auto back = [](double v2) { v2 = std::clamp(v2, 0.0, 1.0); return v2 <= 0.0031308 ? 12.92 * v2 : 1.055 * std::pow(v2, 1 / 2.4) - 0.055; };
                uint32_t c = 0;
                for (int b = 16; b >= 0; b -= 8) { const double u = lin((i.c >> b & 255) / 255.0); c |= uint32_t(std::lround(back(op == "shade" ? u * x : u * x + 1 - x) * 255)) << b; }
                i.c = c;
            }
            else if (op == "lumMod" || op == "lumOff" || op == "satMod" || op == "satOff" || op == "hueOff" || op == "hueMod" || op == "lum" || op == "sat") {
                ToHsl(i.c, h, s, l);
                if (op == "lumMod") l *= x; else if (op == "lumOff") l += x; else if (op == "satMod") s *= x; else if (op == "satOff") s += x; else if (op == "hueOff") h += x * 100000 / 21600000; else if (op == "hueMod") h *= x; else if (op == "lum") l = x; else s = x;
                i.c = FromHsl(h, s, l);
            }
            else if (op == "gray") { const uint32_t g = uint32_t(0.3 * (i.c >> 16 & 255) + 0.59 * (i.c >> 8 & 255) + 0.11 * (i.c & 255)); i.c = g << 16 | g << 8 | g; }
            else if (op == "inv") i.c ^= 0xFFFFFF;
        }
        return i;
    }

    // ---------------------------------------------------------------- fills and lines
    // The fill among n's children. false: none is given (then the next one up counts).
    bool FillIn(const Part& p, uint32_t n, Fill& f) {
        const Tree& t = *p.t;
        for (uint32_t k = n ? t[n].kid : 0; k; k = t[k].next) if (FillAt(p, k, f)) return true;
        return false;
    }
    bool FillAt(const Part& p, uint32_t k, Fill& f) {
        const Tree& t = *p.t;
        const auto name = t.Name(k);
        if (name == "noFill") { f = {}; return true; }
        if (name == "grpFill") { f = group_; return true; }
        if (name == "solidFill") { const Ink i = ColorIn(t, k); f = {}; f.kind = Fill::Solid; f.color = i.c; f.alpha = i.a; return true; }
        if (name == "pattFill") { const Ink a = ColorIn(t, t.Kid(k, "fgClr")), b = ColorIn(t, t.Kid(k, "bgClr")); f = {}; f.kind = Fill::Solid; f.color = b.ok ? Blend(a.c, b.c) : a.c; return true; }
        if (name == "gradFill") {
            f = {};
            f.kind = Fill::Gradient;
            const uint32_t l = t.Kid(k, "gsLst");
            for (uint32_t s = l ? t[l].kid : 0; s && f.stops.size() < 32; s = t[s].next) if (t.Name(s) == "gs") { const Ink i = ColorIn(t, s); f.stops.push_back({float(std::clamp(Num(t.At(s, "pos")) / 100000, 0.0, 1.0)), i.c, i.a}); }
            std::stable_sort(f.stops.begin(), f.stops.end(), [](auto& a, auto& b) { return a.at < b.at; });
            f.angle = float(Num(t.At(t.Kid(k, "lin"), "ang")) / 60000);
            f.radial = t.Kid(k, "path") != 0;
            if (f.stops.empty()) f.kind = Fill::None;
            return true;
        }
        if (name == "blipFill") {
            f = {};
            page::Picture pic;
            if (!Blip(p, k, pic)) return true;
            f.kind = Fill::Picture;
            f.picture = Picture(pic);
            if (const uint32_t w = t.Kid(k, "tile")) f.tile = float(std::clamp(Num(t.At(w, "sx"), 100000) / 100000, 0.01, 20.0));
            if (const uint32_t a = t.Path(k, {"blip", "alphaModFix"})) f.alpha = float(std::clamp(Num(t.At(a, "amt"), 100000) / 100000, 0.0, 1.0));
            return true;
        }
        return false;
    }
    static uint32_t Blend(uint32_t a, uint32_t b) { uint32_t c = 0; for (int s = 16; s >= 0; s -= 8) c |= ((a >> s & 255) + (b >> s & 255)) / 2 << s; return c; }
    bool Blip(const Part& p, uint32_t k, page::Picture& pic) const {
        const Tree& t = *p.t;
        const uint32_t b = t.Kid(k, "blip");
        const auto r = p.rels.find(RelId(t[b].attrs, "embed"));
        if (!b || r == p.rels.end() || r->second.outside) return false;
        pic.part = r->second.target;
        if (const uint32_t s = t.Kid(k, "srcRect")) { const char* e[] = {"l", "t", "r", "b"}; for (int i = 0; i < 4; ++i) pic.crop[i] = float(std::clamp(Num(t.At(s, e[i])) / 100000, 0.0, 0.95)); }
        return true;
    }
    // A fill of the theme's list, painted with the colour the reference names.
    bool ThemeFill(const Part& p, uint32_t ref, Fill& f) {
        const Tree& t = *p.t;
        const int i = atoi(t.At(ref, "idx").c_str());
        if (!ref || !i || !theme_) return false;
        const Ink ink = ColorIn(t, ref);
        const uint32_t was = ph_;
        ph_ = ink.c;
        const Tree& m = *theme_->t;
        const uint32_t list = m.Path(m.Root(), {"themeElements", "fmtScheme", i >= 1001 ? "bgFillStyleLst" : "fillStyleLst"});
        int at = i >= 1001 ? i - 1000 : i;
        bool ok = false;
        for (uint32_t k = list ? m[list].kid : 0; k; k = m[k].next) if (!m.Name(k).empty() && --at == 0) { ok = FillAt(*theme_, k, f); break; }
        ph_ = was;
        return ok;
    }
    void LineAt(const Part& p, uint32_t ln, Stroke& s) {
        const Tree& t = *p.t;
        if (!ln) return;
        if (const auto w = t.At(ln, "w"); !w.empty()) s.width = float(std::clamp(Num(w) * kDip, 0.0, 400.0));
        FillIn(p, ln, s.fill);
        if (const auto d = t.At(t.Kid(ln, "prstDash"), "val"); !d.empty()) s.dash = d == "solid" ? 0 : d.find("DashDotDot") != std::string::npos ? 4 : d.find("DashDot") != std::string::npos ? 3 : d.find("Dot") != std::string::npos || d == "dot" ? 2 : 1;
        auto end = [&](const char* k, uint8_t& v) { if (const uint32_t e = t.Kid(ln, k)) { const auto y = t.At(e, "type"); v = y.empty() || y == "none" ? 0 : y == "oval" || y == "diamond" ? 2 : 1; } };
        end("headEnd", s.head);
        end("tailEnd", s.tail);
    }
    void ThemeLine(const Part& p, uint32_t ref, Stroke& s) {
        const Tree& t = *p.t;
        int i = atoi(t.At(ref, "idx").c_str());
        if (!ref || !i || !theme_) return;
        const uint32_t was = ph_;
        ph_ = ColorIn(t, ref).c;
        const Tree& m = *theme_->t;
        const uint32_t list = m.Path(m.Root(), {"themeElements", "fmtScheme", "lnStyleLst"});
        for (uint32_t k = list ? m[list].kid : 0; k; k = m[k].next) if (m.Name(k) == "ln" && --i == 0) { LineAt(*theme_, k, s); break; }
        ph_ = was;
    }
    void Background() {
        for (const Part* p : {static_cast<const Part*>(slide_), static_cast<const Part*>(layout_), static_cast<const Part*>(master_)}) {
            if (!p) continue;
            const Tree& t = *p->t;
            const uint32_t bg = t.Path(t.Root(), {"cSld", "bg"});
            if (!bg) continue;
            if (const uint32_t pr = t.Kid(bg, "bgPr")) { if (FillIn(*p, pr, out_->back)) return; }
            else if (const uint32_t ref = t.Kid(bg, "bgRef")) { if (!ThemeFill(*p, ref, out_->back)) { const Ink i = ColorIn(t, ref); out_->back.kind = Fill::Solid; out_->back.color = i.ok ? i.c : 0xFFFFFF; } return; }
        }
        out_->back.kind = Fill::Solid;
        out_->back.color = 0xFFFFFF;
    }

    // ---------------------------------------------------------------- shapes
    void Shapes(const Part& p, bool under) {
        const Tree& t = *p.t;
        group_ = {};
        Children(p, t.Path(t.Root(), {"cSld", "spTree"}), Place{}, under, 0);
        Children(p, t.Path(t.Root(), {"cSld", "controls"}), Place{}, under, 0);
    }
    void Children(const Part& p, uint32_t n, const Place& at, bool under, int depth) {
        const Tree& t = *p.t;
        for (uint32_t k = n && depth < 30 ? t[n].kid : 0; k; k = t[k].next) {
            if (out_->shapes.size() >= 20000 || p_.stop()) return;
            const auto name = t.Name(k);
            if (name == "sp" || name == "cxnSp") One(p, k, at, under);
            else if (name == "pic") Pic(p, k, at);
            else if (name == "grpSp") Group(p, k, at, under, depth);
            else if (name == "control") { if (const uint32_t pic = t.Kid(k, "pic")) Pic(p, pic, at); }
            else if (name == "graphicFrame") Frame(p, k, at, depth);
            else if (name == "AlternateContent") {
                // The newer form when it is made of things known here, else the picture kept for older programs.
                const uint32_t c = t.Kid(k, "Choice"), f = t.Kid(k, "Fallback");
                const auto need = t.At(c, "Requires");
                const bool other = need == "v" || need.rfind("cx", 0) == 0 || need == "am3d" || need == "aink" || need.rfind("p188", 0) == 0;
                Children(p, c && !(other && f) ? c : f, at, under, depth + 1);
            }
        }
    }
    static bool Hidden(const Tree& t, uint32_t n, const char* nv) { const auto v = t.At(t.Path(n, {nv, "cNvPr"}), "hidden"); return v == "1" || v == "true"; }
    struct Box { double x = 0, y = 0, w = 0, h = 0, turn = 0; bool fh = false, fv = false, ok = false; };
    static Box Xfrm(const Tree& t, uint32_t x) {
        Box b;
        const uint32_t o = t.Kid(x, "off"), e = t.Kid(x, "ext");
        if (!x || !o || !e) return b;
        b = {Num(t.At(o, "x")), Num(t.At(o, "y")), Num(t.At(e, "cx")), Num(t.At(e, "cy")), Num(t.At(x, "rot")) / 60000, On(t[x].attrs, "flipH"), On(t[x].attrs, "flipV"), true};
        return b;
    }
    // Into slide coordinates: through the group's scale, then turned and mirrored with the groups around it.
    static void Put(const Box& b, const Place& at, Shape& s) {
        double w = b.w * at.sx, h = b.h * at.sy, cx = (b.x + b.w / 2) * at.sx + at.ox, cy = (b.y + b.h / 2) * at.sy + at.oy, turn = b.turn;
        bool fh = b.fh, fv = b.fv;
        for (auto& g : at.turns) {
            if (g.h) { cx = 2 * g.cx - cx; fh = !fh; turn = -turn; }
            if (g.v) { cy = 2 * g.cy - cy; fv = !fv; turn = -turn; }
            if (g.deg) { const double r = g.deg * 3.14159265358979 / 180, dx = cx - g.cx, dy = cy - g.cy; cx = g.cx + dx * std::cos(r) - dy * std::sin(r); cy = g.cy + dx * std::sin(r) + dy * std::cos(r); turn += g.deg; }
        }
        auto f = [](double v) { return float(std::clamp(v * kDip, -1e5, 1e5)); };
        s.r = D2D1::RectF(f(cx - w / 2), f(cy - h / 2), f(cx + w / 2), f(cy + h / 2));
        s.turn = float(std::fmod(turn, 360));
        s.flipH = fh;
        s.flipV = fv;
    }
    void Group(const Part& p, uint32_t n, const Place& at, bool under, int depth) {
        const Tree& t = *p.t;
        if (Hidden(t, n, "nvGrpSpPr")) return;
        const uint32_t pr = t.Kid(n, "grpSpPr"), x = t.Kid(pr, "xfrm");
        const Box b = Xfrm(t, x);
        Place in = at;
        if (b.ok) {
            const uint32_t co = t.Kid(x, "chOff"), ce = t.Kid(x, "chExt");
            const double cw = Num(t.At(ce, "cx")), ch = Num(t.At(ce, "cy")), kx = cw > 0 ? b.w / cw : 1, ky = ch > 0 ? b.h / ch : 1;
            in.sx = at.sx * kx;
            in.sy = at.sy * ky;
            in.ox = at.ox + at.sx * (b.x - Num(t.At(co, "x")) * kx);
            in.oy = at.oy + at.sy * (b.y - Num(t.At(co, "y")) * ky);
            if (b.turn || b.fh || b.fv) in.turns.insert(in.turns.begin(), {at.ox + at.sx * (b.x + b.w / 2), at.oy + at.sy * (b.y + b.h / 2), b.turn, b.fh, b.fv});
        }
        const Fill was = group_;
        FillIn(p, pr, group_);
        Children(p, n, in, under, depth + 1);
        group_ = was;
    }
    void Outline(const Part& p, uint32_t pr, Shape& s, const char* missing = "rect") {
        const Tree& t = *p.t;
        const double w = (s.r.right - s.r.left) / kDip, h = (s.r.bottom - s.r.top) / kDip;
        if (const uint32_t c = t.Kid(pr, "custGeom")) { s.outline = shape::Custom(t, c, w, h); return; }
        const uint32_t g = t.Kid(pr, "prstGeom");
        shape::Adjust a;
        if (const uint32_t l = t.Kid(g, "avLst")) for (uint32_t k = t[l].kid; k; k = t[k].next) if (const auto f = t.At(k, "fmla"); f.rfind("val ", 0) == 0) a.push_back({t.At(k, "name"), atof(f.c_str() + 4)});
        const auto name = t.At(g, "prst");
        s.outline = shape::Preset(name.empty() ? missing : name, a, w, h);
    }
    struct Holder { std::string type, idx; bool is = false; };
    static Holder PhOf(const Tree& t, uint32_t n) {
        const uint32_t nv = t.Kid(n, "nvSpPr") ? t.Kid(n, "nvSpPr") : t.Kid(n, "nvPicPr") ? t.Kid(n, "nvPicPr") : t.Kid(n, "nvGraphicFramePr");
        const uint32_t ph = t.Path(nv, {"nvPr", "ph"});
        Holder h;
        if (!ph) return h;
        h.is = true;
        h.type = t.At(ph, "type");
        h.idx = t.At(ph, "idx");
        if (h.type.empty()) h.type = "obj";
        return h;
    }
    // The place this one fills on the layout or master.
    static At Find(const Part* p, const Holder& h, bool byType) {
        if (!p || !h.is) return {};
        const Tree& t = *p->t;
        const uint32_t tree = t.Path(t.Root(), {"cSld", "spTree"});
        auto kind = [](const std::string& s) -> std::string { return s == "ctrTitle" ? "title" : s == "obj" || s == "subTitle" || s == "body" || s == "tbl" || s == "chart" || s == "dgm" || s == "media" || s == "clipArt" || s == "pic" ? "body" : s; };
        uint32_t second = 0;
        for (uint32_t k = tree ? t[tree].kid : 0; k; k = t[k].next) {
            if (t.Name(k) != "sp" && t.Name(k) != "pic") continue;
            const Holder o = PhOf(t, k);
            if (!o.is) continue;
            if (!byType && !h.idx.empty() && o.idx == h.idx) return {p, k};
            if (!second && kind(o.type) == kind(h.type) && (byType || h.idx.empty() || kind(h.type) != "body")) second = k;
        }
        return second ? At{p, second} : At{};
    }

    void One(const Part& p, uint32_t n, const Place& at, bool under) {
        const Tree& t = *p.t;
        const Holder h = PhOf(t, n);
        if ((under && h.is) || Hidden(t, n, t.Kid(n, "nvCxnSpPr") ? "nvCxnSpPr" : "nvSpPr")) return;
        std::vector<At> from{{&p, n}};   // this shape, then what it takes the rest from
        if (h.is) { if (const At l = Find(layout_, h, false)) { from.push_back(l); if (const At m = Find(master_, PhOf(*l.p->t, l.n), true)) from.push_back(m); } else if (const At m = Find(master_, h, true)) from.push_back(m); }
        Shape s;
        Box b;
        for (auto& f : from) if (!b.ok) b = Xfrm(*f.p->t, f.p->t->Path(f.n, {"spPr", "xfrm"}));
        if (!b.ok) { if (!h.is) return; b = {0, 0, w_ / kDip, h_ / kDip, 0, false, false, true}; }
        Put(b, at, s);
        uint32_t style = 0;
        for (size_t i = from.size(); i-- > 0;) {   // from the master down
            const Part& q = *from[i].p;
            const Tree& u = *q.t;
            const uint32_t pr = u.Kid(from[i].n, "spPr");
            style = u.Kid(from[i].n, "style");
            if (style) { ThemeFill(q, u.Kid(style, "fillRef"), s.fill); ThemeLine(q, u.Kid(style, "lnRef"), s.line); }
            FillIn(q, pr, s.fill);
            LineAt(q, u.Kid(pr, "ln"), s.line);
            if (u.Kid(pr, "prstGeom") || u.Kid(pr, "custGeom")) Outline(q, pr, s);
        }
        if (s.outline.paths.empty()) Outline(p, t.Kid(n, "spPr"), s, t.Name(n) == "cxnSp" ? "line" : "rect");
        if (On(t[n].attrs, "useBgFill")) s.fill = out_->back;
        TextOf(from, h, s, style ? &p : nullptr, style);
        if (h.type == "title" || h.type == "ctrTitle") if (out_->title.empty()) for (auto& x : s.text) out_->title += (out_->title.empty() || x.text.empty() ? L"" : L" ") + x.text;
        if (s.fill.kind == Fill::None && s.line.fill.kind == Fill::None && std::all_of(s.text.begin(), s.text.end(), [](auto& x) { return x.text.empty(); })) return;
        out_->shapes.push_back(std::move(s));
    }
    void Pic(const Part& p, uint32_t n, const Place& at) {
        const Tree& t = *p.t;
        if (Hidden(t, n, "nvPicPr")) return;
        const uint32_t pr = t.Kid(n, "spPr");
        Box b = Xfrm(t, t.Kid(pr, "xfrm"));
        if (!b.ok) { const Holder h = PhOf(t, n); if (const At l = Find(layout_, h, false)) b = Xfrm(*l.p->t, l.p->t->Path(l.n, {"spPr", "xfrm"})); }
        if (!b.ok) return;
        Shape s;
        Put(b, at, s);
        Outline(p, pr, s);
        const uint32_t style = t.Kid(n, "style");
        ThemeLine(p, t.Kid(style, "lnRef"), s.line);
        LineAt(p, t.Kid(pr, "ln"), s.line);
        const uint32_t bf = t.Kid(n, "blipFill");
        if (!bf || !FillAt(p, bf, s.fill) || s.fill.kind != Fill::Picture) s.note = L"Picture";
        out_->shapes.push_back(std::move(s));
    }
    void Frame(const Part& p, uint32_t n, const Place& at, int depth) {
        const Tree& t = *p.t;
        if (Hidden(t, n, "nvGraphicFramePr")) return;
        Box b = Xfrm(t, t.Kid(n, "xfrm"));
        if (!b.ok || (!b.w && !b.h)) { const Holder h = PhOf(t, n); if (const At l = Find(layout_, h, false)) { const Box o = Xfrm(*l.p->t, l.p->t->Path(l.n, {"spPr", "xfrm"})); if (o.ok) b = o; } }
        const uint32_t data = t.Path(n, {"graphic", "graphicData"});
        Shape s;
        Put(b, at, s);
        if (const uint32_t tbl = t.Kid(data, "tbl")) { TableAt(p, tbl, s); out_->shapes.push_back(std::move(s)); return; }
        if (const uint32_t ids = t.Kid(data, "relIds")) {   // SmartArt: the drawing PowerPoint saved with it
            if (const auto d = Diagram(p, RelId(t[ids].attrs, "dm"))) {
                keep_.push_back(d);
                Place in = at;
                in.ox += in.sx * b.x;
                in.oy += in.sy * b.y;
                Children(*d, d->t->Kid(d->t->Root(), "spTree"), in, false, depth + 1);
                return;
            }
        }
        if (const uint32_t o = t.Kid(data, "oleObj")) if (const uint32_t pic = t.Kid(o, "pic")) { Pic(p, pic, at); return; }
        if (const uint32_t o = t.Path(data, {"AlternateContent", "Fallback", "oleObj"})) if (const uint32_t pic = t.Kid(o, "pic")) { Pic(p, pic, at); return; }
        if (const uint32_t c = t.Kid(data, "chart")) if (auto r = p.rels.find(RelId(t[c].attrs)); r != p.rels.end() && !r->second.outside) if (const auto part = Load(r->second.target, false)) {
            ChartStyle st;
            st.fill = [&](uint32_t q, Fill& f) { return FillIn(*part, q, f); };
            st.line = [&](uint32_t q, Stroke& l) { LineAt(*part, q, l); };
            for (int i = 0; i < 6; ++i) st.accent[size_t(i)] = Scheme("accent" + std::to_string(i + 1));
            st.text = Blend(Scheme("tx1"), Scheme("tx1") == 0 ? 0x808080 : Scheme("tx1"));
            st.font = minor_;
            const uint32_t root = part->t->Root();
            if (const Ink i = ColorIn(*part->t, part->t->Path(root, {"txPr", "p", "pPr", "defRPr", "solidFill"})); i.ok) st.text = i.c;
            if (DrawChart(*part->t, s.r, st, out_->shapes)) return;
        }
        if (const uint32_t o = t.Find(data, "oleObj")) if (page::Picture pic; Vml(p, t.At(o, "spid"), pic)) {
            s.fill.kind = Fill::Picture;
            s.fill.picture = Picture(pic);
            s.outline = shape::Preset("rect", {}, (s.r.right - s.r.left) / kDip, (s.r.bottom - s.r.top) / kDip);
            out_->shapes.push_back(std::move(s));
            return;
        }
        if (const uint32_t ids = t.Kid(data, "relIds")) if (DiagramWords(p, RelId(t[ids].attrs, "dm"), s)) { out_->shapes.push_back(std::move(s)); return; }
        s.note = t.Kid(data, "chart") ? L"Chart" : t.Kid(data, "relIds") ? L"Diagram" : L"Embedded object";
        out_->shapes.push_back(std::move(s));
    }
    // The picture of an embedded object in files of Office 2007: a shape of the slide's VML drawing.
    bool Vml(const Part& p, const std::string& spid, page::Picture& pic) {
        for (auto& [id, r] : p.rels) {
            if (spid.empty() || r.outside || r.type != "vmlDrawing") continue;
            const auto v = Load(r.target);
            if (!v) continue;
            const Tree& t = *v->t;
            for (uint32_t k = t.Root() ? t[t.Root()].kid : 0; k; k = t[k].next) {
                if (t.Name(k) != "shape" || (t.At(k, "id") != spid && t.At(k, "o:spid") != spid)) continue;
                const uint32_t i = t.Kid(k, "imagedata");
                const auto q = v->rels.find(t.At(i, "o:relid"));
                if (!i || q == v->rels.end() || q->second.outside) continue;
                pic.part = q->second.target;
                return true;
            }
        }
        return false;
    }
    // A diagram saved without its drawing: at least its words, as a list.
    bool DiagramWords(const Part& p, const std::string& dm, Shape& s) {
        const auto r = p.rels.find(dm);
        const auto d = r != p.rels.end() && !r->second.outside ? Load(r->second.target, false) : nullptr;
        if (!d) return false;
        const Tree& t = *d->t;
        const uint32_t l = t.Kid(t.Root(), "ptLst");
        const auto base = Base("", false);
        for (uint32_t k = l ? t[l].kid : 0; k && s.text.size() < 500; k = t[k].next) {
            const auto type = t.At(k, "type");
            const uint32_t body = t.Kid(k, "t");
            if (t.Name(k) != "pt" || !body || (!type.empty() && type != "node" && type != "asst")) continue;
            auto v = base;
            std::vector<Block> b;
            Paragraphs(*d, body, v, 1, 0, b);
            for (auto& x : b) if (!x.text.empty()) { x.label = L"\x2022"; x.left = 24; x.first = -18; x.align = 0; x.labelLook = x.runs[0].look; s.text.push_back(std::move(x)); }
        }
        if (s.text.empty()) return false;
        s.line.fill.kind = Fill::Solid;
        s.line.fill.color = 0xBFBFBF;
        s.outline = shape::Preset("rect", {}, (s.r.right - s.r.left) / kDip, (s.r.bottom - s.r.top) / kDip);
        return true;
    }
    std::shared_ptr<Part> Diagram(const Part& p, const std::string& dm) {
        const auto r = p.rels.find(dm);
        std::string id;
        if (r != p.rels.end() && !r->second.outside) if (const auto d = Load(r->second.target, false)) if (const uint32_t e = d->t->Find(d->t->Root(), "dataModelExt")) id = d->t->At(e, "relId");
        const Rel* to = nullptr;
        if (const auto q = p.rels.find(id); q != p.rels.end()) to = &q->second;
        else { int n = 0; for (auto& [k, v] : p.rels) if (v.type == "diagramDrawing") { to = &v; ++n; } if (n != 1) to = nullptr; }
        return to && !to->outside ? Load(to->target, false) : nullptr;
    }

    // ---------------------------------------------------------------- text
    void Merge(const Part& p, uint32_t n, Level& l) {   // a:pPr, a:lvl1pPr, a:defPPr
        if (!n) return;
        const Tree& t = *p.t;
        if (const auto v = t.At(n, "marL"); !v.empty()) l.b.left = float(Num(v) * kDip);
        if (const auto v = t.At(n, "marR"); !v.empty()) l.b.right = float(Num(v) * kDip);
        if (const auto v = t.At(n, "indent"); !v.empty()) l.b.first = float(Num(v) * kDip);
        if (const auto v = t.At(n, "algn"); !v.empty()) l.b.align = v == "ctr" ? 1 : v == "r" ? 2 : v == "just" || v == "dist" ? 3 : 0;
        if (const auto v = t.At(n, "rtl"); !v.empty()) l.b.rtl = v == "1" || v == "true";
        for (uint32_t k = t[n].kid; k; k = t[k].next) {
            const auto name = t.Name(k);
            const uint32_t pct = t.Kid(k, "spcPct"), pts = t.Kid(k, "spcPts");
            auto share = [&] { const auto v = t.At(pct, "val"); return float(Num(v) / (!v.empty() && v.back() == '%' ? 100 : 100000)); };
            const float dip = float(Num(t.At(pts, "val")) / 100 * 96 / 72);
            if (name == "lnSpc") l.b.line = pct ? std::clamp(share(), 0.3f, 5.f) : pts ? -std::max(1.f, dip) : 1;
            else if (name == "spcBef") { l.beforePct = pct ? share() : 0; l.b.before = pct ? 0 : dip; }
            else if (name == "spcAft") { l.afterPct = pct ? share() : 0; l.b.after = pct ? 0 : dip; }
            else if (name == "buNone") l.bullet = 0;
            else if (name == "buChar") { l.bullet = 1; l.sign = Wide(t.At(k, "char")); }
            else if (name == "buAutoNum") { l.bullet = 2; l.number = t.At(k, "type"); const auto v = t.At(k, "startAt"); l.start = v.empty() ? 1 : atoi(v.c_str()); }
            else if (name == "buBlip") { l.bullet = 1; l.sign = L"\x2022"; l.font.clear(); }
            else if (name == "buFont") l.font = Wide(t.At(k, "typeface"));
            else if (name == "buFontTx") l.font.clear();
            else if (name == "buClr") { if (const Ink i = ColorIn(t, k); i.ok) l.color = i.c; }
            else if (name == "buClrTx") l.color = kNone;
            else if (name == "buSzPct") l.size = float(std::clamp(Num(t.At(k, "val")) / 100000, 0.25, 4.0));
            else if (name == "defRPr") Chars(p, k, l.look);
        }
    }
    void Chars(const Part& p, uint32_t n, Look& l) {
        if (!n) return;
        const Tree& t = *p.t;
        if (const auto v = t.At(n, "sz"); !v.empty()) l.size = float(std::clamp(Num(v) / 100, 1.0, 400.0));
        if (const auto v = t.At(n, "b"); !v.empty()) l.bold = v == "1" || v == "true";
        if (const auto v = t.At(n, "i"); !v.empty()) l.italic = v == "1" || v == "true";
        if (const auto v = t.At(n, "u"); !v.empty()) l.underline = v != "none";
        if (const auto v = t.At(n, "strike"); !v.empty()) l.strike = v != "noStrike";
        if (const auto v = t.At(n, "cap"); !v.empty()) l.caps = v == "all";
        if (const auto v = t.At(n, "baseline"); !v.empty()) l.script = Num(v) > 0 ? 1 : Num(v) < 0 ? -1 : 0;
        for (uint32_t k = t[n].kid; k; k = t[k].next) {
            const auto name = t.Name(k);
            if (name == "solidFill") { if (const Ink i = ColorIn(t, k); i.ok) l.color = i.c; }
            else if (name == "gradFill") { if (const uint32_t g = t.Path(k, {"gsLst", "gs"})) if (const Ink i = ColorIn(t, g); i.ok) l.color = i.c; }
            else if (name == "highlight") { if (const Ink i = ColorIn(t, k); i.ok) l.back = i.c; }
            else if (name == "latin") { const auto f = Wide(t.At(k, "typeface")); l.font = f.rfind(L"+mj", 0) == 0 ? major_ : f.rfind(L"+mn", 0) == 0 ? minor_ : f; }
            else if (name == "hlinkClick") {
                std::wstring to;
                if (auto r = p.rels.find(RelId(t[k].attrs)); r != p.rels.end()) {
                    to = r->second.target;
                    if (!r->second.outside) { to.clear(); for (size_t i = 0; i < order_.size(); ++i) if (order_[i] == r->second.target) to = L"#" + std::to_wstring(i + 1); }
                }
                if (!to.empty()) { l.link = Link(to); l.color = Scheme("hlink"); l.underline = true; }
            }
        }
    }
    static std::wstring Number(int n, const std::string& type) {
        std::wstring s;
        if (type.rfind("alpha", 0) == 0) s = std::wstring(size_t((std::max(1, n) - 1) / 26 % 10 + 1), wchar_t((type.rfind("alphaLc", 0) == 0 ? L'a' : L'A') + (std::max(1, n) - 1) % 26));
        else if (type.rfind("roman", 0) == 0) {
            static const std::pair<int, const wchar_t*> r[] = {{1000, L"M"}, {900, L"CM"}, {500, L"D"}, {400, L"CD"}, {100, L"C"}, {90, L"XC"}, {50, L"L"}, {40, L"XL"}, {10, L"X"}, {9, L"IX"}, {5, L"V"}, {4, L"IV"}, {1, L"I"}};
            for (int left = std::clamp(n, 0, 9999); auto& x : r) while (left >= x.first) { s += x.second; left -= x.first; }
            if (type.rfind("romanLc", 0) == 0) s = ToLower(s);
        } else s = std::to_wstring(n);
        return type.ends_with("ParenBoth") ? L"(" + s + L")" : type.ends_with("ParenR") ? s + L")" : type.ends_with("Plain") ? s : s + L".";
    }
    static wchar_t Sign(wchar_t c, const std::wstring& font) {   // what symbol fonts draw there, as a character every font has
        const wchar_t k = c >= 0xF000 && c <= 0xF0FF ? wchar_t(c - 0xF000) : c;
        if (_wcsnicmp(font.c_str(), L"Wingdings", 9) == 0) return k == 0xA7 ? 0x25AA : k == 0xD8 ? 0x27A2 : k == 0xFC ? 0x2713 : k == 0xFB ? 0x2717 : k == 0x76 ? 0x2756 : k == 0xE0 || k == 0xE8 ? 0x2192 : k == 0x71 ? 0x2751 : k == 0x6E ? 0x25A0 : k == 0x6C ? 0x25CF : k == 0xA8 || k == 0x6F ? 0x2610 : k == 0x75 ? 0x25C6 : k == 0x9F ? 0x2022 : 0x25AA;
        if (_wcsicmp(font.c_str(), L"Symbol") == 0) return k == 0xB7 ? 0x2022 : k == 0xAE ? 0x2192 : k == 0xD8 ? 0x00AC : c >= 0xF000 && c <= 0xF0FF ? 0x2022 : c;
        return c >= 0xE000 && c <= 0xF8FF ? 0x2022 : c;
    }

    // chain: where the levels come from, the farthest first.
    void Paragraphs(const Part& p, uint32_t body, std::vector<Level>& levels, float scale, float less, std::vector<Block>& to) {
        const Tree& t = *p.t;
        std::map<int, std::pair<std::string, int>> counts;
        bool first = true;
        for (uint32_t k = t[body].kid; k; k = t[k].next) {
            if (t.Name(k) != "p") continue;
            const uint32_t ppr = t.Kid(k, "pPr");
            const int lv = std::clamp(atoi(t.At(ppr, "lvl").c_str()), 0, 8);
            Level l = levels[size_t(lv)];
            Merge(p, ppr, l);
            Block b = l.b;
            b.kind = Block::Para;
            auto put = [&](std::wstring s, const Look& look) {
                if (s.empty()) return;
                for (auto& c : s) if (c == 0xFFFC || (c < L' ' && c != L'\n' && c != L'\t')) c = c == 0x0B ? L'\n' : L' ';
                if (look.caps) for (auto& c : s) c = page::Upper(c);
                const uint32_t at = uint32_t(b.text.size());
                b.text += s;
                b.runs.push_back({at, uint32_t(s.size()), look});
            };
            auto runs = [&](auto&& self, uint32_t n, int depth) -> void {
                for (uint32_t r = t[n].kid; r && depth < 20; r = t[r].next) {
                    const auto name = t.Name(r);
                    if (name == "r" || name == "fld" || name == "br") {
                        Look look = l.look;
                        Chars(p, t.Kid(r, "rPr"), look);
                        look.size = std::max(1.f, look.size * scale);
                        if (name == "br") { put(L"\n", look); continue; }
                        std::string s;
                        if (const uint32_t x = t.Kid(r, "t")) t.Words(x, s);
                        put(name == "fld" && t.At(r, "type") == "slidenum" ? std::to_wstring(number_) : Wide(s), look);
                    }
                    else if (name == "AlternateContent") { if (const uint32_t c = t.Kid(r, "Choice")) self(self, c, depth + 1); }
                    else if (name == "m") { std::string s; t.Words(r, s); Look look = l.look; look.size *= scale; look.font = L"Cambria Math"; put(Wide(s), look); }
                }
            };
            runs(runs, k, 0);
            if (b.runs.empty()) { Look e = l.look; Chars(p, t.Kid(k, "endParaRPr"), e); e.size = std::max(1.f, e.size * scale); b.runs.push_back({0, 0, e}); }
            const float dip = b.runs[0].look.size * 96 / 72;
            if (l.beforePct) b.before = dip * l.beforePct;
            if (l.afterPct) b.after = dip * l.afterPct;
            if (first) b.before = 0;
            first = false;
            if (b.line > 0) b.line = std::max(0.3f, b.line - less);
            if (l.bullet == 2) {
                auto& c = counts[lv];
                if (c.first != l.number) c = {l.number, l.start - 1};
                if (!b.text.empty()) { ++c.second; b.label = Number(c.second, l.number); }
            } else if (l.bullet == 1 && !b.text.empty()) for (wchar_t c : l.sign) b.label += Sign(c, l.font);
            if (l.bullet != 2 && !b.text.empty()) counts.erase(lv);
            for (auto it = counts.upper_bound(lv); it != counts.end();) it = counts.erase(it);
            if (!b.label.empty()) {
                b.labelLook = b.runs[0].look;
                b.labelLook.underline = b.labelLook.strike = false;
                b.labelLook.link = -1;
                b.labelLook.script = 0;
                if (l.bullet == 1) { b.labelLook.bold = b.labelLook.italic = false; if (!l.font.empty() && _wcsnicmp(l.font.c_str(), L"Wingdings", 9) && _wcsicmp(l.font.c_str(), L"Symbol")) b.labelLook.font = l.font.rfind(L"+m", 0) == 0 ? minor_ : l.font; }
                b.labelLook.size *= l.size;
                if (l.color != kNone) b.labelLook.color = l.color;
            }
            to.push_back(std::move(b));
        }
    }
    std::vector<Level> Base(const std::string& type, bool placeholder) {
        std::vector<Level> v(9);
        for (auto& l : v) { l.look.size = 18; l.look.font = minor_; l.look.color = Scheme("tx1"); }
        static const char* names[] = {"lvl1pPr", "lvl2pPr", "lvl3pPr", "lvl4pPr", "lvl5pPr", "lvl6pPr", "lvl7pPr", "lvl8pPr", "lvl9pPr"};
        auto use = [&](const Part* p, uint32_t list) { if (p && list) for (int i = 0; i < 9; ++i) { Merge(*p, p->t->Kid(list, "defPPr"), v[size_t(i)]); Merge(*p, p->t->Kid(list, names[i]), v[size_t(i)]); } };
        use(pres_.get(), pres_->t->Kid(pres_->t->Root(), "defaultTextStyle"));
        if (master_ && placeholder) {
            const bool title = type == "title" || type == "ctrTitle", other = type == "dt" || type == "ftr" || type == "sldNum" || type == "hdr";
            use(master_, master_->t->Path(master_->t->Root(), {"txStyles", title ? "titleStyle" : other ? "otherStyle" : "bodyStyle"}));
        }
        return v;
    }
    void Lists(const Part& p, uint32_t list, std::vector<Level>& v) {
        static const char* names[] = {"lvl1pPr", "lvl2pPr", "lvl3pPr", "lvl4pPr", "lvl5pPr", "lvl6pPr", "lvl7pPr", "lvl8pPr", "lvl9pPr"};
        if (list) for (int i = 0; i < 9; ++i) { Merge(p, p.t->Kid(list, "defPPr"), v[size_t(i)]); Merge(p, p.t->Kid(list, names[i]), v[size_t(i)]); }
    }
    void TextOf(const std::vector<At>& from, const Holder& h, Shape& s, const Part* styled, uint32_t style) {
        const Part& p = *from[0].p;
        const Tree& t = *p.t;
        const uint32_t body = t.Kid(from[0].n, "txBody");
        if (!body) return;
        float scale = 1, less = 0;
        for (size_t i = from.size(); i-- > 0;) {
            const Tree& u = *from[i].p->t;
            const uint32_t b = u.Path(from[i].n, {"txBody", "bodyPr"});
            if (!b) continue;
            const char* e[] = {"lIns", "tIns", "rIns", "bIns"};
            for (int k = 0; k < 4; ++k) if (const auto v = u.At(b, e[k]); !v.empty()) s.inset[k] = float(Num(v) * kDip);
            if (const auto v = u.At(b, "anchor"); !v.empty()) s.anchor = v == "ctr" ? 1 : v == "b" ? 2 : 0;
            if (const auto v = u.At(b, "wrap"); !v.empty()) s.wrap = v != "none";
            if (const auto v = u.At(b, "vert"); !v.empty()) s.textTurn = v == "vert270" ? 270.f : v == "horz" ? 0.f : 90.f;
            if (const auto v = u.At(b, "rot"); !v.empty()) s.textTurn += float(Num(v) / 60000);
            if (u.Kid(b, "noAutofit") || u.Kid(b, "spAutoFit")) { scale = 1; less = 0; }
            if (const uint32_t f = u.Kid(b, "normAutofit")) { scale = float(std::clamp(Num(u.At(f, "fontScale"), 100000) / 100000, 0.1, 1.0)); less = float(std::clamp(Num(u.At(f, "lnSpcReduction")) / 100000, 0.0, 0.6)); }
        }
        std::vector<Level> v = Base(h.type, h.is);
        if (styled) {   // the shape's style: the colour of its words
            const Tree& u = *styled->t;
            const uint32_t f = u.Kid(style, "fontRef");
            if (const Ink i = ColorIn(u, f); i.ok) for (auto& l : v) l.look.color = i.c;
            if (u.At(f, "idx") == "major") for (auto& l : v) l.look.font = major_;
        }
        for (size_t i = from.size(); i-- > 0;) Lists(*from[i].p, from[i].p->t->Path(from[i].n, {"txBody", "lstStyle"}), v);
        Paragraphs(p, body, v, scale, less, s.text);
        if (h.type == "title" || h.type == "ctrTitle") for (auto& b : s.text) b.kind = Block::Title;
    }

    // ---------------------------------------------------------------- tables
    struct TablePart { bool fillSet = false, bold = false, boldSet = false; uint32_t fill = kNone, color = kNone; bool edgeSet[6] = {}; uint32_t edge[6] = {kNone, kNone, kNone, kNone, kNone, kNone}; };
    void TableAt(const Part& p, uint32_t n, Shape& s) {
        const Tree& t = *p.t;
        const uint32_t pr = t.Kid(n, "tblPr");
        auto on = [&](const char* a) { return pr && On(t[pr].attrs, a); };
        std::string id;
        if (const uint32_t i = t.Kid(pr, "tableStyleId")) t.Words(i, id);
        std::map<std::string, TablePart> style;
        uint32_t st = 0;
        if (tables_) for (uint32_t k = (*tables_->t)[tables_->t->Root()].kid; k; k = (*tables_->t)[k].next) if (tables_->t->At(k, "styleId") == id) st = k;
        if (st) {
            const Tree& u = *tables_->t;
            for (uint32_t k = u[st].kid; k; k = u[k].next) {
                TablePart& a = style[std::string(u.Name(k))];
                if (const uint32_t x = u.Kid(k, "tcTxStyle")) { if (const auto b = u.At(x, "b"); !b.empty()) { a.boldSet = true; a.bold = b == "on"; } if (const Ink i = ColorIn(u, x); i.ok) a.color = i.c; }
                const uint32_t tc = u.Kid(k, "tcStyle"), fill = u.Kid(tc, "fill"), bd = u.Kid(tc, "tcBdr");
                Fill f;
                if (fill && FillIn(*tables_, fill, f)) { a.fillSet = true; a.fill = f.kind == Fill::Solid ? f.color : f.kind == Fill::Gradient ? f.stops[0].color : kNone; }
                else if (const uint32_t ref = u.Kid(tc, "fillRef")) if (ThemeFill(*tables_, ref, f)) { a.fillSet = true; a.fill = f.kind == Fill::Solid ? f.color : f.kind == Fill::Gradient ? f.stops[0].color : kNone; }
                static const char* e[] = {"left", "top", "right", "bottom", "insideH", "insideV"};
                for (int i = 0; bd && i < 6; ++i) if (const uint32_t x = u.Kid(bd, e[i])) { Stroke l; if (const uint32_t r = u.Kid(x, "lnRef")) ThemeLine(*tables_, r, l); LineAt(*tables_, u.Kid(x, "ln"), l); a.edgeSet[i] = true; a.edge[i] = l.fill.kind == Fill::Solid ? l.fill.color : kNone; }
            }
        } else if (id == "{5C22544A-7EE6-4342-B048-85BDC9FD1C3A}") {   // "Medium Style 2 - Accent 1", which files name without bringing it along
            const uint32_t accent = Scheme("accent1"), light = Scheme("lt1");
            auto tint = [&](double x) { double h, sat, l; ToHsl(accent, h, sat, l); return FromHsl(h, sat, l + (1 - l) * x); };
            TablePart& w = style["wholeTbl"];
            w.fillSet = true; w.fill = tint(0.8); w.color = Scheme("dk1");
            for (int i = 0; i < 6; ++i) { w.edgeSet[i] = true; w.edge[i] = light; }
            style["band1H"].fillSet = true; style["band1H"].fill = tint(0.6);
            for (const char* k : {"firstRow", "firstCol", "lastRow", "lastCol"}) { auto& a = style[k]; a.fillSet = a.boldSet = a.bold = true; a.fill = accent; a.color = light; }
        }
        page::Table tb;
        tb.pad = 9.6f;
        tb.vpad = 4.8f;
        if (const uint32_t g = t.Kid(n, "tblGrid")) for (uint32_t k = t[g].kid; k && tb.cols.size() < 256; k = t[k].next) if (t.Name(k) == "gridCol") tb.cols.push_back(std::max(1.f, float(Num(t.At(k, "w")) * kDip)));
        float sum = 0;
        for (float c : tb.cols) sum += c;
        std::vector<uint32_t> rows;
        for (uint32_t k = t[n].kid; k; k = t[k].next) if (t.Name(k) == "tr" && rows.size() < 5000) rows.push_back(k);
        const std::vector<Level> base = Base("", false);
        for (size_t r = 0; r < rows.size(); ++r) {
            page::Row row;
            row.height = float(Num(t.At(rows[r], "h")) * kDip);
            int col = -1;
            for (uint32_t c = t[rows[r]].kid; c; c = t[c].next) {
                if (t.Name(c) != "tc") continue;
                if (++col >= 256) break;
                if (On(t[c].attrs, "hMerge") || On(t[c].attrs, "vMerge")) continue;
                page::Cell cell;
                cell.col = col;
                const auto gs = t.At(c, "gridSpan"), rs = t.At(c, "rowSpan");
                cell.span = std::clamp(gs.empty() ? 1 : atoi(gs.c_str()), 1, 256);
                cell.rows = std::clamp(rs.empty() ? 1 : atoi(rs.c_str()), 1, 5000);
                const bool top = r == 0, last = r + 1 == rows.size(), left = col == 0, right = size_t(col + cell.span) >= tb.cols.size();
                std::vector<Level> v = base;
                auto use = [&](const char* k) {
                    const auto i = style.find(k);
                    if (i == style.end()) return;
                    const TablePart& a = i->second;
                    const bool whole = !strcmp(k, "wholeTbl");
                    if (a.fillSet) cell.fill = a.fill;
                    for (auto& l : v) { if (a.color != kNone) l.look.color = a.color; if (a.boldSet) l.look.bold = a.bold; }
                    const bool outer[4] = {left, top, right, last};
                    for (int e = 0; e < 4; ++e) { const int q = whole && !outer[e] ? (e == 0 || e == 2 ? 5 : 4) : e; if (a.edgeSet[q]) cell.edge[e] = a.edge[q]; }
                };
                use("wholeTbl");
                if (on("bandRow")) use((r - (on("firstRow") ? 1 : 0)) % 2 == 0 ? "band1H" : "band2H");
                if (on("firstCol") && left) use("firstCol");
                if (on("lastCol") && right) use("lastCol");
                if (on("lastRow") && last) use("lastRow");
                if (on("firstRow") && top) use("firstRow");
                const uint32_t tp = t.Kid(c, "tcPr");
                Fill f;
                if (FillIn(p, tp, f)) cell.fill = f.kind == Fill::Solid ? f.color : f.kind == Fill::Gradient ? f.stops[0].color : kNone;
                static const char* e[] = {"lnL", "lnT", "lnR", "lnB"};
                for (int i = 0; i < 4; ++i) if (const uint32_t x = t.Kid(tp, e[i])) { Stroke l; LineAt(p, x, l); if (l.fill.kind == Fill::Solid) cell.edge[i] = l.fill.color; else if (t.Kid(x, "noFill")) cell.edge[i] = kNone; }
                const auto an = t.At(tp, "anchor");
                cell.valign = an == "ctr" ? 1 : an == "b" ? 2 : 0;
                if (const uint32_t body = t.Kid(c, "txBody")) Paragraphs(p, body, v, 1, 0, cell.blocks);
                if (cell.blocks.empty()) { Block b; b.runs.push_back({0, 0, base[0].look}); cell.blocks.push_back(b); }
                row.cells.push_back(std::move(cell));
            }
            tb.rows.push_back(std::move(row));
        }
        if (sum > 0) s.r.right = s.r.left + sum;
        Block b;
        b.kind = Block::Grid;
        b.table = int(out_->tables.size());
        out_->tables.push_back(std::move(tb));
        s.text.push_back(std::move(b));
        for (float& i : s.inset) i = 0;
    }

    void Notes(const Part& p, std::wstring& to) const {
        const Tree& t = *p.t;
        const uint32_t tree = t.Path(t.Root(), {"cSld", "spTree"});
        for (uint32_t k = tree ? t[tree].kid : 0; k; k = t[k].next) {
            if (t.Name(k) != "sp" || PhOf(t, k).type != "body") continue;
            const uint32_t b = t.Kid(k, "txBody");
            for (uint32_t q = b ? t[b].kid : 0; q; q = t[q].next) if (t.Name(q) == "p") { std::string s; for (uint32_t r = t[q].kid; r; r = t[r].next) if (const uint32_t x = t.Kid(r, "t")) t.Words(x, s); if (!s.empty()) to += (to.empty() ? L"" : L"\n") + Wide(s); }
        }
    }

    Package p_;
    std::map<std::wstring, std::shared_ptr<Part>> parts_;
    std::vector<std::shared_ptr<Part>> keep_;
    std::shared_ptr<Part> pres_, tables_;
    std::vector<std::wstring> order_;
    size_t next_ = 0;
    int number_ = 1, first_ = 1;
    float w_ = 960, h_ = 540;
    bool template_ = false;
    Slide* out_ = nullptr;
    Part *slide_ = nullptr, *layout_ = nullptr, *master_ = nullptr, *theme_ = nullptr;
    std::map<std::string, uint32_t> scheme_;
    std::map<std::string, std::string> map_;
    std::wstring major_, minor_;
    uint32_t ph_ = 0;
    Fill group_;
};

} // namespace

std::unique_ptr<Reader> ReadPptx(const page::Stop& stop) { return std::make_unique<Pptx>(stop); }

} // namespace glimpse::fil::slides
