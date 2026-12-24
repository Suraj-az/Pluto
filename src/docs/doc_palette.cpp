// Pluto docs module - colour palettes: Photoshop swatches (.aco) and Adobe Swatch Exchange (.ase). Each colour with its name; a click
// selects one, Ctrl+C copies it. The numbers are kept as they were saved, what is shown on screen is sRGB.
#include "doc_common.h"
#include <array>
#include <cmath>

namespace glimpse {
namespace docs {
namespace {

constexpr float kTile = 118.f, kGap = 12.f, kEdge = 24.f, kSwatch = 64.f, kRow = kSwatch + 58.f, kHead = 40.f;
constexpr size_t kMaxColors = 20000, kMaxFile = 32u << 20;

struct Swatch {
    std::wstring name, own;      // own: in the space it was saved in, empty when that is RGB
    uint32_t rgb = 0;
    bool known = false;          // false: a space only its program can show
};
struct Palette {
    std::vector<Swatch> colors;
    std::vector<std::pair<size_t, std::wstring>> groups;     // where one begins, and its name
    std::wstring kind;
    bool cut = false;
};

class Bytes {        // big-endian; past the end it says so and gives 0
public:
    Bytes(const std::string& s, size_t from, size_t to) : s_(&s), p_(from), end_(std::min(to, s.size())) {}
    bool bad = false;
    size_t Left() const { return end_ - p_; }
    size_t At() const { return p_; }
    uint32_t U(int n) { if (Left() < size_t(n)) { bad = true; p_ = end_; return 0; } uint32_t v = 0; while (n--) v = v << 8 | uint8_t((*s_)[p_++]); return v; }
    float F() { const uint32_t v = U(4); float f; memcpy(&f, &v, 4); if (!std::isfinite(f)) { bad = true; f = 0; } return f; }
    std::wstring Text(size_t units) {       // ends with a zero
        std::wstring w;
        if (units > Left() / 2) { bad = true; return w; }
        while (units--) { const wchar_t c = wchar_t(U(2)); if (c && w.size() < 200) w += c < 32 ? L' ' : c; }
        return w;
    }

private:
    const std::string* s_;
    size_t p_, end_;
};

uint32_t Pack(double r, double g, double b) {
    const auto c = [](double v) { return uint32_t(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
    return c(r) << 16 | c(g) << 8 | c(b);
}
uint32_t FromHsb(double h, double s, double v) {
    const auto f = [&](double n) { const double k = std::fmod(n + h / 60, 6); return v - v * s * std::max(0.0, std::min({k, 4 - k, 1.0})); };
    return Pack(f(5), f(3), f(1));
}
uint32_t FromLab(double L, double a, double b) {       // D50, as Adobe keeps it
    const double y = (L + 16) / 116, x = y + a / 500, z = y - b / 200;
    const auto g = [](double t) { return t > 6.0 / 29 ? t * t * t : (t - 4.0 / 29) * 108 / 841; };
    const double X = g(x) * .96422, Y = g(y), Z = g(z) * .82521;
    const auto o = [](double v) { return v <= .0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - .055; };
    return Pack(o(3.1338561 * X - 1.6168667 * Y - .4906146 * Z), o(-.9787684 * X + 1.9161415 * Y + .0334540 * Z), o(.0719453 * X - .2289914 * Y + 1.4052427 * Z));
}
void Cmyk(Swatch& s, double c, double m, double y, double k) {     // parts of 1. Without a print profile, so near but not exact
    s.own = Format(L"CMYK  %.0f  %.0f  %.0f  %.0f", c * 100, m * 100, y * 100, k * 100);
    s.rgb = Pack((1 - c) * (1 - k), (1 - m) * (1 - k), (1 - y) * (1 - k));
    s.known = true;
}
void Lab(Swatch& s, double L, double a, double b) { s.own = Format(L"Lab  %.0f  %.0f  %.0f", L, std::round(a) + 0.0, std::round(b) + 0.0); s.rgb = FromLab(L, a, b); s.known = true; }
void Gray(Swatch& s, double v) { s.own = Format(L"Gray  %.0f%%", v * 100); s.rgb = Pack(v, v, v); s.known = true; }

// Version 1 without names comes first, version 2 repeats it with them.
bool ReadAco(const std::string& d, Palette& p, std::wstring& err) {
    size_t at = 0;
    for (int part = 0; part < 2 && at + 4 <= d.size(); ++part) {
        Bytes b(d, at, d.size());
        const uint32_t version = b.U(2), n = b.U(2);
        if (version != 1 && version != 2) { if (part) break; err = L"not a swatch file"; return false; }
        if (b.Left() < size_t(n) * (version == 1 ? 10 : 14) && !part && !n) { err = L"no colours in it"; return false; }
        std::vector<Swatch> all;
        for (uint32_t i = 0; i < n && !b.bad; ++i) {
            Swatch s;
            const uint32_t space = b.U(2);
            const std::array<uint32_t, 4> v{b.U(2), b.U(2), b.U(2), b.U(2)};
            if (version == 2) { const uint32_t len = b.U(4); s.name = b.Text(len); }
            if (b.bad) break;
            switch (space) {
            case 0: s.rgb = Pack(v[0] / 65535.0, v[1] / 65535.0, v[2] / 65535.0); s.known = true; break;
            case 1: s.rgb = FromHsb(v[0] * 360 / 65535.0, v[1] / 65535.0, v[2] / 65535.0); s.own = Format(L"HSB  %.0f\x00B0  %.0f%%  %.0f%%", v[0] * 360 / 65535.0, v[1] / 655.35, v[2] / 655.35); s.known = true; break;
            case 2: Cmyk(s, 1 - v[0] / 65535.0, 1 - v[1] / 65535.0, 1 - v[2] / 65535.0, 1 - v[3] / 65535.0); break;
            case 7: Lab(s, v[0] / 100.0, int16_t(v[1]) / 100.0, int16_t(v[2]) / 100.0); break;
            case 8: Gray(s, std::min(v[0] / 10000.0, 1.0)); break;
            default: s.own = space == 3 ? L"Pantone" : space == 4 ? L"Focoltone" : space == 5 ? L"Trumatch" : space == 6 ? L"Toyo" : space == 10 ? L"HKS" : Format(L"Colour space %u", space); break;
            }
            all.push_back(std::move(s));
        }
        p.cut |= b.bad;
        if (all.size() >= p.colors.size()) p.colors = std::move(all);
        at = b.At();
        if (b.bad || version == 2) break;
    }
    if (p.colors.empty()) { err = L"no colours in it"; return false; }
    p.kind = L"Photoshop swatches";
    return true;
}

bool ReadAse(const std::string& d, Palette& p, std::wstring& err) {
    Bytes b(d, 0, d.size());
    // Aseprite pictures and 3ds Max text exports are called .ase as well.
    if (d.size() < 12 || d.compare(0, 4, "ASEF")) { err = d.size() > 6 && uint8_t(d[4]) == 0xE0 && uint8_t(d[5]) == 0xA5 ? L"an Aseprite picture, not a palette" : L"not a palette"; return false; }
    b.U(4); b.U(4);
    const uint32_t blocks = b.U(4);
    bool group = false;
    for (uint32_t i = 0; i < blocks && b.Left() >= 6 && p.colors.size() < kMaxColors; ++i) {
        const uint32_t type = b.U(2), size = b.U(4), at = uint32_t(b.At());
        if (size > b.Left()) { p.cut = true; break; }
        Bytes c(d, at, size_t(at) + size);
        b = Bytes(d, size_t(at) + size, d.size());
        if (type == 0xC001) { const uint32_t len = c.U(2); p.groups.push_back({p.colors.size(), c.Text(len)}); group = true; }
        else if (type == 0xC002) { if (group) p.groups.push_back({p.colors.size(), L""}); group = false; }
        else if (type == 1) {
            Swatch s;
            const uint32_t len = c.U(2);
            s.name = c.Text(len);
            const uint32_t m = c.U(4);
            if (m == 0x52474220) { const float r = c.F(), g = c.F(), x = c.F(); s.rgb = Pack(r, g, x); s.known = true; }
            else if (m == 0x434D594B) { const float x = c.F(), y = c.F(), z = c.F(), k = c.F(); Cmyk(s, std::clamp(x, 0.f, 1.f), std::clamp(y, 0.f, 1.f), std::clamp(z, 0.f, 1.f), std::clamp(k, 0.f, 1.f)); }
            else if (m == 0x4C414220) { const float x = c.F(), y = c.F(), z = c.F(); Lab(s, std::clamp(x, 0.f, 1.f) * 100, std::clamp(y, -128.f, 128.f), std::clamp(z, -128.f, 128.f)); }
            else if (m == 0x47726179 || m == 0x47524159) Gray(s, std::clamp(c.F(), 0.f, 1.f));
            else s.own = L"Unknown colour space";
            if (c.bad) { p.cut = true; continue; }
            p.colors.push_back(std::move(s));
        }
    }
    p.cut |= p.colors.size() >= kMaxColors;
    if (p.colors.empty()) { err = L"no colours in it"; return false; }
    p.kind = L"Adobe swatches";
    return true;
}

std::wstring HexOf(const Swatch& s) { return s.known ? Format(L"#%06X", s.rgb) : std::wstring(); }
std::wstring RgbOf(const Swatch& s) { return s.known ? Format(L"rgb(%u, %u, %u)", s.rgb >> 16, s.rgb >> 8 & 255, s.rgb & 255) : std::wstring(); }

class PaletteView final : public ScrollView {
public:
    using ScrollView::ScrollView;

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(860 * s), int(560 * s));
        auto p = std::make_shared<Palette>();
        auto err = std::make_shared<std::wstring>();
        auto ok = std::make_shared<bool>(false);
        Async([p, err, ok, path = f.path, ase = f.ext == L"ase"] {
                std::string d;
                HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                LARGE_INTEGER n{};
                if (h == INVALID_HANDLE_VALUE) { *err = L"can't be read"; return; }
                if (GetFileSizeEx(h, &n) && n.QuadPart > 0) {
                    d.resize(size_t(std::min<uint64_t>(uint64_t(n.QuadPart), kMaxFile)));
                    DWORD got = 0;
                    if (!ReadFile(h, d.data(), DWORD(d.size()), &got, nullptr)) got = 0;
                    d.resize(got);
                }
                CloseHandle(h);
                *ok = ase ? ReadAse(d, *p, *err) : ReadAco(d, *p, *err);
            },
            [this, p, err, ok] {
                if (!*ok) { host.Fail(*err); return; }
                p_ = p;
                InitView();
                Arrange();
                status_ = p_->kind + L"  \x00B7  " + (p_->colors.size() == 1 ? L"1 colour" : FormatCount(p_->colors.size()) + L" colours") + (p_->cut ? L"  \x00B7  the file is damaged, these could be read" : L"");
                host.SetStatus(status_);
                SetReady();
                Dump();
            });
    }
    void Close() override { ScrollView::Close(); p_.reset(); rows_.clear(); }
    void OnDeviceLost() override { brush_.Reset(); ResetHitBrushes(); }

    bool WantsKey(UINT vk) override {
        if (ScrollView::WantsKey(vk)) return true;
        return sel_ >= 0 && (vk == VK_ESCAPE || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN);
    }
    bool DocKey(UINT vk, bool ctrl, bool shift) override {
        if (sel_ < 0) return false;
        if (keys::Is(L"doc.copy", vk, ctrl, shift)) { CopyText(Main(p_->colors[size_t(sel_)])); return true; }
        if (ctrl || shift) return false;
        const int n = int(p_->colors.size());
        switch (vk) {
        case VK_ESCAPE: Select(-1); return true;
        case VK_LEFT: Select(std::max(sel_ - 1, 0)); return true;
        case VK_RIGHT: Select(std::min(sel_ + 1, n - 1)); return true;
        case VK_UP: case VK_DOWN: {
            int r = RowOf(sel_), c = sel_ - rows_[size_t(r)].first;
            const int step = vk == VK_UP ? -1 : 1;
            for (r += step; r >= 0 && r < int(rows_.size()) && !rows_[size_t(r)].count;) r += step;
            if (r >= 0 && r < int(rows_.size())) Select(rows_[size_t(r)].first + std::min(c, rows_[size_t(r)].count - 1));
            return true;
        }
        }
        return false;
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_LBUTTONDBLCLK) if (const int i = At(pt); i >= 0) { CopyText(Main(p_->colors[size_t(i)])); return true; }
        return ScrollView::OnMouse(msg, pt, wp);
    }

