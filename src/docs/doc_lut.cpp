// Pluto docs module - colour look-up tables (.cube, as Adobe describes them and Resolve writes them). A LUT has no picture of its own, so
// a chart drawn here is shown: as it is on the left of the divider, through the LUT on the right.
#include "doc_common.h"
#include <array>
#include <charconv>
#include <cmath>

namespace glimpse {
namespace docs {
namespace {

constexpr int kW = 960, kH = 600;
constexpr int kMax3 = 129, kMax1 = 65536;
constexpr uint64_t kMaxFile = 128ull << 20;

struct Lut {
    std::wstring title;
    int n1 = 0, n3 = 0;                                    // both: the curves come first, then the cube
    float lo1[3]{0, 0, 0}, hi1[3]{1, 1, 1}, lo3[3]{0, 0, 0}, hi3[3]{1, 1, 1};
    std::vector<float> v1, v3;                             // red runs fastest
    float outLo = 0, outHi = 0;
    bool same = false;                                     // changes nothing

    void Curve(float* c) const {
        for (int k = 0; k < 3; ++k) {
            const float t = std::clamp((c[k] - lo1[k]) / (hi1[k] - lo1[k]), 0.f, 1.f) * float(n1 - 1);
            const int i = std::min(int(t), n1 - 2);
            const float a = v1[size_t(i) * 3 + size_t(k)], b = v1[size_t(i + 1) * 3 + size_t(k)];
            c[k] = a + (b - a) * (t - float(i));
        }
    }
    void Cube(float* c) const {
        int i[3]; float f[3];
        for (int k = 0; k < 3; ++k) {
            const float t = std::clamp((c[k] - lo3[k]) / (hi3[k] - lo3[k]), 0.f, 1.f) * float(n3 - 1);
            i[k] = std::min(int(t), n3 - 2);
            f[k] = t - float(i[k]);
        }
        const size_t n = size_t(n3), at = (size_t(i[2]) * n * n + size_t(i[1]) * n + size_t(i[0])) * 3, dx = 3, dy = n * 3, dz = n * n * 3;
        for (size_t k = 0; k < 3; ++k) {
            const float* p = v3.data() + at + k;
            const auto x = [&](size_t o) { return p[o] + (p[o + dx] - p[o]) * f[0]; };
            const float a = x(0) + (x(dy) - x(0)) * f[1], b = x(dz) + (x(dz + dy) - x(dz)) * f[1];
            c[k] = a + (b - a) * f[2];
        }
    }
    void Apply(float* c) const { if (n1) Curve(c); if (n3) Cube(c); }
};

bool ReadCube(const std::string& d, Lut& l, std::wstring& err) {
    const char *p = d.data(), *end = p + d.size();
    if (d.size() > 3 && !d.compare(0, 3, "\xEF\xBB\xBF")) p += 3;
    std::vector<float> v;
    size_t need = 0;
    const auto number = [](const char*& q, const char* e, float& out) {
        while (q < e && (*q == ' ' || *q == '\t')) ++q;
        if (q < e && *q == '+') ++q;
        const auto r = std::from_chars(q, e, out);
        if (r.ec == std::errc::result_out_of_range) out = 0;            // 1e-60 and the like
        else if (r.ec != std::errc() || !std::isfinite(out)) return false;
        q = r.ptr;
        return q == e || *q == ' ' || *q == '\t';
    };
    const auto rest = [](const char* q, const char* e) { while (q < e && (*q == ' ' || *q == '\t')) ++q; return q == e || *q == '#'; };
    while (p < end) {
        const char* e = p;
        while (e < end && *e != '\n' && *e != '\r') ++e;
        const char* q = p;
        p = e < end ? e + 1 : end;
        while (q < e && (*q == ' ' || *q == '\t')) ++q;
        if (q == e || *q == '#') continue;
        if ((*q >= '0' && *q <= '9') || *q == '-' || *q == '+' || *q == '.') {
            if (!need) {
                if (!l.n1 && !l.n3) { err = L"no size before the values"; return false; }
                need = (size_t(l.n1) + size_t(l.n3) * size_t(l.n3) * size_t(l.n3)) * 3;
                if (d.size() < need * 2) { err = L"values are missing"; return false; }
                v.reserve(need);
            }
            float a[3];
            for (float& x : a) if (!number(q, e, x)) { err = L"a line without three numbers"; return false; }
            if (!rest(q, e)) { err = L"a line with more than three numbers"; return false; }
            if (v.size() + 3 > need) { err = L"more values than its size says"; return false; }
            v.insert(v.end(), a, a + 3);
            continue;
        }
        const char* w = q;
        while (q < e && *q != ' ' && *q != '\t') ++q;
        const std::string_view key(w, size_t(q - w));
        if (key == "TITLE") {
            const char *a = static_cast<const char*>(memchr(q, '"', size_t(e - q))), *b = e;
            if (a) { ++a; while (b > a && b[-1] != '"') --b; if (b > a) --b; } else a = q;
            l.title = Utf8ToWide(a, size_t(std::min<ptrdiff_t>(b - a, 240)));
            continue;
        }
        if (need) { err = L"settings between the values"; return false; }
        float a[3]{};
        const bool size1 = key == "LUT_1D_SIZE", size3 = key == "LUT_3D_SIZE", lo = key == "DOMAIN_MIN", hi = key == "DOMAIN_MAX", r1 = key == "LUT_1D_INPUT_RANGE", r3 = key == "LUT_3D_INPUT_RANGE";
        const int count = size1 || size3 ? 1 : r1 || r3 ? 2 : lo || hi ? 3 : 0;
        if (!count) { err = L"a setting Pluto doesn't know: " + Utf8ToWide(key.data(), std::min<size_t>(key.size(), 60)); return false; }
        for (int k = 0; k < count; ++k) if (!number(q, e, a[k])) { err = L"a setting without its number"; return false; }
        if (size1 || size3) {
            const int most = size1 ? kMax1 : kMax3;
            if (a[0] != std::floor(a[0]) || a[0] < 2 || a[0] > float(most)) { err = L"a size Pluto doesn't show"; return false; }
            (size1 ? l.n1 : l.n3) = int(a[0]);
        } else for (int k = 0; k < 3; ++k) {
            if (lo) l.lo1[k] = l.lo3[k] = a[k];
            else if (hi) l.hi1[k] = l.hi3[k] = a[k];
            else { (r1 ? l.lo1 : l.lo3)[k] = a[0]; (r1 ? l.hi1 : l.hi3)[k] = a[1]; }
        }
    }
    if (!need || v.size() != need) { err = L"values are missing"; return false; }
    for (int k = 0; k < 3; ++k) if (!(l.hi1[k] > l.lo1[k]) || !(l.hi3[k] > l.lo3[k])) { err = L"a range without a width"; return false; }
    const auto split = v.begin() + ptrdiff_t(l.n1) * 3;
    l.v1.assign(v.begin(), split);
    l.v3.assign(split, v.end());
    const auto [a, b] = std::minmax_element(l.n3 ? l.v3.begin() : l.v1.begin(), l.n3 ? l.v3.end() : l.v1.end());
    l.outLo = *a; l.outHi = *b;
    l.same = true;
    for (int i = 0; i < 17 * 17 * 17 && l.same; ++i) {
        const float in[3]{float(i % 17) / 16, float(i / 17 % 17) / 16, float(i / 289) / 16};
        float c[3]{in[0], in[1], in[2]};
        l.Apply(c);
        for (int k = 0; k < 3; ++k) l.same &= std::abs(c[k] - in[k]) < .001f;
    }
    return true;
}

// Hues from light to dark, skin and everyday colours, and greys, as steps and as a smooth ramp.
void Chart(int x, int y, float* c) {
    static constexpr uint32_t patch[24] = {0x735244, 0xC29682, 0x627A9D, 0x576C43, 0x8580B1, 0x67BDAA, 0xD67E2C, 0x505BA6, 0xC15A63, 0x5E3C6C, 0x9DBC40, 0xE0A32E,
        0x383D96, 0x469449, 0xAF363C, 0xE7C71F, 0xBB5695, 0x0885A1, 0xF3D3C0, 0xE0AC8E, 0xB97F5E, 0x8C5A3C, 0x5C3826, 0x36211A};
    const auto set = [&](uint32_t v) { c[0] = float(v >> 16) / 255; c[1] = float(v >> 8 & 255) / 255; c[2] = float(v & 255) / 255; };
    if (y < 270) {
        const float h = float(x) / kW * 6, t = float(y) / 269, s = t < .5f ? t * 2 : 1.f, v = t < .5f ? 1.f : 2 - t * 2;
        const auto f = [&](float n) { const float k = std::fmod(n + h, 6.f); return v - v * s * std::max(0.f, std::min({k, 4 - k, 1.f})); };
        c[0] = f(5); c[1] = f(3); c[2] = f(1);
    } else if (y < 470) set(patch[(y - 270) / 100 * 12 + x / 80]);
    else if (y < 535) { const float g = float(x / 80) / 11; c[0] = c[1] = c[2] = g; }
    else c[0] = c[1] = c[2] = float(x) / (kW - 1);
}

std::wstring Num(float v) { std::wstring s = Format(L"%.4g", v); return s == L"-0" ? L"0" : s; }
std::wstring Range(const float* lo, const float* hi) {
    if (lo[0] == lo[1] && lo[1] == lo[2] && hi[0] == hi[1] && hi[1] == hi[2]) return Num(lo[0]) + L" to " + Num(hi[0]);
    std::wstring s;
    for (int k = 0; k < 3; ++k) s += (k ? L", " : L"") + std::wstring(1, L"RGB"[k]) + L" " + Num(lo[k]) + L" to " + Num(hi[k]);
    return s;
}

class LutView final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(kW * s), int(kH * s));
        if (f.size > kMaxFile) { host.Fail(L"too large for a LUT"); return; }
        auto l = std::make_shared<Lut>();
        auto err = std::make_shared<std::wstring>();
        auto px = std::make_shared<std::array<std::vector<uint32_t>, 2>>();
        Async([l, err, px, path = f.path] {
                std::string d;
                HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                LARGE_INTEGER n{};
                if (h == INVALID_HANDLE_VALUE) { *err = L"can't be read"; return; }
                if (GetFileSizeEx(h, &n) && n.QuadPart > 0 && uint64_t(n.QuadPart) <= kMaxFile) {
                    d.resize(size_t(n.QuadPart));
                    DWORD got = 0;
                    if (!ReadFile(h, d.data(), DWORD(d.size()), &got, nullptr)) got = 0;
                    d.resize(got);
                }
                CloseHandle(h);
                if (!ReadCube(d, *l, *err)) { if (err->empty()) *err = L"not a LUT"; return; }
                const auto pack = [](const float* c) {
                    uint32_t v = 0xFF;
                    for (int k = 0; k < 3; ++k) v = v << 8 | uint32_t(std::clamp(c[k], 0.f, 1.f) * 255 + .5f);
                    return v;
                };
                for (auto& p : *px) p.resize(size_t(kW) * kH);
                for (int y = 0; y < kH; ++y) for (int x = 0; x < kW; ++x) {
                    const size_t i = size_t(y) * kW + size_t(x);
                    float c[3];
                    Chart(x, y, c);
                    (*px)[0][i] = pack(c);
                    l->Apply(c);
                    (*px)[1][i] = pack(c);
                }
            },
            [this, l, err, px] {
                if (!err->empty()) { host.Fail(*err); return; }
                l_ = l; px_ = px;
                std::wstring t = Kind();
                if (!l->title.empty()) t = l->title + L"  \x00B7  " + t;
                if (l->same) t += L"  \x00B7  changes nothing";
                host.SetStatus(t);
                SetReady();
                Dump();
            });
    }
    void Close() override { l_.reset(); px_.reset(); OnDeviceLost(); }
    void OnDeviceLost() override { for (auto& b : bmp_) b.Reset(); }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        ui::Painter p(dc, th, host.DWrite());
        for (int i = 0; i < 2; ++i) if (!bmp_[i])
            dc->CreateBitmap(D2D1::SizeU(kW, kH), (*px_)[size_t(i)].data(), kW * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &bmp_[i]);
        const float s = std::max(.05f, std::min((rc.right - rc.left) / kW, (rc.bottom - rc.top) / kH)), w = kW * s, h = kH * s;
        const float x = (rc.left + rc.right - w) / 2, y = (rc.top + rc.bottom - h) / 2, cut = at_ * kW;
        box_ = D2D1::RectF(x, y, x + w, y + h);
        if (bmp_[0]) dc->DrawBitmap(bmp_[0].Get(), D2D1::RectF(x, y, x + cut * s, y + h), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, D2D1::RectF(0, 0, cut, kH));
        if (bmp_[1]) dc->DrawBitmap(bmp_[1].Get(), D2D1::RectF(x + cut * s, y, x + w, y + h), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, D2D1::RectF(cut, 0, kW, kH));
        const float line = x + cut * s;
        const auto label = [&](const wchar_t* t, bool right) {
            const float lw = p.MeasureText(t, 12.f) + 20, lx = right ? x + w - 12 - lw : x + 12;
            if (right ? lx < line + 8 : lx + lw > line - 8) return;
            const auto r = D2D1::RectF(lx, y + 12, lx + lw, y + 36);
            p.FillRound(r, 6, D2D1::ColorF(0, 0, 0, .55f));
            p.Text(t, r, 12.f, D2D1::ColorF(1, 1, 1), 1);
        };
        label(L"Before", false);
        label(L"After", true);
        if (at_ > 0 && at_ < 1) {
            p.FillRound(D2D1::RectF(line - 2, y, line + 2, y + h), 0, D2D1::ColorF(0, 0, 0, .35f));
            p.FillRound(D2D1::RectF(line - 1, y, line + 1, y + h), 0, D2D1::ColorF(1, 1, 1));
            const float c = y + h / 2;
            p.FillRound(D2D1::RectF(line - 5, c - 18, line + 5, c + 18), 5, D2D1::ColorF(1, 1, 1));
        }
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_LBUTTONDOWN && Near(pt)) { drag_ = true; return true; }
        if (msg == WM_MOUSEMOVE && drag_ && (wp & MK_LBUTTON)) { Set((pt.x - box_.left) / std::max(1.f, box_.right - box_.left)); return true; }
        if (msg == WM_LBUTTONDBLCLK && Near(pt)) { Set(.5f); return true; }
        if (msg == WM_LBUTTONUP || msg == WM_MOUSEMOVE) { const bool was = drag_; drag_ = false; return was; }
        return false;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return drag_ || Near(pt) ? LoadCursorW(nullptr, IDC_SIZEWE) : nullptr; }

    void BuildMenu(Menu& m) override {
        m.Radio(1, L"Before and after", at_ > 0 && at_ < 1);
        m.Radio(2, L"Only before", at_ >= 1);
        m.Radio(3, L"Only after", at_ <= 0);
    }
    void OnMenu(UINT id) override { Set(id == 1 ? .5f : id == 2 ? 1.f : 0.f); }
    std::vector<double> SaveView() override { return {at_}; }
    void RestoreView(const std::vector<double>& v) override { if (v.size() == 1) Set(float(v[0])); }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!l_) return;
        InfoSection a{L"LUT", {}};
        if (!l_->title.empty()) a.rows.push_back({L"Title", l_->title});
        a.rows.push_back({L"Kind", Kind()});
        if (l_->n1) a.rows.push_back({l_->n3 ? L"Curves take" : L"Takes", Range(l_->lo1, l_->hi1)});
        if (l_->n3) a.rows.push_back({l_->n1 ? L"Cube takes" : L"Takes", Range(l_->lo3, l_->hi3)});
        a.rows.push_back({L"Gives", Num(l_->outLo) + L" to " + Num(l_->outHi)});
        if (l_->same) a.rows.push_back({L"Effect", L"Changes nothing"});
        a.rows.push_back({L"Shown on", L"A test chart with sRGB values from 0 to 1. Results beyond that are cut off. A LUT for camera footage (log) looks too strong here"});
        out.push_back(std::move(a));
    }