    void BuildMenu(Menu& m) override {
        if (!p_) return;
        const bool on = sel_ >= 0;
        const Swatch s = on ? p_->colors[size_t(sel_)] : Swatch{};
        m.Add(kHex, s.known ? L"Copy " + HexOf(s) : std::wstring(L"Copy HEX"), keys::First(L"doc.copy").c_str(), s.known);
        m.Add(kRgb, s.known ? L"Copy " + RgbOf(s) : std::wstring(L"Copy RGB"), nullptr, s.known);
        if (!s.own.empty()) m.Add(kOwn, L"Copy " + s.own);
        m.Add(kName, L"Copy name", nullptr, on && !s.name.empty());
        m.Separator();
        m.Add(kAll, L"Copy all as a list");
        AddFindItem(m);
    }
    void OnMenu(UINT id) override {
        const Swatch* s = sel_ >= 0 ? &p_->colors[size_t(sel_)] : nullptr;
        if (id == kAll) {
            std::wstring t;
            for (auto& c : p_->colors) t += c.name + L"\t" + HexOf(c) + L"\t" + c.own + L"\r\n";
            CopyText(t, L"Copied " + FormatCount(p_->colors.size()) + L" colours");
        } else if (id >= kHex && id <= kName) { if (s) CopyText(id == kHex ? HexOf(*s) : id == kRgb ? RgbOf(*s) : id == kOwn ? s->own : s->name); }
        else ScrollView::OnMenu(id);
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!p_) return;
        InfoSection a{L"Palette", {{L"Kind", p_->kind}, {L"Colours", FormatCount(p_->colors.size())}}};
        size_t groups = 0, named = 0, unknown = 0, print = 0;
        for (auto& g : p_->groups) groups += !g.second.empty();
        for (auto& c : p_->colors) { named += !c.name.empty(); unknown += !c.known; print += c.own.rfind(L"CMYK", 0) == 0; }
        if (groups) a.rows.push_back({L"Groups", FormatCount(groups)});
        a.rows.push_back({L"With a name", FormatCount(named)});
        if (print) a.rows.push_back({L"CMYK", FormatCount(print) + L", shown without a print profile"});
        if (unknown) a.rows.push_back({L"Not shown", FormatCount(unknown) + L" in a colour space only their program knows"});
        out.push_back(std::move(a));
    }

protected:
    int Count() const override { return int(rows_.size()); }
    float ItemHeight(int i) override { return rows_[size_t(i)].count ? kRow : kHead; }
    float PadTop() const override { return 16.f; }
    float LineStep() const override { return kRow / 2; }
    void OnWidthChanged() override { if (p_) Arrange(); }
    void ContextPoint(D2D1_POINT_2F pt) override { if (const int i = At(pt); i >= 0) Select(i); }
    bool SelectBegin(D2D1_POINT_2F pt, bool) override { Select(At(pt)); return true; }
    bool SelectWordAt(D2D1_POINT_2F pt) override { return At(pt) >= 0; }

    SearchFn MakeSearch(const std::wstring& q, bool mc) override {
        auto p = p_;
        if (!p) return {};
        auto rows = std::make_shared<std::vector<Row>>(rows_);
        return [p, rows, q, mc](std::vector<FindMatch>& out, const std::function<bool()>& stop) {
            for (size_t r = 0; r < rows->size() && !stop(); ++r) for (int i = 0; i < (*rows)[r].count; ++i) {
                const Swatch& s = p->colors[size_t((*rows)[r].first + i)];
                bool hit = false;
                for (const std::wstring& t : {s.name, HexOf(s), s.own}) if (!hit) FindAll(t.data(), t.size(), q, mc, [&](size_t) { hit = true; return false; });
                if (hit) out.push_back({int(r), uint32_t(i), 1});
            }
        };
    }
    void RevealMatch(const FindMatch& m) override { ScrollView::RevealMatch(m); if (m.item < int(rows_.size())) Select(rows_[size_t(m.item)].first + int(m.pos)); }

    void BeginFrame(ID2D1DeviceContext* dc) override { paint_ = std::make_unique<ui::Painter>(dc, host.GetTheme(), host.DWrite()); }
    void EndFrame(ID2D1DeviceContext*) override { paint_.reset(); }
    void DrawItem(ID2D1DeviceContext*, int i, float y, float) override {
        const Theme& th = host.GetTheme();
        ui::Painter& p = *paint_;
        const Row& r = rows_[size_t(i)];
        if (!r.count) { p.Text(r.title, D2D1::RectF(kEdge, y + 6, viewW_ - kEdge, y + kHead - 6), 14.f, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD); return; }
        for (int k = 0; k < r.count; ++k) {
            const Swatch& s = p_->colors[size_t(r.first + k)];
            const float x = kEdge + float(k) * (kTile + kGap);
            const auto box = D2D1::RectF(x, y, x + kTile, y + kSwatch);
            if (s.known) p.FillRound(box, 6, Hex(s.rgb));
            else p.Text(L"Not shown", box, 12.f, th.textDim, 1);
            p.StrokeRound(D2D1::RectF(x + .5f, y + .5f, x + kTile - .5f, y + kSwatch - .5f), 6, th.border);
            if (r.first + k == sel_) p.StrokeRound(D2D1::RectF(x - 3, y - 3, x + kTile + 3, y + kSwatch + 3), 8, th.accent, 2.f);
            const std::wstring hex = HexOf(s), first = s.name.empty() ? hex.empty() ? s.own : hex : s.name;
            p.Text(first, D2D1::RectF(x + 2, y + kSwatch + 4, x + kTile, y + kSwatch + 22), 12.f, th.text);
            p.Text(s.name.empty() ? s.own : hex.empty() ? s.own : hex, D2D1::RectF(x + 2, y + kSwatch + 21, x + kTile, y + kSwatch + 39), 12.f, th.textDim);
        }
    }