private:
    std::wstring Kind() const {
        const std::wstring c = Format(L"%d \x00D7 %d \x00D7 %d", l_->n3, l_->n3, l_->n3), k = FormatCount(uint64_t(l_->n1)) + L" steps";
        return l_->n1 && l_->n3 ? L"1D and 3D LUT  \x00B7  " + k + L", " + c : l_->n3 ? L"3D LUT  \x00B7  " + c : L"1D LUT  \x00B7  " + k;
    }
    bool Near(D2D1_POINT_2F pt) const {
        const float line = box_.left + at_ * (box_.right - box_.left);
        return at_ > 0 && at_ < 1 && std::abs(pt.x - line) < 10 && pt.y >= box_.top && pt.y < box_.bottom;
    }
    void Set(float v) { at_ = drag_ ? std::clamp(v, .02f, .98f) : std::clamp(v, 0.f, 1.f); host.Invalidate(); }
    // PLUTO_TEST_DUMP_INFO=1 (tests): what some colours become.
    void Dump() {
        wchar_t v[4]{};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4)) return;
        std::vector<InfoSection> s;
        BuildInfo(s);
        std::wstring t;
        for (auto& r : s[0].rows) t += L"lut " + r.key + L" = " + r.value + L"\n";
        for (int i = 0; i < 12; ++i) {
            static constexpr float in[12][3]{{0, 0, 0}, {1, 1, 1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {.5f, .5f, .5f}, {.25f, .5f, .75f}, {.1f, .9f, .4f}, {.8f, .3f, .2f}, {.05f, .05f, .05f}, {.33f, .66f, .99f}, {.7f, .7f, .1f}};
            float c[3]{in[i][0], in[i][1], in[i][2]};
            l_->Apply(c);
            t += Format(L"lut try = %.3f %.3f %.3f > %.5f %.5f %.5f\n", in[i][0], in[i][1], in[i][2], c[0], c[1], c[2]);
        }
        const std::string u = WideToUtf8(t);
        fwrite(u.data(), 1, u.size(), stdout); fflush(stdout);
    }

    std::shared_ptr<Lut> l_;
    std::shared_ptr<std::array<std::vector<uint32_t>, 2>> px_;
    ComPtr<ID2D1Bitmap> bmp_[2];
    D2D1_RECT_F box_{};
    float at_ = .5f;
    bool drag_ = false;
};

} // namespace

std::shared_ptr<Previewer> CreateLutPreviewer(IHost& h) { return std::make_shared<LutView>(h); }

} // namespace docs
} // namespace glimpse