    void SayItem(int i, float, std::vector<std::wstring>& lines) const override {
        const Row& r = rows_[size_t(i)];
        if (!r.count) Say(lines, r.title);
        for (int k = r.first; k < r.first + r.count; ++k) {
            const Swatch& s = p_->colors[size_t(k)];
            Say(lines, (s.name.empty() ? L"" : s.name + L", ") + Main(s) + (k == sel_ ? L", selected" : L""));
        }
    }

private:
    enum : UINT { kHex = 1000, kRgb, kOwn, kName, kAll };
    struct Row { int first = 0, count = 0; std::wstring title; };      // count 0: the name of a group

    static std::wstring Main(const Swatch& s) { return s.known ? HexOf(s) : s.own; }
    void Arrange() {
        const int cols = std::max(1, int((viewW_ - 2 * kEdge + kGap) / (kTile + kGap)));
        if (cols == cols_ && !rows_.empty()) return;
        cols_ = cols;
        rows_.clear();
        size_t g = 0;
        for (size_t i = 0; i < p_->colors.size();) {
            size_t end = p_->colors.size();
            for (; g < p_->groups.size() && p_->groups[g].first <= i; ++g) if (!p_->groups[g].second.empty()) { if (!rows_.empty() && !rows_.back().count) rows_.pop_back(); rows_.push_back({int(i), 0, p_->groups[g].second}); }
            if (g < p_->groups.size()) end = p_->groups[g].first;
            for (; i < end; i += size_t(cols)) rows_.push_back({int(i), int(std::min(end - i, size_t(cols))), L""});
            i = end;
        }
        ResetScrollCache();
        if (sel_ >= 0) ScrollToItem(RowOf(sel_)); else ScrollToItem(0);
        Research();
        host.Invalidate();
    }
    int RowOf(int i) const { for (size_t r = 0; r < rows_.size(); ++r) if (rows_[r].count && i < rows_[r].first + rows_[r].count) return int(r); return int(rows_.size()) - 1; }
    int At(D2D1_POINT_2F pt) {
        float top = 0;
        const int r = p_ ? ItemAtY(pt.y, &top) : -1;
        if (r < 0 || !rows_[size_t(r)].count) return -1;
        const float x = pt.x - kEdge, y = pt.y - top - ItemTopPad(r);
        const int c = int(std::floor(x / (kTile + kGap)));
        return x < 0 || c >= rows_[size_t(r)].count || x - float(c) * (kTile + kGap) > kTile || y < 0 || y > kSwatch + 40 ? -1 : rows_[size_t(r)].first + c;
    }
    void Select(int i) {
        if (i == sel_) return;
        sel_ = i;
        if (i >= 0) {
            const Swatch& s = p_->colors[size_t(i)];
            std::wstring t;
            for (const std::wstring& x : {s.name, HexOf(s), RgbOf(s), s.own}) if (!x.empty()) t += (t.empty() ? L"" : L"  \x00B7  ") + x;
            host.SetStatus(t);
            if (const int r = RowOf(i); !ItemFullyVisible(r)) ScrollToItem(r);
        } else host.SetStatus(status_);
        host.Invalidate();
    }
    void CopyText(const std::wstring& t, const std::wstring& said = {}) {
        if (!t.empty() && CopyTextToClipboard(host.Window(), t)) host.SetStatusNote(said.empty() ? L"Copied " + t : said);
    }
    // PLUTO_TEST_DUMP_INFO=1 (tests): what was read.
    void Dump() {
        wchar_t v[4]{};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4)) return;
        size_t g = 0;
        for (size_t i = 0; i < p_->colors.size() && i < 400; ++i) {
            for (; g < p_->groups.size() && p_->groups[g].first <= i; ++g) if (!p_->groups[g].second.empty()) Out(L"palette group = " + p_->groups[g].second);
            const Swatch& s = p_->colors[i];
            Out(L"palette colour = " + s.name + L" | " + HexOf(s) + L" | " + s.own);
        }
    }
    static void Out(const std::wstring& s) { const std::string u = WideToUtf8(s) + "\n"; fwrite(u.data(), 1, u.size(), stdout); fflush(stdout); }

    std::shared_ptr<Palette> p_;
    std::vector<Row> rows_;
    std::unique_ptr<ui::Painter> paint_;
    std::wstring status_;
    int cols_ = 0, sel_ = -1;
};

} // namespace

std::shared_ptr<Previewer> CreatePalettePreviewer(IHost& h) { return std::make_shared<PaletteView>(h); }

} // namespace docs
} // namespace glimpse
