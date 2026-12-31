// Pluto media module - native controls: the floating control bar (video / audio), the zoom
// pill (stills), the audio card (art, tags, loudness), the waveform seek bar, toasts, flyouts / right-click menus and the
// actions behind them.
//
// Everything runs on the UI thread. The bar is a host overlay (layered popup above mpv's window);
// it repaints only when something it shows changes (second / slider pixel / state), never per
// video frame. Its layout is built with ui::Row + ui::Tok, bar dropdowns are ui::Flyouts;
// right-click menus stay native.
#include "ui/ui_accessible.h"
#include "media_player.h"
#include "media_ui.h"
#include "core/config.h"
#include "core/deps.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/registry.h"
#include "ui/flyout.h"
#include "ui/overlay.h"
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::media {

// ================================================================== shared bar pieces (media_ui.h)
std::wstring Tip(const wchar_t* text, const wchar_t* action) {
    std::wstring k = keys::First(action);
    return k.empty() ? std::wstring(text) : std::wstring(text) + L" (" + k + L")";
}

std::wstring FpsText(double f) {
    std::wstring t = Format(L"%.3f", f);
    while (!t.empty() && t.back() == L'0') t.pop_back();
    if (!t.empty() && t.back() == L'.') t.pop_back();
    return t + L" fps";
}

std::wstring SpeedText(double s) {
    std::wstring t = Format(L"%.2f", s);
    while (!t.empty() && t.back() == L'0') t.pop_back();
    if (!t.empty() && t.back() == L'.') t.pop_back();
    return t + L"×";
}

D2D1_COLOR_F HoverFill(const Theme& th, float a) {
    return ui::WithAlpha(th.subtleHover, th.subtleHover.a * a);
}

void PlayButton(ui::Painter& p, ui::Button& b, bool showPlay) {
    const Theme& th = p.theme;
    float h = b.hoverAnim.Value();
    D2D1_RECT_F r = b.rect;
    float grow = 1.f * h;
    r.left -= grow; r.top -= grow; r.right += grow; r.bottom += grow;
    // The one primary action of the bar: accent disc (Fluent accent button states), glyph in text-on-accent.
    D2D1_COLOR_F fill = b.pressed ? th.accentPressed : ui::Mix(th.accent, th.accentHover, h);
    p.FillRound(r, (r.right - r.left) / 2, fill);
    D2D1_COLOR_F gc = th.textOnAccent;
    D2D1_RECT_F gr = r;
    if (showPlay) { gr.left += 1.5f; gr.right += 1.5f; }   // optical centre of the triangle
    p.Glyph(showPlay ? ui::Icon::Play : ui::Icon::Pause, gr, 16.f, gc);
}

void SkipButton(ui::Painter& p, ID2D1RenderTarget* rt, ID2D1Factory* f, ui::Button& b, bool forward) {
    // Drawn (not a glyph) because Segoe's skip-forward glyph says "30".
    float h = b.hoverAnim.Value();
    if (h > 0.01f || b.pressed) p.FillRound(b.rect, ui::Tok::RadiusSm, HoverFill(p.theme, b.pressed ? 0.7f : h));
    D2D1_COLOR_F c = b.pressed ? ui::WithAlpha(p.theme.text, 0.75f) : p.theme.text;
    float cx = (b.rect.left + b.rect.right) / 2, cy = (b.rect.top + b.rect.bottom) / 2 + 0.5f, r = 9.f;
    float dir = forward ? -1.f : 1.f;   // mirror x for forward
    const float pi = 3.14159265f, a0 = -pi / 2, sweep = 300.f * pi / 180.f;
    ComPtr<ID2D1PathGeometry> g;
    if (FAILED(f->CreatePathGeometry(&g))) return;
    ComPtr<ID2D1GeometrySink> sk;
    g->Open(&sk);
    sk->BeginFigure(D2D1::Point2F(cx + dir * r * std::cos(a0), cy + r * std::sin(a0)), D2D1_FIGURE_BEGIN_HOLLOW);
    float a1 = a0 + sweep;
    sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + dir * r * std::cos(a1), cy + r * std::sin(a1)), D2D1::SizeF(r, r), 0,
                                forward ? D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE : D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
    sk->EndFigure(D2D1_FIGURE_END_OPEN);
    float ax = cx, ay = cy - r;
    sk->BeginFigure(D2D1::Point2F(ax + dir * 1.5f, ay - 3.2f), D2D1_FIGURE_BEGIN_HOLLOW);
    sk->AddLine(D2D1::Point2F(ax - dir * 2.2f, ay));
    sk->AddLine(D2D1::Point2F(ax + dir * 1.5f, ay + 3.2f));
    sk->EndFigure(D2D1_FIGURE_END_OPEN);
    sk->Close();
    ComPtr<ID2D1StrokeStyle> st;
    f->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                     D2D1_LINE_JOIN_ROUND), nullptr, 0, &st);
    rt->DrawGeometry(g.Get(), p.Brush(c), 1.4f, st.Get());
    p.Text(L"10", D2D1::RectF(cx - 8, cy - 6.5f, cx + 8, cy + 6.5f), 8.5f, c, 1, DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

void FlatTextButton(ui::Painter& p, ui::Button& b, const std::wstring& t, bool toggled, bool mono) {
    float h = b.hoverAnim.Value();
    if (toggled) p.FillRound(b.rect, ui::Tok::RadiusSm, p.theme.selection);
    if (h > 0.01f || b.pressed) p.FillRound(b.rect, ui::Tok::RadiusSm, HoverFill(p.theme, b.pressed ? 0.7f : h));
    p.Text(t, b.rect, mono ? ui::Tok::TextSm : ui::Tok::Text, toggled ? p.theme.accent : p.theme.text, 1,
           DWRITE_FONT_WEIGHT_NORMAL);
}

void DropButton(ui::Painter& p, ui::Button& b, const std::wstring& t) {
    float h = b.hoverAnim.Value();
    if (h > 0.01f || b.pressed) p.FillRound(b.rect, ui::Tok::RadiusSm, HoverFill(p.theme, b.pressed ? 0.7f : h));
    D2D1_RECT_F tr = b.rect;
    tr.left += ui::Tok::S2;
    tr.right -= 20;
    p.Text(t, tr, ui::Tok::Text, p.theme.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Glyph(ui::Icon::ChevronDown, D2D1::RectF(b.rect.right - 22, b.rect.top, b.rect.right - ui::Tok::S1 - 2, b.rect.bottom), 9.f,
            p.theme.textDim);
}

void RowSeparators(ui::Painter& p, const ui::Row& r) {
    for (auto& s : r.Separators())
        p.FillRound(s, 0, p.theme.divider);
}

RECT OverlayRectToScreen(HWND overlay, const D2D1_RECT_F& r, float s) {
    RECT wr{};
    GetWindowRect(overlay, &wr);
    return RECT{wr.left + LONG(std::floor(r.left * s)), wr.top + LONG(std::floor(r.top * s)), wr.left + LONG(std::ceil(r.right * s)),
                wr.top + LONG(std::ceil(r.bottom * s))};
}

bool CopyBgraToClipboard(HWND owner, const uint8_t* px, int w, int h, size_t stride) {
    // CF_DIB: bottom-up 32-bit BI_RGB; alpha forced to 255 (some apps read the 4th byte).
    size_t row = size_t(w) * 4, bytes = sizeof(BITMAPINFOHEADER) + row * size_t(h);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return false;
    auto* bih = (BITMAPINFOHEADER*)GlobalLock(g);
    *bih = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), (LONG)w, (LONG)h, 1, 32, BI_RGB};
    bih->biSizeImage = DWORD(row * size_t(h));
    uint8_t* dst = (uint8_t*)(bih + 1);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = px + size_t(h - 1 - y) * stride;
        uint8_t* d = dst + size_t(y) * row;
        memcpy(d, s, row);
        for (size_t x = 3; x < row; x += 4) d[x] = 255;
    }
    GlobalUnlock(g);
    bool ok = false;
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        ok = SetClipboardData(CF_DIB, g) != nullptr;
        CloseClipboard();
    }
    if (!ok) GlobalFree(g);
    return ok;
}

namespace {

constexpr float kZoomW = 204 + 2 * BarGeo::Side, kZoomH = ui::Tok::PillH + BarGeo::Shadow + 2;

// ---- menu / flyout ids (1..9999 belong to the previewer)
enum : UINT {
    kIdPlay = 1, kIdLoop, kIdMute, kIdCopyFrame, kIdSaveFrame, kIdZoomIn, kIdZoomOut, kIdFit, kId100, kIdTimecode, kIdWaveform,
    kIdSpectrogram,
    kIdSpeed0 = 20,                 // + index into kSpeeds
    kIdAudio0 = 100,                // + track id
    kIdSubOff = 200, kIdSub0 = 200, // + track id (ids start at 1)
};
const double kSpeeds[] = {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};

// The time readout's preference (TC or clock), remembered for the process once the user clicks it.
int g_tcPref = -1;

std::wstring FmtTime(double t, bool hours) {
    if (t < 0 || t != t) t = 0;
    long long s = (long long)t;   // floor: a clock that shows 0:10 only once 10 s have passed
    long long h = s / 3600, m = (s / 60) % 60, sec = s % 60;
    return hours ? Format(L"%lld:%02lld:%02lld", h, m, sec) : Format(L"%lld:%02lld", (long long)(s / 60), sec);
}

std::wstring TrackLabel(const Track& t) {
    std::wstring s = t.title.empty() ? Format(L"Track %lld", (long long)t.id) : Utf8ToWide(t.title.c_str());
    std::wstring extra;
    auto add = [&](const std::wstring& x) { if (x.empty()) return; if (!extra.empty()) extra += L", "; extra += x; };
    if (!t.lang.empty()) add(Utf8ToWide(t.lang.c_str()));
    static const std::pair<const char*, const wchar_t*> names[] = {
        {"subrip", L"SRT"}, {"ass", L"ASS"}, {"ssa", L"SSA"}, {"webvtt", L"WebVTT"}, {"mov_text", L"MP4 text"},
        {"hdmv_pgs_subtitle", L"PGS"}, {"dvd_subtitle", L"VobSub"}, {"dvb_subtitle", L"DVB"}, {"eia_608", L"CC"},
        {"aac", L"AAC"}, {"mp3", L"MP3"}, {"opus", L"Opus"}, {"vorbis", L"Vorbis"}, {"flac", L"FLAC"}, {"alac", L"ALAC"},
        {"ac3", L"AC-3"}, {"eac3", L"E-AC-3"}, {"dts", L"DTS"}, {"truehd", L"TrueHD"},
    };
    std::wstring codec;
    for (auto& n : names) if (t.codec == n.first) codec = n.second;
    if (codec.empty() && t.codec.rfind("pcm_", 0) == 0) codec = L"PCM";
    if (codec.empty()) { codec = Utf8ToWide(t.codec.c_str()); for (auto& c : codec) c = (wchar_t)towupper(c); }
    add(codec);
    if (t.type == "audio" && t.channels > 0)
        add(t.channels == 1 ? L"mono" : t.channels == 2 ? L"stereo" : t.channels == 6 ? L"5.1" : t.channels == 8 ? L"7.1"
                                                                                               : Format(L"%lld ch", (long long)t.channels));
    if (t.external) add(L"external");
    return extra.empty() ? s : s + L" (" + extra + L")";
}

D2D1_RECT_F Rc(float l, float t, float w, float h) { return D2D1::RectF(l, t, l + w, t + h); }

ui::FlyoutItem Item(int id, const std::wstring& text, bool checked = false, wchar_t icon = 0, const std::wstring& hint = {}) {
    ui::FlyoutItem it;
    it.id = id;
    it.text = text;
    it.checked = checked;
    it.icon = icon;
    it.hint = hint;
    return it;
}
ui::FlyoutItem Header(const std::wstring& text) { ui::FlyoutItem it; it.text = text; it.header = true; return it; }
ui::FlyoutItem Sep() { ui::FlyoutItem it; it.separator = true; return it; }

// A side larger than the window stops at its edges, a smaller one stays in the middle.
double LimitPan(double pan, double size, double window) {
    const double most = std::max(0.0, (size - window) / 2 / size);
    return std::clamp(pan, -most, most);
}

} // namespace

// ================================================================== overlays
void MediaPreviewer::CreateOverlays() {
    // The callbacks capture `this`: the overlays are owned by this previewer and destroyed in
    // Close() / the destructor, so they never outlive it.
    if (IsStill()) {
        zoomPill_ = host.CreateOverlay();
        zoomPill_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderZoomPill(rt, sz); };
        zoomPill_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w) { return ZoomPillMouse(m, p, w); };
        zoomPill_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            c = {{&pill_w_.minus, L"Zoom out"}, {&pill_w_.pct, Format(L"Zoom %d%%, fit or actual size", (int)std::lround(ZoomPercent()))},
                 {&pill_w_.plus, L"Zoom in"}, {&pill_w_.fit, L"Fit to window"}};
        };
        zoomPill_->Place(ui::Anchor::BottomRight, kZoomW, kZoomH, 10);
        zoomPill_->Poke();
        return;
    }
    bar_ = host.CreateOverlay();
    bar_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderBar(rt, sz); };
    bar_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w) { return BarMouse(m, p, w); };
    bar_->onControls = [this](std::vector<ui::Overlay::Control>& c) {   // play, sound, position and volume are below
        auto& b = bar_w_;
        const auto& ps = Engine::Get().Play();
        b.loop.toggled = ps.loop;
        c = {{&b.time, HasTimecode() ? L"Show source timecode" : L"Show timecode"}, {&b.back, L"Back 10 seconds"}, {&b.fwd, L"Forward 10 seconds"},
             {&b.speed, Format(L"Playback speed, %g times", ps.speed)}, {&b.loop, L"Loop", true},
             {&b.full, IsHostFullscreen() ? L"Exit full screen" : L"Full screen"}, {&b.more, L"Audio, subtitles and more"}};
    };
    bar_->onAccess = [this] {
        if (accessibleBar_[0]) return;
        constexpr const wchar_t* labels[] = {L"Playback", L"Mute", L"Playback position (%)", L"Volume (%)"};
        const ui::AccessibleRole roles[] = {ui::AccessibleRole::Toggle, ui::AccessibleRole::Toggle,
            ui::AccessibleRole::Percent, ui::AccessibleRole::Percent};
        for (int i = 0; i < 4; ++i) accessibleBar_[i] = ui::CreateAccessibleButton(bar_->Hwnd(), labels[i], i + 1, roles[i]);
        bar_->Invalidate();
    };
    bar_->onControl = [this](int id, int change) {
        auto& engine = Engine::Get();
        if (id == 1 && !change) TogglePause();
        else if (id == 2 && !change) ToggleMute();
        else if (change >= 1 && change <= 101) {
            const int percent = change - 1;
            if (id == 3) {
                double duration = Length();
                if (duration > 0) SeekTo(duration * percent / 100.0, true);
            } else if (id == 4) {
                engine.SetDouble("volume", percent);
                if (percent > 0 && engine.Play().mute) engine.SetFlag("mute", false);
            }
        }
    };
    barWave_ = WaveOn();
    bar_->Place(ui::Anchor::BottomCenter, 0, BarGeo::HeightFor(barWave_), BarGeo::Margin, BarGeo::MaxW);
    kept_ = false;
    UpdateKeep();
    bar_->Poke();   // visible for a moment after opening, so the controls are discoverable
}

void MediaPreviewer::UpdateKeep() {
    if (!bar_) return;
    const auto& ps = Engine::Get().Play();
    bool keep = ps.pause || AudioOnly() || albumArt_ || bar_w_.seek.dragging || bar_w_.volume.dragging || ui::Flyout::IsOpen();
    if (keep == kept_) return;
    kept_ = keep;
    bar_->Keep(keep);
    if (!keep) bar_->Poke();   // resumed: hide 2.5 s from now, not immediately
}

bool MediaPreviewer::IsHostFullscreen() const {
    HWND w = host.Window();
    RECT r; GetWindowRect(w, &r);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
    return EqualRect(&r, &mi.rcMonitor) != FALSE;
}

// How long the file is. The player's own number, unless decoding the sound showed that there is more: files that were
// streamed to disk don't say how long they are, and the player then only counts what it has read so far.
double MediaPreviewer::Length() const {
    double d = Engine::Get().Play().duration > 0 ? Engine::Get().Play().duration : dur_;
    if (audio_ && audio_->waveDone && !audio_->failed && audio_->seconds > d + 0.5) d = audio_->seconds;
    return d;
}

double MediaPreviewer::DisplayTime() const {
    const auto& ps = Engine::Get().Play();
    double dur = Length();
    if (bar_w_.seek.dragging && dur > 0) return bar_w_.seek.value * dur;
    if (ps.eof && dur > 0 && ps.timePos >= 0 && !(holdTime_ >= 0 && NowMs() < holdUntil_)) return dur;   // at the end: 0:06 / 0:06
    if (holdTime_ >= 0 && NowMs() < holdUntil_ && std::fabs(ps.timePos - holdTime_) > 0.35) return holdTime_;
    return std::max(0.0, ps.timePos);
}

// ------------------------------------------------------------------ timecode
double MediaPreviewer::ExactFps() const {
    if (probe_ && probe_->ok && probe_->fps > 0) return probe_->fps;
    return fps_;
}

bool MediaPreviewer::HasTimecode() const { return probe_ && probe_->tc.valid; }

// Source timecode of the frame at t: start TC + frames elapsed at the real rate (drop-frame aware). Files
// without a source TC count from 00:00:00:00 at their own rate.
std::wstring MediaPreviewer::TimecodeAt(double t) const {
    double fps = ExactFps();
    if (fps <= 0) return L"--:--:--:--";
    long long frame = (long long)std::floor(std::max(0.0, t) * fps + 1e-3);
    if (HasTimecode()) return FramesToTimecode(probe_->tc.start + frame, probe_->tc.base, probe_->tc.drop);
    int base = (int)std::lround(fps);
    bool drop = std::fabs(fps - 30000.0 / 1001) < 0.01 || std::fabs(fps - 60000.0 / 1001) < 0.01;
    return FramesToTimecode(frame, base, drop);
}

// ------------------------------------------------------------------ bar layout + paint
void MediaPreviewer::LayoutBar(ui::Painter& p, D2D1_SIZE_F size) {
    using namespace ui;
    auto& b = bar_w_;
    b.pill = D2D1::RectF(BarGeo::Side, BarGeo::Band, size.width - BarGeo::Side, BarGeo::Band + BarGeo::PillHFor(barWave_));
    D2D1_RECT_F in = D2D1::RectF(b.pill.left + Tok::PillPad, b.pill.top + Tok::PillPad, b.pill.right - Tok::PillPad,
                                 b.pill.bottom - Tok::PillPad);
    bool hours = Length() >= 3600;

    // Seek row: current time / timecode (a button: click toggles) | seek slider | total.
    bool tc = tcMode_ && ExactFps() > 0;
    float tw = (tc ? p.MeasureText(L"88:88:88:88", Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, true)
                   : p.MeasureText(hours ? L"8:88:88" : L"88:88", Tok::TextSm)) + Tok::S3;
    float sy = in.top, sh = barWave_ ? BarGeo::WaveH : BarGeo::SeekH;   // the waveform row is taller
    b.time.rect = D2D1::RectF(in.left, sy, in.left + tw, sy + sh);
    b.time.enabled = HasPicture() && ExactFps() > 0;
    b.totalRect = D2D1::RectF(in.right - tw, sy, in.right, sy + sh);
    b.seek.rect = D2D1::RectF(b.time.rect.right + Tok::S1, sy, b.totalRect.left - Tok::S1, sy + sh);

    // Button row: volume (+ slider) | -10, play, +10 | speed, loop · more, full screen.
    // Narrow windows drop the volume slider, then speed, loop and the skip buttons (they move into More).
    D2D1_RECT_F rowRc = D2D1::RectF(in.left, sy + sh + BarGeo::RowGap, in.right, in.bottom);
    bool audio = AudioOnly() || albumArt_;   // music (with or without cover): no full screen
    const float volW = 88, speedW = 46;
    auto build = [&](Row& r, int stage, int* ids) {
        b.showVolSlider = stage < 1;
        b.showSpeed = stage < 2;
        b.showLoop = stage < 3;
        b.showSkip = stage < 4;
        ids[0] = r.Left(Tok::Btn);
        ids[1] = b.showVolSlider ? r.Left(volW, 24) : -1;
        ids[2] = b.showSkip ? r.Center(Tok::Btn) : -1;
        ids[3] = r.Center(Tok::Primary, Tok::Primary, true);
        ids[4] = b.showSkip ? r.Center(Tok::Btn) : -1;
        ids[5] = b.showSpeed ? r.Right(speedW) : -1;
        ids[6] = b.showLoop ? r.Right(Tok::Btn) : -1;
        if (b.showSpeed || b.showLoop) r.SepRight();
        ids[7] = r.Right(Tok::Btn);
        ids[8] = audio ? -1 : r.Right(Tok::Btn);
    };
    int ids[9];
    int stage = 0;
    for (; stage < 4; ++stage) {
        Row t(rowRc);
        build(t, stage, ids);
        // The play button stays centred only if both sides fit in their half.
        float half = (rowRc.right - rowRc.left) / 2;
        float c = Tok::Primary / 2 + Tok::PrimaryClear + (b.showSkip ? Tok::BtnGap + Tok::Btn : 0);
        float l = Tok::Btn + (b.showVolSlider ? Tok::BtnGap + volW : 0);
        float rr = (b.showSpeed ? speedW + Tok::BtnGap : 0) + (b.showLoop ? Tok::Btn + Tok::BtnGap : 0) +
                   (b.showSpeed || b.showLoop ? Tok::GroupGap : 0) + Tok::Btn + (audio ? 0 : Tok::BtnGap + Tok::Btn);
        if (c + std::max(l, rr) + Tok::GroupGap <= half) break;
    }
    Row r(rowRc);
    build(r, stage, ids);
    r.Layout();
    b.vol.rect = r.Rect(ids[0]);
    b.volume.rect = ids[1] >= 0 ? r.Rect(ids[1]) : D2D1_RECT_F{};
    b.back.enabled = b.fwd.enabled = b.showSkip;
    b.back.rect = ids[2] >= 0 ? r.Rect(ids[2]) : D2D1_RECT_F{};
    b.play.rect = r.Rect(ids[3]);
    b.fwd.rect = ids[4] >= 0 ? r.Rect(ids[4]) : D2D1_RECT_F{};
    b.speed.enabled = b.showSpeed;
    b.speed.rect = ids[5] >= 0 ? r.Rect(ids[5]) : D2D1_RECT_F{};
    b.loop.enabled = b.showLoop;
    b.loop.rect = ids[6] >= 0 ? r.Rect(ids[6]) : D2D1_RECT_F{};
    b.more.rect = r.Rect(ids[7]);
    b.full.enabled = !audio;
    b.full.rect = ids[8] >= 0 ? r.Rect(ids[8]) : D2D1_RECT_F{};
    b.seps = r.Separators();

    // For scripted tests: where the controls are, in content-area DIPs (logged when it changes).
    if (bar_ && LogEnabled()) {
        RECT wr, cr;
        GetWindowRect(bar_->Hwnd(), &wr);
        GetWindowRect(host.ContentWindow(), &cr);
        float s = host.Scale();
        float ox = (wr.left - cr.left) / s, oy = (wr.top - cr.top) / s;
        int key = int(ox) * 7919 + int(oy) * 31 + int(size.width) + stage * 104729 + (tc ? 7 : 0) + (barWave_ ? 13 : 0);
        if (key != loggedLayout_) {
            loggedLayout_ = key;
            auto cx = [&](const D2D1_RECT_F& rc) { return rc.right > rc.left ? ox + (rc.left + rc.right) / 2 : -1.f; };
            Log(L"media: bar layout (content DIPs): time %.0f | %s x %.0f..%.0f y %.0f | play %.0f,%.0f | back %.0f fwd %.0f | vol btn %.0f | "
                L"vol slider %.0f..%.0f | speed %.0f | loop %.0f | more %.0f | full %.0f | row2 y %.0f | stage %d",
                cx(b.time.rect), barWave_ ? L"waveform" : L"seek", ox + b.seek.rect.left + 10, ox + b.seek.rect.right - 10, oy + (b.seek.rect.top + b.seek.rect.bottom) / 2,
                cx(b.play.rect), oy + (b.play.rect.top + b.play.rect.bottom) / 2, cx(b.back.rect), cx(b.fwd.rect), cx(b.vol.rect),
                b.volume.rect.right > 0 ? ox + b.volume.rect.left + 6 : -1.f, b.volume.rect.right > 0 ? ox + b.volume.rect.right - 6 : -1.f,
                cx(b.speed.rect), cx(b.loop.rect), cx(b.more.rect), cx(b.full.rect), oy + (b.play.rect.top + b.play.rect.bottom) / 2, stage);
        }
    }
}

bool MediaPreviewer::RenderBar(ID2D1RenderTarget* rt, D2D1_SIZE_F size) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    LayoutBar(p, size);
    auto& b = bar_w_;
    const auto& ps = Engine::Get().Play();
    double dur = Length();
    bool hours = dur >= 3600;
    bool tc = tcMode_ && ExactFps() > 0;

    p.Panel(b.pill, ui::Tok::Radius, 0.94f);

    // ---- seek row
    double cur = DisplayTime();
    if (!b.seek.dragging) b.seek.value = dur > 0 ? float(std::clamp(cur / dur, 0.0, 1.0)) : 0.f;
    b.seek.buffered = dur > 0 && ps.cacheTime > 0 ? float(std::clamp(ps.cacheTime / dur, 0.0, 1.0)) : -1.f;
    if (b.time.enabled) {
        float h = b.time.hoverAnim.Value();
        if (h > 0.01f || b.time.pressed) p.FillRound(b.time.rect, ui::Tok::RadiusSm, HoverFill(th, b.time.pressed ? 0.7f : h));
    }
    D2D1_RECT_F tr = b.time.rect;
    tr.right -= ui::Tok::S1;
    if (tc) {
        p.Text(TimecodeAt(cur), tr, ui::Tok::TextSm, HasTimecode() ? th.text : th.textDim, 2);
        // TC of the LAST frame (duration covers it, so one frame less).
        p.Text(dur > 0 ? TimecodeAt(std::max(0.0, dur - 1.0 / ExactFps())) : L"--:--:--:--", b.totalRect, ui::Tok::TextSm, th.textDim, 0);
    } else {
        p.Text(FmtTime(cur, hours), tr, ui::Tok::TextSm, th.text, 2);
        p.Text(dur > 0 ? FmtTime(dur, hours) : L"--:--", b.totalRect, ui::Tok::TextSm, th.textDim, 0);
    }
    if (barWave_) DrawWave(p, b.seek, b.seek.value);
    else p.Slider(b.seek, 4.f);

    // ---- button row
    PlayButton(p, b.play, !Playing() || ps.eof);
    if (b.showSkip) {
        SkipButton(p, rt, host.D2DFactory(), b.back, false);
        SkipButton(p, rt, host.D2DFactory(), b.fwd, true);
    }
    wchar_t vg = ps.mute || ps.volume <= 0 ? ui::Icon::Mute
               : ps.volume < 34 ? ui::Icon::Volume1 : ps.volume < 67 ? ui::Icon::Volume2 : kGlyphVol3;
    p.IconButton(b.vol, vg, ui::Tok::Icon);
    if (b.showVolSlider) {
        if (!b.volume.dragging) b.volume.value = float(std::clamp(ps.volume / 100.0, 0.0, 1.0));
        p.Slider(b.volume, 4.f);
    }
    if (b.showSpeed) FlatTextButton(p, b.speed, shuttle_.Reverse() ? L"\u2212" + SpeedText(-shuttle_.rate) : SpeedText(ps.speed),
                                  shuttle_.Reverse() || std::fabs(ps.speed - 1) > 0.001);
    if (b.showLoop) { b.loop.toggled = ps.loop; p.IconButton(b.loop, kGlyphRepeatAll, ui::Tok::Icon); }
    for (auto& s : b.seps) p.FillRound(s, 0, th.divider);
    p.IconButton(b.more, ui::Icon::More, ui::Tok::Icon);
    if (b.full.enabled) p.IconButton(b.full, IsHostFullscreen() ? ui::Icon::BackToWindow : ui::Icon::FullScreen, 15.f);

    // ---- tooltips (in the transparent band above the pill)
    bool animating = false;
    if ((b.seek.hover || b.seek.dragging) && b.seek.hoverX >= 0 && dur > 0) {
        float x = std::clamp(b.seek.hoverX, b.seek.rect.left + 6, b.seek.rect.right - 6);
        double t = b.seek.ValueAt(x) * dur;
        p.Tooltip(tc ? TimecodeAt(t) : FmtTime(t, hours), D2D1::Point2F(x, b.pill.top + 4));
    } else if (b.tipBtn && b.tipBtn->hover && !b.tipBtn->pressed) {
        if (NowMs() - b.tipSince >= BarGeo::TipDelayMs) {
            std::wstring tip;
            if (b.tipBtn == &b.play) tip = Tip(Playing() ? L"Pause" : L"Play", L"media.play_pause");
            else if (b.tipBtn == &b.back) tip = Tip(L"Back 10 seconds", L"media.seek_back");
            else if (b.tipBtn == &b.fwd) tip = Tip(L"Forward 10 seconds", L"media.seek_fwd");
            else if (b.tipBtn == &b.vol) tip = ps.mute ? Tip(L"Unmute", L"media.mute") : Tip(L"Mute", L"media.mute") + Format(L" · %d%%", (int)std::lround(ps.volume));
            else if (b.tipBtn == &b.speed) tip = L"Playback speed";
            else if (b.tipBtn == &b.loop) tip = Tip(ps.loop ? L"Loop: on" : L"Loop: off", L"media.loop");
            else if (b.tipBtn == &b.more) tip = L"Audio, subtitles and more";
            else if (b.tipBtn == &b.full) tip = Tip(IsHostFullscreen() ? L"Exit full screen" : L"Full screen", L"fullscreen");
            else if (b.tipBtn == &b.time) tip = tc ? L"Show time" : HasTimecode() ? L"Show source timecode" : L"Show timecode";
            D2D1_RECT_F r = b.tipBtn->rect;
            if (!tip.empty()) p.Tooltip(tip, D2D1::Point2F((r.left + r.right) / 2, b.pill.top + 4));
        } else animating = true;
    } else if (b.volume.dragging || (b.volume.hover && b.volume.hoverX >= 0)) {
        D2D1_RECT_F r = b.volume.rect;
        float v = b.volume.dragging ? b.volume.value : float(ps.volume / 100.0);
        float x = r.left + 6 + (r.right - r.left - 12) * v;
        p.Tooltip(Format(L"%d", (int)std::lround(v * 100)), D2D1::Point2F(x, b.pill.top + 4));
    }

    if (accessibleBar_[0]) {
        const D2D1_RECT_F bounds[] = {b.play.rect, b.vol.rect, b.seek.rect, b.volume.rect};
        const int values[] = {Playing() && !ps.eof, ps.mute, int(std::lround(b.seek.value * 100)), int(std::lround(ps.volume))};
        const float scale = host.Scale();
        HWND focus = GetFocus();
        for (int i = 0; i < 4; ++i) {
            HWND control = accessibleBar_[i];
            if (!control) continue;
            const auto& r = bounds[i];
            RECT px{LONG(r.left * scale), LONG(r.top * scale), LONG(r.right * scale), LONG(r.bottom * scale)};
            if (!EqualRect(&px, &accessibleRects_[i])) {
                accessibleRects_[i] = px;
                SetWindowPos(control, nullptr, px.left, px.top, px.right - px.left, px.bottom - px.top,
                    SWP_NOZORDER | SWP_NOACTIVATE | (IsRectEmpty(&px) ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
            }
            if (i == 2 && !!IsWindowEnabled(control) != (dur > 0)) EnableWindow(control, dur > 0);
            ui::SetAccessibleValue(control, std::clamp(values[i], 0, 100));
            if (control == focus) p.StrokeRound(r, ui::Tok::RadiusSm, th.text);
        }
    }

    // Remember what was drawn: OnPlayState only invalidates when one of these changes. In TC mode every
    // frame changes the readout.
    drawnSec_ = tc ? (int)std::floor(cur * ExactFps() + 1e-3) : (int)std::floor(cur);
    drawnPx_ = (int)std::lround(b.seek.value * (b.seek.rect.right - b.seek.rect.left));
    drawnCachePx_ = (int)std::lround(std::max(0.f, b.seek.buffered) * (b.seek.rect.right - b.seek.rect.left));

    for (ui::Button* btn : {&b.play, &b.back, &b.fwd, &b.vol, &b.speed, &b.loop, &b.more, &b.full, &b.time})
        animating |= btn->hoverAnim.Running();
    animating |= b.seek.hoverAnim.Running() || b.volume.hoverAnim.Running();
    return animating;
}

bool MediaPreviewer::BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    auto& b = bar_w_;
    auto& e = Engine::Get();
    const auto& ps = e.Play();
    double dur = Length();

    if (msg == WM_MOUSEWHEEL) {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        bool shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) || GetKeyState(VK_SHIFT) < 0;
        if (shift || ui::InRect(b.seek.rect, pt)) SeekRelative(delta > 0 ? 5 : -5);
        else ChangeVolume(5.0 * delta / WHEEL_DELTA);
        return true;
    }
    if (msg == WM_RBUTTONUP || msg == WM_RBUTTONDOWN) return false;   // host context menu

    bool wasDragging = b.seek.dragging || b.volume.dragging;
    if (b.seek.Track(msg, pt) && dur > 0) SeekTo(b.seek.value * dur, msg == WM_LBUTTONUP);   // live keyframe seeks, exact on release
    if (b.showVolSlider && b.volume.Track(msg, pt)) {
        e.SetDouble("volume", std::round(b.volume.value * 100));
        if (ps.mute && b.volume.value > 0) e.SetFlag("mute", false);
    }
    if (wasDragging != (b.seek.dragging || b.volume.dragging)) UpdateKeep();

    struct Item { ui::Button* btn; int action; };
    Item items[] = {{&b.play, 1}, {&b.back, 2}, {&b.fwd, 3}, {&b.vol, 4}, {&b.speed, 5}, {&b.loop, 6}, {&b.more, 7}, {&b.full, 8},
                    {&b.time, 9}};
    ui::Button* hovered = nullptr;
    for (auto& it : items) {
        if (!it.btn->enabled || it.btn->rect.right <= it.btn->rect.left) continue;
        if (it.btn->Track(msg, pt)) {
            switch (it.action) {
            case 1: TogglePause(); break;
            case 2: SeekRelative(-10); break;
            case 3: SeekRelative(10); break;
            case 4: ToggleMute(); break;
            case 5: ShowSpeedFlyout(); break;
            case 6: ToggleLoop(); break;
            case 7: ShowMoreFlyout(); break;
            case 8: {
                // Posted: full screen re-lays out the host (and this overlay) synchronously.
                IHost* h = &host;
                host.Post([h] { h->HostAction(L"fullscreen"); });
                break;
            }
            case 9: OnMenu(kIdTimecode); break;
            }
            b.tipBtn = nullptr;   // no tooltip right after a click
        }
        if (it.btn->hover) hovered = it.btn;
    }
    if (msg == WM_MOUSEMOVE && hovered != b.tipBtn) {
        b.tipBtn = hovered;
        b.tipSince = NowMs();
    }
    if (msg == WM_MOUSELEAVE) b.tipBtn = nullptr;
    if (bar_) bar_->Invalidate();
    return ui::InRect(b.pill, pt) || b.seek.dragging || b.volume.dragging;
}

// mpv can discover an external cover after FILE_LOADED. Only use a track
// notification from this load: the engine keeps its previous list across opens.
void MediaPreviewer::RefreshVideoSelection() {
    if (kind_ != Kind::Av || !infoDone_) return;
    const Track* video = nullptr;
    bool audio = false;
    for (const auto& t : Engine::Get().Play().tracks) {
        if (!t.selected) continue;
        if (t.type == "video") video = &t;
        if (t.type == "audio") audio = true;
    }
    if (!video && !audio) return; // transient empty list during load or teardown
    const bool image = video && video->image;
    const bool art = video && (video->albumArt || (image && audio));
    if (hasVideo_ == bool(video) && image_ == image && albumArt_ == art) return;
    hasVideo_ = video != nullptr;
    image_ = image;
    albumArt_ = art;
    vcodec_ = video ? video->codec : "";
    if (!MovingVideo()) tcMode_ = false;
    specHidMpv_ = albumArt_ && SpecOn();
    Engine::Get().SetMpvWindowHidden(CardShown());
    UpdateStatus();
    if (bar_) { UpdateKeep(); bar_->Invalidate(); }
    host.InfoChanged();
}

void MediaPreviewer::OnPlayState(uint64_t which) {
    if (which == kObsTracks && !closed_ && (infoDone_ || infoPending_)) {
        tracksChanged_ = true;
        RefreshVideoSelection();
    }
    if (!IsReady() || closed_) return;
    switch (which) {
    case kObsPause:
        UpdateKeep();
        if (Engine::Get().Play().pause != lastPauseShown_) {
            lastPauseShown_ = Engine::Get().Play().pause;
            Log(L"media: %s", lastPauseShown_ ? L"paused" : L"playing");
            UpdateStatus();
        }
        break;
    case kObsEof:
        break;
    case kObsTimePos: case kObsCache: case kObsDuration: {
        const auto& ps = Engine::Get().Play();
        if (which == kObsDuration) LengthChanged();
        double dur = Length();
        if (!bar_ || !bar_->Visible()) return;   // the next show re-renders anyway
        auto& b = bar_w_;
        if (dur <= 0) return;
        float w = b.seek.rect.right - b.seek.rect.left;
        double cur = DisplayTime();
        bool tc = tcMode_ && ExactFps() > 0;
        int sec = tc ? (int)std::floor(cur * ExactFps() + 1e-3) : (int)std::floor(cur);
        int px = (int)std::lround(std::clamp(cur / dur, 0.0, 1.0) * w);
        int cpx = (int)std::lround(std::clamp(ps.cacheTime > 0 ? ps.cacheTime / dur : 0.0, 0.0, 1.0) * w);
        double now = NowMs();
        // ~4 repaints per second at most for sub-second slider movement; a new second (or frame, in TC mode) always repaints.
        if (sec != drawnSec_ || ((px != drawnPx_ || cpx != drawnCachePx_) && now - lastInvalidate_ >= 240)) {
            lastInvalidate_ = now;
            bar_->Invalidate();
        }
        return;
    }
    case kObsVolume:
        Log(L"media: volume %d", (int)std::lround(Engine::Get().Play().volume));
        if (bar_) bar_->Poke();   // show the volume change
        break;
    case kObsMute: case kObsLoop: case kObsSpeed:
        Log(L"media: mute %d, loop %d, speed %.2f", Engine::Get().Play().mute ? 1 : 0, Engine::Get().Play().loop ? 1 : 0,
            Engine::Get().Play().speed);
        break;
    default:
        break;
    }
    if (bar_) bar_->Invalidate();
}

// ------------------------------------------------------------------ actions
void MediaPreviewer::TogglePause() {
    auto& e = Engine::Get();
    const auto& ps = e.Play();
    if (shuttle_.rate) {
        ShuttleStop(true);
        return;
    }
    if (ps.pause && ps.eof) e.Cmd({"seek", "0", "absolute+exact"});   // replay from the start
    e.SetFlag("pause", !ps.pause);
    if (bar_) bar_->Poke();
}

void MediaPreviewer::SeekTo(double t, bool exact, bool shuttle) {
    auto& e = Engine::Get();
    if (!shuttle && shuttle_.Reverse()) ShuttleStop(true);   // the user goes somewhere else
    double dur = Length();
    if (dur > 0) t = std::clamp(t, 0.0, dur);
    else t = std::max(0.0, t);
    holdTime_ = t;
    holdUntil_ = NowMs() + 1500;
    double now = NowMs();
    if (!exact && now - lastSeekSent_ < 50) {
        // mpv coalesces queued seeks itself; this just keeps the request rate sane while scrubbing.
        pendingSeek_ = t;
        if (bar_) bar_->Invalidate();
        return;
    }
    pendingSeek_ = -1;
    lastSeekSent_ = now;
    char ts[32];
    snprintf(ts, sizeof ts, "%.3f", t);
    e.Cmd({"seek", ts, exact ? "absolute+exact" : "absolute+keyframes"});
    if (exact && !shuttle) Log(L"media: seek to %.2f s", t);
    if (bar_) bar_->Invalidate();
}

void MediaPreviewer::SeekRelative(double secs) {
    // From the displayed time, so repeated clicks accumulate even before mpv catches up.
    SeekTo(DisplayTime() + secs, true);
    if (bar_) bar_->Poke();
}

void MediaPreviewer::ChangeVolume(double delta) {
    auto& e = Engine::Get();
    char d[16];
    snprintf(d, sizeof d, "%.0f", delta);
    e.Cmd({"add", "volume", d});   // mpv clamps to 0..volume-max (100)
    if (delta > 0 && e.Play().mute) e.SetFlag("mute", false);
    if (bar_) bar_->Poke();
}

void MediaPreviewer::SetSpeed(double s) {
    if (shuttle_.Reverse()) ShuttleStop(true);
    shuttle_.Stop();
    Engine::Get().SetDouble("speed", s);
}

void MediaPreviewer::ShuttleKey(int dir) {
    auto& e = Engine::Get();
    if (MovingVideo() && keys::Held(L"media.stop")) {   // K + L / J: frame by frame, held = slow motion
        ShuttleStop(true);
        e.Cmd({dir > 0 ? "frame-step" : "frame-back-step"});
        return;
    }
    if (keys::IsRepeat()) return;   // one press = one step of speed
    const auto& ps = e.Play();
    if (shuttle_.rate > 0 && (ps.pause || ps.eof)) ShuttleStop(false);   // it reached the end
    if (!shuttle_.rate) baseSpeed_ = ps.speed > 4 ? 1 : ps.speed;
    bool wasReverse = shuttle_.Reverse();
    double at = DisplayTime();
    int rate = shuttle_.Press(dir, !ps.pause && !ps.eof);
    if (rate > 0) {
        if (wasReverse) { revBusy_ = false; host.StartTimer(250); }
        if (ps.eof || (ps.duration > 0 && at >= ps.duration - 0.05)) e.Cmd({"seek", "0", "absolute+exact"});
        e.SetDouble("speed", rate == 1 ? 1.0 : double(rate));
        e.SetFlag("pause", false);
    } else {
        if (!wasReverse) {
            e.SetFlag("pause", true);
            e.SetDouble("speed", baseSpeed_);
            revBusy_ = false;
            host.StartTimer(15);
        }
        shuttle_.Start(at, NowMs());
    }
    Log(L"media: shuttle %dx at %.2f s", rate, at);
    if (bar_) { bar_->Poke(); bar_->Invalidate(); }
    UpdateKeep();
}

void MediaPreviewer::ShuttleStop(bool pause) {
    auto& e = Engine::Get();
    if (shuttle_.Reverse()) {
        revBusy_ = false;
        host.StartTimer(250);
    }
    if (shuttle_.rate) e.SetDouble("speed", baseSpeed_);
    shuttle_.Stop();
    if (pause) e.SetFlag("pause", true);
    if (bar_) { bar_->Poke(); bar_->Invalidate(); }
    UpdateKeep();
}

// Every ~15 ms while going backwards: shows the frame that belongs to this moment, as soon as the last one is there.
void MediaPreviewer::ReverseTick() {
    double now = NowMs();
    if (revBusy_ && now - revSent_ < 1500) return;
    double t = shuttle_.At(now);
    bool start = t <= 0;
    revBusy_ = true;
    revSent_ = now;
    SeekTo(std::max(0.0, t), true, true);
    if (start) ShuttleStop(true);
}

void MediaPreviewer::ToggleLoop() {
    auto& e = Engine::Get();
    loopAuto_ = false;
    e.SetString("loop-file", e.Play().loop ? "no" : "inf");
    if (bar_) bar_->Poke();
}

void MediaPreviewer::ToggleMute() {
    Engine::Get().Cmd({"cycle", "mute"});
    if (bar_) bar_->Poke();
}

// ------------------------------------------------------------------ menus (right-click: native)
void MediaPreviewer::BuildTrackMenus(Menu& m) {
    const auto& ps = Engine::Get().Play();
    int audioCount = 0, subCount = 0;
    for (auto& t : ps.tracks) { audioCount += t.type == "audio"; subCount += t.type == "sub"; }
    if (audioCount > 0) {
        Menu& a = m.Sub(L"Audio track", audioCount > 1);
        for (auto& t : ps.tracks)
            if (t.type == "audio" && t.id > 0 && t.id < 100) a.Radio(kIdAudio0 + (UINT)t.id, TrackLabel(t), t.selected);
    }
    Menu& s = m.Sub(L"Subtitles", subCount > 0);
    bool anySub = false;
    for (auto& t : ps.tracks) anySub |= t.type == "sub" && t.selected;
    s.Radio(kIdSubOff, L"Off", !anySub);
    for (auto& t : ps.tracks)
        if (t.type == "sub" && t.id > 0 && t.id < 100) s.Radio(kIdSub0 + (UINT)t.id, TrackLabel(t), t.selected);
}

void MediaPreviewer::BuildMenu(Menu& m) {
    if (!attached_) return;
    if (IsStill()) {
        m.Add(kIdZoomIn, L"Zoom in", keys::First(L"zoom_in").c_str());
        m.Add(kIdZoomOut, L"Zoom out", keys::First(L"zoom_out").c_str());
        m.Add(kIdFit, L"Zoom to fit", keys::First(L"zoom_fit").c_str());
        m.Add(kId100, L"Actual size (100%)", keys::First(L"zoom_100").c_str());
        m.Separator();
        m.Add(kIdCopyFrame, L"Copy image", m.Shortcut(L"media.copy_frame"));
        return;
    }
    const auto& ps = Engine::Get().Play();
    m.Add(kIdPlay, Playing() ? L"Pause" : L"Play", m.Shortcut(L"media.play_pause"));
    m.Add(kIdLoop, L"Loop", keys::First(L"media.loop").c_str(), true, ps.loop);
    Menu& sp = m.Sub(L"Speed");
    for (size_t i = 0; i < std::size(kSpeeds); ++i)
        sp.Radio(kIdSpeed0 + (UINT)i, kSpeeds[i] == 1.0 ? L"Normal" : SpeedText(kSpeeds[i]), std::fabs(ps.speed - kSpeeds[i]) < 0.001);
    BuildTrackMenus(m);
    if (!acodec_.empty()) m.Add(kIdWaveform, L"Waveform", keys::First(L"media.waveform").c_str(), true, WaveOn());
    if (!acodec_.empty() && WaveKindAudio()) m.Add(kIdSpectrogram, L"Spectrogram", keys::First(L"media.spectrogram").c_str(), true, SpecOn());
    m.Separator();
    if (HasPicture()) {
        m.Add(kIdCopyFrame, L"Copy frame", m.Shortcut(L"media.copy_frame"));
        m.Add(kIdSaveFrame, L"Save frame as PNG");
        if (ExactFps() > 0) m.Add(kIdTimecode, L"Show timecode", nullptr, true, tcMode_);
        m.Separator();
    }
    m.Add(kIdMute, L"Mute", keys::First(L"media.mute").c_str(), true, ps.mute);
}

void MediaPreviewer::OnMenu(UINT id) {
    auto& e = Engine::Get();
    switch (id) {
    case kIdPlay: TogglePause(); return;
    case kIdLoop: ToggleLoop(); return;
    case kIdMute: ToggleMute(); return;
    case kIdCopyFrame: if (HasPicture()) CopyFrame(); return;
    case kIdSaveFrame: if (MovingVideo()) SaveFrame(); return;
    case kIdZoomIn: Zoom(0.5, POINT{-1, -1}, false); return;
    case kIdZoomOut: Zoom(-0.5, POINT{-1, -1}, false); return;
    case kIdFit: ResetZoom(); return;
    case kId100: ZoomTo100(); return;
    case kIdWaveform: ToggleWaveform(); return;
    case kIdSpectrogram: ToggleSpectrogram(); return;
    case kIdTimecode:
        if (!MovingVideo()) return;
        tcMode_ = !tcMode_;
        g_tcPref = tcMode_ ? 1 : 0;
        Log(L"media: time readout: %s", tcMode_ ? L"timecode" : L"time");
        if (bar_) { bar_->Invalidate(); bar_->Poke(); }
        return;
    }
    if (id >= kIdSpeed0 && id < kIdSpeed0 + std::size(kSpeeds)) { SetSpeed(kSpeeds[id - kIdSpeed0]); return; }
    if (id > kIdAudio0 && id < kIdAudio0 + 100) {
        std::string v = std::to_string(id - kIdAudio0);
        e.SetString("aid", v.c_str());
        return;
    }
    if (id == kIdSubOff) { e.SetString("sid", "no"); return; }
    if (id > kIdSub0 && id < kIdSub0 + 100) {
        std::string v = std::to_string(id - kIdSub0);
        e.SetString("sid", v.c_str());
        return;
    }
}

// ------------------------------------------------------------------ bar flyouts (no native menus in bars)
void MediaPreviewer::FlyoutClosed() {
    if (closed_) return;
    kept_ = !kept_;   // force UpdateKeep to re-apply the real state
    UpdateKeep();
    if (bar_) bar_->Invalidate();
}

void MediaPreviewer::ShowSpeedFlyout() {
    if (!bar_) return;
    const auto& ps = Engine::Get().Play();
    std::vector<ui::FlyoutItem> items;
    for (size_t i = 0; i < std::size(kSpeeds); ++i)
        items.push_back(Item(int(kIdSpeed0 + i), kSpeeds[i] == 1.0 ? L"Normal" : SpeedText(kSpeeds[i]), std::fabs(ps.speed - kSpeeds[i]) < 0.001));
    RECT anchor = OverlayRectToScreen(bar_->Hwnd(), bar_w_.speed.rect, host.Scale());
    bar_->Keep(true);
    Log(L"media: speed flyout (%d items)", (int)items.size());
    std::weak_ptr<Previewer> weak = weak_from_this();
    ui::Flyout::Show(host, host.Window(), anchor, std::move(items),
                     [weak](int id) { if (auto sp = weak.lock(); sp && !sp->Cancelled()) static_cast<MediaPreviewer*>(sp.get())->OnMenu((UINT)id); },
                     [weak] { if (auto sp = weak.lock(); sp && !sp->Cancelled()) static_cast<MediaPreviewer*>(sp.get())->FlyoutClosed(); });
}

void MediaPreviewer::ShowMoreFlyout() {
    if (!bar_) return;
    const auto& ps = Engine::Get().Play();
    std::vector<ui::FlyoutItem> items;
    int audioCount = 0, subCount = 0;
    for (auto& t : ps.tracks) { audioCount += t.type == "audio"; subCount += t.type == "sub"; }
    // A flyout has no submenus: sections with small headers instead.
    if (audioCount > 1) {
        items.push_back(Header(L"Audio track"));
        for (auto& t : ps.tracks)
            if (t.type == "audio" && t.id > 0 && t.id < 100) items.push_back(Item(int(kIdAudio0 + t.id), TrackLabel(t), t.selected));
    }
    if (subCount > 0) {
        if (!items.empty()) items.push_back(Sep());
        items.push_back(Header(L"Subtitles"));
        bool anySub = false;
        for (auto& t : ps.tracks) anySub |= t.type == "sub" && t.selected;
        items.push_back(Item(kIdSubOff, L"Off", !anySub));
        for (auto& t : ps.tracks)
            if (t.type == "sub" && t.id > 0 && t.id < 100) items.push_back(Item(int(kIdSub0 + t.id), TrackLabel(t), t.selected));
    }
    if (!bar_w_.showSpeed) {
        if (!items.empty()) items.push_back(Sep());
        items.push_back(Header(L"Speed"));
        for (size_t i = 0; i < std::size(kSpeeds); ++i)
            items.push_back(Item(int(kIdSpeed0 + i), kSpeeds[i] == 1.0 ? L"Normal" : SpeedText(kSpeeds[i]), std::fabs(ps.speed - kSpeeds[i]) < 0.001));
    }
    std::vector<ui::FlyoutItem> tail;
    if (!bar_w_.showLoop) tail.push_back(Item(kIdLoop, L"Loop", ps.loop, kGlyphRepeatAll, keys::First(L"media.loop")));
    if (!bar_w_.showSkip) {
        tail.push_back(Item(kIdTimecode + 50, L"Back 10 seconds", false, ui::Icon::Left, keys::First(L"media.seek_back")));
        tail.push_back(Item(kIdTimecode + 51, L"Forward 10 seconds", false, ui::Icon::Right, keys::First(L"media.seek_fwd")));
    }
    if (HasPicture()) {
        tail.push_back(Item(kIdCopyFrame, L"Copy frame", false, ui::Icon::Copy, keys::First(L"media.copy_frame")));
        tail.push_back(Item(kIdSaveFrame, L"Save frame as PNG", false, kGlyphSave));
        if (ExactFps() > 0) tail.push_back(Item(kIdTimecode, L"Show timecode", tcMode_, ui::Icon::Video));
    }
    if (!acodec_.empty()) tail.push_back(Item(kIdWaveform, L"Waveform", WaveOn(), kGlyphWave, keys::First(L"media.waveform")));
    tail.push_back(Item(kIdMute, L"Mute", ps.mute, ui::Icon::Mute, keys::First(L"media.mute")));
    if (!items.empty()) items.push_back(Sep());
    items.insert(items.end(), tail.begin(), tail.end());
    RECT anchor = OverlayRectToScreen(bar_->Hwnd(), bar_w_.more.rect, host.Scale());
    bar_->Keep(true);
    {
        std::wstring names;
        for (auto& it : items) if (!it.separator) names += (names.empty() ? L"" : L" | ") + it.text + (it.checked ? L"*" : L"");
        Log(L"media: more flyout: %s", names.c_str());
    }
    std::weak_ptr<Previewer> weak = weak_from_this();
    ui::Flyout::Show(host, host.Window(), anchor, std::move(items),
                     [weak](int id) {
                         auto sp = weak.lock();
                         if (!sp || sp->Cancelled()) return;
                         auto* self = static_cast<MediaPreviewer*>(sp.get());
                         if (id == kIdTimecode + 50) self->SeekRelative(-10);
                         else if (id == kIdTimecode + 51) self->SeekRelative(10);
                         else self->OnMenu((UINT)id);
                     },
                     [weak] { if (auto sp = weak.lock(); sp && !sp->Cancelled()) static_cast<MediaPreviewer*>(sp.get())->FlyoutClosed(); });
}

// ------------------------------------------------------------------ N7 metadata / N9 audio analysis
void MediaPreviewer::StartAnalysis() {
    if (analysisStarted_ || closed_) return;
    analysisStarted_ = true;
    // The decoder already supplied the video header. Don't spawn an extra process for
    // every clip we arrow past. The existing housekeeping timer covers a settled preview.
    probePending_ = !PreviewIsolated();
    if (detailsRequested_ || kind_ != Kind::Av || IsStill() || !HasPicture() || albumArt_ || Length() <= 0)
        StartProbe();

    // The waveform's peaks (+ the loudness of music). A video waits a moment, so that going through a folder with the
    // arrow keys doesn't decode the sound of every file on the way.
    waveAt_ = WaveKindAudio() ? 0 : NowMs() + 400;
    SyncWaveform();
}

void MediaPreviewer::StartProbe() {
    if (!probePending_ || closed_ || failed_ || Cancelled()) return;
    probePending_ = false;
    Log(L"media: starting metadata probe");
    std::wstring path = file_.path;
    auto res = std::make_shared<std::shared_ptr<ProbeResult>>();
    Async([this, path, res] { *res = RunProbe(path, [this] { return Cancelled(); }); },
          [this, res] {
              if (closed_ || !*res) return;
              probe_ = *res;
              if (!probe_->ok) Log(L"media: no ffprobe details: %s", probe_->error.c_str());
              // The player can miss what the file has: no track is selected when the sound device isn't there, and some
              // containers get their length late.
              bool late = false;
              if (acodec_.empty() && !probe_->audioCodec.empty() && !IsStill()) { acodec_ = probe_->audioCodec; late = true; }
              if (Length() <= 0 && probe_->duration > 0 && !IsStill()) { dur_ = probe_->duration; late = true; }
              if (late) { UpdateStatus(); SyncWaveform(); }
              // Timecode readout: the user's last choice, else on when the file carries a source timecode.
              if (HasPicture()) tcMode_ = g_tcPref >= 0 ? g_tcPref == 1 : HasTimecode();
              if (LogEnabled()) {
                  std::vector<InfoSection> secs;
                  BuildInfo(secs);
                  for (auto& s : secs) {
                      std::wstring line;
                      for (auto& r : s.rows) line += (line.empty() ? L"" : L" | ") + r.key + L": " + r.value;
                      Log(L"media: info [%s] %s", s.title.c_str(), line.c_str());
                  }
              }
              host.InfoChanged();
              if (bar_) bar_->Invalidate();
          });
}

// The length grew or arrived after the file was open.
void MediaPreviewer::LengthChanged() {
    double d = Length();
    if (closed_ || !infoDone_ || IsStill() || d <= 0) return;
    if (loopAuto_ && d >= 30) { loopAuto_ = false; Engine::Get().SetString("loop-file", "no"); }   // not a short video after all
    if (std::fabs(d - dur_) < 0.5 && dur_ > 0) return;
    bool first = dur_ <= 0;
    dur_ = d;
    UpdateStatus();
    if (first) SyncWaveform();
}

bool MediaPreviewer::WavePref() const {
    bool audio = WaveKindAudio();
    return CfgBool(audio ? L"waveform.audio" : L"waveform.video", true);
}

// A big video on a network drive: drawing its sound would read all of it over the network while it plays. The plain
// slider then, until the waveform is asked for (its key or menu item).
bool MediaPreviewer::WaveCostly() const {
    if (WaveKindAudio() || waveForced_ || file_.size < (2ull << 30)) return false;
    wchar_t root[MAX_PATH] = L"";
    if (!GetVolumePathNameW(file_.path.c_str(), root, MAX_PATH)) return false;
    return GetDriveTypeW(root) == DRIVE_REMOTE;
}

bool MediaPreviewer::WaveOn() const {
    return kind_ == Kind::Av && infoDone_ && !IsStill() && !acodec_.empty() && !(audio_ && audio_->failed) && WavePref() && !WaveCostly();
}

std::function<void()> MediaPreviewer::AnalysisNotify() {
    auto pending = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<Previewer> weak = weak_from_this();
    IHost* h = &host;
    return [pending, weak, h] {
        if (pending->exchange(true)) return;
        h->Post([pending, weak] {
            pending->store(false);
            auto sp = weak.lock();
            if (sp && !sp->Cancelled()) static_cast<MediaPreviewer*>(sp.get())->OnAnalysisProgress();
        });
    };
}

// EBU R128 after the peaks: music has a line for it on its card, a video only in the info panel.
void MediaPreviewer::SyncLoudness() {
    if (!audio_ || loudStarted_ || audio_->loudDone || !audio_->statsDone || audio_->failed || !(WaveKindAudio() || infoWanted_)) return;
    loudStarted_ = true;
    StartLoudness(audio_, file_.path, AnalysisNotify());
}

void MediaPreviewer::SyncWaveform() {
    if (closed_ || kind_ != Kind::Av || !infoDone_) return;
    bool want = WaveOn();
    // The analysis decodes the whole audio track once (below normal priority): music always (the card's loudness, key
    // and tempo line), videos only while their waveform is shown or the info panel wants the music
    // analysis. Never before the first frame (analysisStarted_ is set then). An unknown length is fine.
    bool need = analysisStarted_ && !acodec_.empty() && (WaveKindAudio() || want || infoWanted_);
    if (need && !audio_ && !infoWanted_ && NowMs() < waveAt_) need = false;   // OnTimer calls again
    if (need && !audio_) {
        audio_ = std::make_shared<AudioAnalysis>();
        loudStarted_ = loudReported_ = musicReported_ = statsReported_ = waveReported_ = false;
        StartAudioAnalysis(audio_, file_.path, Length(), AnalysisNotify());
        Log(L"media: audio analysis started (%s)", WaveKindAudio() ? L"music" : want ? L"waveform of a video" : L"info panel, a video's sound");
    } else if (!need && audio_ && !WaveKindAudio() && !audio_->waveDone) {
        // Hidden again before the peaks were done: stop decoding (shown again = start over).
        audio_->Stop();
        audio_.reset();
        host.InfoChanged();
        Log(L"media: audio analysis stopped (waveform hidden)");
    }
    if (bar_ && want != barWave_) {
        barWave_ = want;
        bar_->Place(ui::Anchor::BottomCenter, 0, BarGeo::HeightFor(barWave_), BarGeo::Margin, BarGeo::MaxW);
        subsRaised_ = !subsRaised_;   // OnTimer re-applies the subtitle margin for the new bar height
        if (HWND v = Engine::Get().VideoWindow(); v && CardShown()) InvalidateRect(v, nullptr, FALSE);   // the card moves
    }
    if (bar_) bar_->Invalidate();
    SyncLoudness();
    SyncSpectrogram();
}

bool MediaPreviewer::SpecOn() const {
    return kind_ == Kind::Av && infoDone_ && WaveKindAudio() && !acodec_.empty() && !(audio_ && audio_->failed) &&
           CfgBool(L"spectrogram", false);
}

void MediaPreviewer::SyncSpectrogram() {
    if (closed_) return;
    bool hide = albumArt_ && SpecOn();
    if (hide != specHidMpv_) {
        specHidMpv_ = hide;
        Engine::Get().SetMpvWindowHidden(hide);   // the cover art is mpv's video; the spectrogram is ours
    }
    if (HWND v = Engine::Get().VideoWindow(); v && CardShown()) InvalidateRect(v, nullptr, FALSE);
}

void MediaPreviewer::ToggleSpectrogram() {
    if (!infoDone_ || kind_ != Kind::Av || !WaveKindAudio()) return;
    if (acodec_.empty()) { ShowToast(L"This file has no sound to draw", ui::Icon::Info); return; }
    bool on = !CfgBool(L"spectrogram", false);
    CfgSetInt(L"spectrogram", on ? 1 : 0);
    Log(L"media: spectrogram %s", on ? L"on" : L"off");
    if (on && audio_ && audio_->failed) ShowToast(L"The sound could not be analysed", ui::Icon::Info);
    SyncSpectrogram();
    if (bar_) bar_->Poke();
}

namespace {
// Perceptual dark-to-bright ramp (magma-like): quiet is near black, loud is pale yellow.
uint32_t SpecColour(uint8_t v) {
    static uint32_t lut[256];
    static bool init = false;
    if (!init) {
        const float stops[][4] = {{0.00f, 0.000f, 0.000f, 0.016f}, {0.20f, 0.110f, 0.063f, 0.267f}, {0.40f, 0.341f, 0.082f, 0.431f},
                                  {0.60f, 0.651f, 0.200f, 0.459f}, {0.80f, 0.945f, 0.376f, 0.365f}, {0.92f, 0.996f, 0.624f, 0.427f},
                                  {1.00f, 0.988f, 0.992f, 0.749f}};
        for (int i = 0; i < 256; ++i) {
            float t = i / 255.f;
            int k = 0;
            while (k < 5 && t > stops[k + 1][0]) ++k;
            float u = (t - stops[k][0]) / (stops[k + 1][0] - stops[k][0]);
            auto ch = [&](int c) { return uint32_t(std::lround((stops[k][c] + (stops[k + 1][c] - stops[k][c]) * u) * 255)); };
            lut[i] = 0xFF000000u | (ch(1) << 16) | (ch(2) << 8) | ch(3);
        }
        init = true;
    }
    return lut[v];
}
} // namespace

// The spectrogram fills area: frequency labels on the left (log scale), the played position as a line.
void MediaPreviewer::DrawSpectrogram(ui::Painter& p, D2D1_RECT_F area) {
    const Theme& th = host.GetTheme();
    constexpr int C = AudioAnalysis::kSpecCols, R = AudioAnalysis::kSpecRows;
    int filled = 0, rate = 0;
    double colSec = 0, dur = Length();
    bool done = audio_ && audio_->waveDone;
    if (specPx_.size() != size_t(C) * R) { specPx_.assign(size_t(C) * R, SpecColour(0)); specPxFilled_ = 0; specBmp_.Reset(); }
    if (audio_) {
        std::lock_guard<std::mutex> lk(audio_->mx);
        filled = std::min(audio_->specFilled, C);
        rate = audio_->rate;
        colSec = audio_->specColSec;
        if (specPxRev_ != audio_->specRev) { specPxRev_ = audio_->specRev; specPxFilled_ = 0; std::fill(specPx_.begin(), specPx_.end(), SpecColour(0)); }
        if (filled != specPxFilled_ && audio_->spec.size() == size_t(C) * R) {
            for (int c = std::min(specPxFilled_, filled); c < filled; ++c)
                for (int r = 0; r < R; ++r) specPx_[size_t(R - 1 - r) * C + size_t(c)] = SpecColour(audio_->spec[size_t(c) * R + size_t(r)]);
            if (filled < specPxFilled_) {   // a fresh analysis (shown again): start over
                std::fill(specPx_.begin(), specPx_.end(), SpecColour(0));
                filled = 0;
            }
            specPxFilled_ = filled;
            if (specBmp_) specBmp_->CopyFromMemory(nullptr, specPx_.data(), C * 4);
        }
    }
    ID2D1RenderTarget* rt = cardRt_.Get();
    if (!specBmp_)
        rt->CreateBitmap(D2D1::SizeU(C, R), specPx_.data(), C * 4,
                         D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &specBmp_);
    constexpr float axisW = 46;
    D2D1_RECT_F plot = D2D1::RectF(area.left + axisW, area.top, area.right, area.bottom);
    specRc_ = plot;
    p.FillRound(plot, 4.f, D2D1::ColorF(SpecColour(0) & 0xFFFFFF));
    // The columns are time slices from the start: show as many as the track is long, or all there are of a longer one.
    const double cols = dur > 0 && colSec > 0 ? std::max(1.0, dur / colSec) : C;
    const float plotW = plot.right - plot.left;
    if (specBmp_ && filled > 0) {
        const float used = float(std::min({cols, double(C), done ? double(filled) : double(C)}));
        rt->DrawBitmap(specBmp_.Get(), D2D1::RectF(plot.left, plot.top, plot.left + plotW * float(used / cols), plot.bottom), 1.f,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, D2D1::RectF(0, 0, used, float(R)));
    }
    // Frequency labels where they land on the log scale.
    if (rate > 0) {
        double lo = AudioAnalysis::kSpecLoHz, hi = rate / 2.0;
        for (double f : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 20000.0}) {
            if (f <= lo || f >= hi * 0.97) continue;
            float y = plot.bottom - float(std::log(f / lo) / std::log(hi / lo)) * (plot.bottom - plot.top);
            if (y < plot.top + 18) continue;   // the "Hz" unit sits there
            std::wstring t = f >= 1000 ? Format(L"%gk", f / 1000) : Format(L"%g", f);
            p.Text(t, D2D1::RectF(area.left, y - 8, plot.left - 6, y + 8), 11.f, th.textDim, 2);
            p.FillRound(D2D1::RectF(plot.left - 4, y - 0.5f, plot.left, y + 0.5f), 0, th.textDim);
        }
        p.Text(L"Hz", D2D1::RectF(area.left, plot.top - 2, plot.left - 6, plot.top + 14), 11.f, th.textDim, 2);
    }
    // Not analysed yet: dim the rest.
    if (!done && filled < cols) {
        float x = plot.left + plotW * float(filled / cols);
        p.FillRound(D2D1::RectF(x, plot.top, plot.right, plot.bottom), 0, ui::WithAlpha(th.bg, 0.55f));
    }
    double frac = std::clamp(double(bar_w_.seek.value), 0.0, 1.0);
    float xh = plot.left + float(frac) * (plot.right - plot.left);
    p.FillRound(D2D1::RectF(xh - 1.f, plot.top, xh + 1.f, plot.bottom), 1.f, D2D1::ColorF(1, 1, 1, 0.9f));
}

void MediaPreviewer::ToggleWaveform() {
    if (IsStill() || !infoDone_ || kind_ != Kind::Av) return;
    if (WavePref() && WaveCostly()) {   // only this file, the preference is on already
        waveForced_ = true;
        SyncWaveform();
        if (bar_) bar_->Poke();
        return;
    }
    bool on = !WavePref();
    waveForced_ = on;
    waveAt_ = 0;
    CfgSetInt(WaveKindAudio() ? L"waveform.audio" : L"waveform.video", on ? 1 : 0);
    Log(L"media: waveform %s (%s)", on ? L"on" : L"off", WaveKindAudio() ? L"music" : L"video");
    if (on && acodec_.empty()) ShowToast(L"This file has no sound to draw", ui::Icon::Info);
    else if (on && audio_ && audio_->failed) ShowToast(L"The sound could not be analysed", ui::Icon::Info);
    SyncWaveform();
    if (bar_) bar_->Poke();
}

// The waveform seek bar: mirrored bars from the peaks, the played part in the accent, the playhead and the hover
// position on top. Same x <-> time mapping as ui::Slider (inset by its thumb radius), so Slider::Track does the seeking.
void MediaPreviewer::DrawWave(ui::Painter& p, const ui::Slider& s, double frac) {
    const Theme& th = p.theme;
    const float inset = 10.f;   // = the slider's thumb radius (ui.cpp kThumbR)
    float l = s.rect.left + inset, r = s.rect.right - inset;
    if (r <= l + 4) return;
    float cy = (s.rect.top + s.rect.bottom) / 2, half = (s.rect.bottom - s.rect.top) / 2 - 2;
    int filled = 0;
    double bucketSec = 0;
    const double dur = Length();
    const bool done = audio_ && audio_->waveDone;
    if (audio_) {
        std::lock_guard<std::mutex> lk(audio_->mx);
        wavePeaks_.assign(audio_->peaks.begin(), audio_->peaks.end());   // capacity is kept: no allocation per frame
        filled = audio_->filled;
        bucketSec = audio_->bucketSec;
    } else {
        wavePeaks_.clear();
    }
    const float step = 3.f, barW = 2.f;
    int cols = std::max(1, int((r - l + 1) / step));
    int nb = bucketSec > 0 ? (int)wavePeaks_.size() : 0;
    // Buckets shown over the whole width: as many as the track is long.
    const double span = dur > 0 && bucketSec > 0 ? dur / bucketSec : std::max(1, filled);
    float hv = s.hoverAnim.Value();
    D2D1_COLOR_F played = th.accent;
    D2D1_COLOR_F rest = ui::WithAlpha(th.text, (th.dark ? 0.32f : 0.28f) + 0.1f * hv);
    D2D1_COLOR_F pending = ui::WithAlpha(th.text, 0.12f);
    float xHead = l + (r - l) * float(std::clamp(frac, 0.0, 1.0));
    for (int c = 0; c < cols; ++c) {
        float x = l + c * step;
        float v = 0;
        bool ready = false;
        if (nb > 0) {
            int b0 = int(c * span / cols), b1 = std::max(b0 + 1, int((c + 1) * span / cols));
            ready = done || b1 <= filled;
            for (int b = b0; b < b1 && b < nb; ++b) v = std::max(v, wavePeaks_[b]);
        }
        // Square-root scale: quiet passages stay visible next to peaks.
        float hh = ready ? std::max(1.f, std::sqrt(v) * half) : 1.f;
        D2D1_COLOR_F col = !ready ? pending : (x + barW / 2 <= xHead ? played : rest);
        p.FillRound(D2D1::RectF(x, cy - hh, x + barW, cy + hh), 1.f, col);
    }
    if (s.hover && !s.dragging && s.hoverX >= 0) {
        float hx = std::clamp(s.hoverX, l, r);
        p.FillRound(D2D1::RectF(hx - 0.5f, s.rect.top + 1, hx + 0.5f, s.rect.bottom - 1), 0.5f, ui::WithAlpha(th.text, 0.45f));
    }
    p.FillRound(D2D1::RectF(xHead - 1.f, s.rect.top, xHead + 1.f, s.rect.bottom), 1.f, th.text);
}

bool MediaPreviewer::ScriptCondition(const std::wstring& name) const {
    if (name == L"waveform") return waveReported_;
    if (name == L"waveform-failed") return audio_ && audio_->failed;
    if (name != L"waveform-drawn" || !waveReported_ || !barWave_ || !audio_) return false;
    std::lock_guard lock(audio_->mx);
    if (audio_->filled < 1 || audio_->seconds <= 0 || (dur_ > 0 && audio_->seconds + .2 < .95 * dur_)) return false;
    return std::any_of(audio_->peaks.begin(), audio_->peaks.end(), [](float peak) { return peak > .001f; });
}

void MediaPreviewer::OnAnalysisProgress() {
    if (closed_ || !audio_) return;
    if (audio_->failed && barWave_) SyncWaveform();   // nothing to draw: back to the slider
    if (bar_ && barWave_) bar_->Invalidate();         // more peaks
    if (audio_->waveDone && !audio_->failed && !waveReported_) {
        waveReported_ = true;
        LengthChanged();   // the real length is known now
        if (LogEnabled()) {
            float mx = 0;
            { std::lock_guard<std::mutex> lk(audio_->mx); for (float v : audio_->peaks) mx = std::max(mx, v); }
            Log(L"media: waveform ready, %d of %d buckets of %.4f s, sound %.2f s, length %.2f s, max peak %.3f", audio_->filled,
                AudioAnalysis::kBuckets, audio_->bucketSec, audio_->seconds, Length(), mx);
        }
    }
    SyncLoudness();
    if (audio_->failed) SyncSpectrogram();            // nothing to draw: the cover / card again
    else if (SpecOn() && CardShown()) InvalidateRect(Engine::Get().VideoWindow(), nullptr, FALSE);   // more columns
    if (audio_->musicDone && !musicReported_) {   // key / tempo after the first minutes: the card's line + the panel
        musicReported_ = true;
        if (CardShown()) InvalidateRect(Engine::Get().VideoWindow(), nullptr, FALSE);
        host.InfoChanged();
    }
    if (audio_->statsDone && !statsReported_) { statsReported_ = true; host.InfoChanged(); }
    if (audio_->loudDone && !loudReported_) {
        loudReported_ = true;
        if (CardShown()) InvalidateRect(Engine::Get().VideoWindow(), nullptr, FALSE);   // the card's loudness line
        host.InfoChanged();
    }
}

void MediaPreviewer::BuildInfo(std::vector<InfoSection>& out) {
    detailsRequested_ = true;
    if (probePending_) StartProbe();
    if (probe_ && probe_->ok) {
        out.insert(out.end(), probe_->sections.begin(), probe_->sections.end());
    } else {
        // What mpv knows (ffprobe missing / failed / still running).
        if (HasPicture()) {
            InfoSection v{L"Video", {}};
            if (!vcodec_.empty()) v.rows.push_back({L"Codec", VideoCodecName(vcodec_, vprofile_, IsStill())});
            if (w_ > 0) v.rows.push_back({L"Resolution", Format(L"%lld × %lld", (long long)w_, (long long)h_)});
            if (fps_ > 0 && !IsStill()) v.rows.push_back({L"Frame rate", FpsText(fps_)});
            std::string pf = hwPixfmt_.empty() ? pixfmt_ : hwPixfmt_;
            if (!pf.empty()) v.rows.push_back({L"Pixel format", Utf8ToWide(pf.c_str()), true});
            if (dur_ > 0 && !IsStill()) v.rows.push_back({L"Duration", FormatDuration(dur_)});
            out.push_back(std::move(v));
        }
        if (!acodec_.empty()) {
            InfoSection a{L"Audio", {}};
            a.rows.push_back({L"Codec", AudioCodecName(acodec_)});
            if (srate_ > 0) a.rows.push_back({L"Sample rate", Format(L"%.1f kHz", srate_ / 1000.0)});
            if (chans_ > 0) a.rows.push_back({L"Channels", Format(L"%lld", (long long)chans_)});
            if (dur_ > 0 && !HasPicture()) a.rows.push_back({L"Duration", FormatDuration(dur_)});
            out.push_back(std::move(a));
        }
        if (probe_ && !probe_->ok && !probe_->error.empty()) out.push_back({L"Details", {{L"Note", probe_->error}}});
        else if (!probe_ && !PreviewIsolated()) out.push_back({L"Details", {{L"Note", L"Reading details…"}}});
    }
    if (!PreviewIsolated() && audio_ && (WaveKindAudio() || infoWanted_)) {
        InfoSection l{L"Loudness (EBU R128)", {}};
        if (audio_->loudDone && !audio_->failed && !std::isnan(audio_->lufs)) {
            l.rows.push_back({L"Integrated", Format(L"%.1f LUFS", audio_->lufs)});
            if (!std::isnan(audio_->truePeak)) l.rows.push_back({L"True peak", Format(L"%.1f dBTP", audio_->truePeak)});
            if (!std::isnan(audio_->lra)) l.rows.push_back({L"Loudness range", Format(L"%.1f LU", audio_->lra)});
        } else if (audio_->failed || audio_->loudDone) {
            l.rows.push_back({L"Note", FindTool(L"ffmpeg.exe").empty() ? MissingDepText(Dep::Ffmpeg) : L"Could not be measured"});
        } else {
            l.rows.push_back({L"Integrated", L"Measuring…"});
        }
        out.push_back(std::move(l));
    }
    // 2.2 music analysis: key / tempo / tuning (a normal section for music, advanced for a video's sound) and the
    // signal statistics (advanced). A video's sound is only analysed once Info is open.
    bool music = WaveKindAudio();
    // Keyframes / bitrate mode of a video: a packet scan (no decoding) once Info is open.
    if (!PreviewIsolated() && kind_ == Kind::Av && HasPicture() && !IsStill() && analysisStarted_ && !gopReq_ && host.InfoShown()) {
        gopReq_ = true;
        auto res = std::make_shared<InfoSection>();
        std::wstring path = file_.path;
        Async([this, res, path] { *res = RunPacketProbe(path, [this] { return Cancelled(); }); },
              [this, res] { if (!closed_) { gop_ = res; host.InfoChanged(); } });
    }
    if (gop_) out.push_back(*gop_);
    else if (gopReq_) out.push_back({L"Keyframes and bitrate", {{L"GOP length", L"Reading…"}}, true});
    if (!music && kind_ == Kind::Av && HasPicture() && !acodec_.empty() && !infoWanted_ && host.InfoShown()) {
        infoWanted_ = true;
        std::weak_ptr<Previewer> weak = weak_from_this();
        host.Post([weak] { if (auto sp = weak.lock(); sp && !sp->Cancelled()) static_cast<MediaPreviewer*>(sp.get())->SyncWaveform(); });
    }
    if (audio_ && !audio_->failed) {
        bool md = audio_->musicDone, sd = audio_->statsDone, ld = audio_->loudDone;
        AddMusicInfo(md ? &audio_->music : nullptr, sd ? &audio_->stats : nullptr, music, ld ? audio_->lufs : NAN,
                     ld ? audio_->truePeak : NAN, true, out);
    }
}

// ------------------------------------------------------------------ copy / save frame
void MediaPreviewer::CopyFrame() {
    // screenshot-raw returns the decoded frame (bgr0) in the command reply; see OnCommandReply.
    Engine::Get().CmdTagged(kTagShotRaw, {"screenshot-raw", "video"});
}

void MediaPreviewer::SaveFrame() {
    // Video: next to the file, name_hh-mm-ss.png. Sequence: next to the frames, shot_0042_frame.png.
    const std::wstring& src = file_.path;
    std::wstring dir = src.substr(0, src.find_last_of(L"\\/") + 1);
    std::wstring stem = src.substr(dir.size());
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) stem = stem.substr(0, dot);
    long long t = (long long)std::max(0.0, DisplayTime());
    std::wstring base = dir + stem + Format(L"_%02lld-%02lld-%02lld", t / 3600, (t / 60) % 60, t % 60);
    std::wstring path = base + L".png";
    for (int i = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && i < 100; ++i)
        path = base + Format(L" (%d).png", i);
    savePath_ = path;
    std::string u = WideToUtf8(path);
    Engine::Get().CmdTagged(kTagShotFile, {"screenshot-to-file", u.c_str(), "video"});
}

void MediaPreviewer::OnCommandReply(Tag tag, int error, const mpv_node* res) {
    if (closed_) return;
    if (tag == kTagShotFile) {
        std::wstring name = savePath_.substr(savePath_.find_last_of(L"\\/") + 1);
        if (error < 0) {
            Log(L"media: save frame failed: %S", Mpv().mpv_error_string(error));
            ShowToast(L"Couldn't save the frame", kGlyphError);
        } else {
            Log(L"media: frame saved to %s", savePath_.c_str());
            ShowToast(L"Saved " + name, kGlyphSave);
        }
        return;
    }
    if (tag != kTagShotRaw) return;
    const mpv_node* data = res ? NodeGet(res, "data") : nullptr;
    int64_t w = res ? NodeInt(res, "w") : 0, h = res ? NodeInt(res, "h") : 0, stride = res ? NodeInt(res, "stride") : 0;
    std::string fmt = res ? NodeStr(res, "format") : "";
    if (error < 0 || !data || data->format != MPV_FORMAT_BYTE_ARRAY || w <= 0 || h <= 0 || stride < w * 4 ||
        (int64_t)data->u.ba->size < stride * h || (!fmt.empty() && fmt != "bgr0" && fmt != "bgra")) {
        Log(L"media: screenshot-raw failed (%S, format %S)", error < 0 ? Mpv().mpv_error_string(error) : "bad reply", fmt.c_str());
        ShowToast(L"Couldn't copy the frame", kGlyphError);
        return;
    }
    // The node is only valid until the next mpv_wait_event: copy it, convert on a worker.
    auto pixels = std::make_shared<std::vector<uint8_t>>((const uint8_t*)data->u.ba->data, (const uint8_t*)data->u.ba->data + stride * h);
    struct Dib { HGLOBAL g = nullptr; ~Dib() { if (g) GlobalFree(g); } };
    auto dib = std::make_shared<Dib>();
    Async(
        [pixels, dib, w, h, stride] {
            // CF_DIB: bottom-up 32-bit BI_RGB; alpha forced to 255 (some apps read the 4th byte).
            size_t row = size_t(w) * 4, bytes = sizeof(BITMAPINFOHEADER) + row * size_t(h);
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!g) return;
            auto* bih = (BITMAPINFOHEADER*)GlobalLock(g);
            *bih = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), (LONG)w, (LONG)h, 1, 32, BI_RGB};
            bih->biSizeImage = DWORD(row * size_t(h));
            uint8_t* dst = (uint8_t*)(bih + 1);
            for (int64_t y = 0; y < h; ++y) {
                const uint8_t* s = pixels->data() + size_t(h - 1 - y) * size_t(stride);
                uint8_t* d = dst + size_t(y) * row;
                memcpy(d, s, row);
                for (size_t x = 3; x < row; x += 4) d[x] = 255;
            }
            GlobalUnlock(g);
            dib->g = g;
        },
        [this, dib, w, h] {
            if (!dib->g) { ShowToast(L"Couldn't copy the frame", kGlyphError); return; }
            if (GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD", nullptr, 0)) {
                // Exercise the actual frame request and conversion without owning the user's clipboard.
                auto header = static_cast<const BITMAPINFOHEADER*>(GlobalLock(dib->g));
                if (header) {
                    Log(L"media: test frame DIB %ldx%ld %u-bit", header->biWidth, header->biHeight, header->biBitCount);
                    GlobalUnlock(dib->g);
                }
                return;
            }
            if (OpenClipboard(host.Window())) {
                EmptyClipboard();
                if (SetClipboardData(CF_DIB, dib->g)) dib->g = nullptr;   // the clipboard owns it now
                CloseClipboard();
            }
            bool ok = dib->g == nullptr;
            Log(L"media: frame %lldx%lld copied to the clipboard: %d", (long long)w, (long long)h, ok ? 1 : 0);
            ShowToast(ok ? (IsStill() ? L"Image copied" : L"Frame copied") : L"Couldn't open the clipboard", ok ? ui::Icon::Copy : kGlyphError);
        });
}

// ------------------------------------------------------------------ toast
void MediaPreviewer::ShowToast(const std::wstring& text, wchar_t glyph) {
    toastText_ = text;
    toastGlyph_ = glyph;
    toastAt_ = NowMs();
    if (!toast_) {
        toast_ = host.CreateOverlay();
        toast_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderToast(rt, sz); };
        toast_->Place(ui::Anchor::TopCenter, 420, 52, 10);
    }
    toast_->Invalidate();
    toast_->Poke();
}

bool MediaPreviewer::RenderToast(ID2D1RenderTarget* rt, D2D1_SIZE_F size) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    float tw = std::min(p.MeasureText(toastText_, ui::Tok::Body), size.width - 80);
    float w = tw + 30 + 32;
    D2D1_RECT_F r = D2D1::RectF((size.width - w) / 2, 6, (size.width + w) / 2, 6 + 38);
    p.Panel(r, 8.f, 0.96f);
    p.Glyph(toastGlyph_, Rc(r.left + 12, r.top, 20, 38), ui::Tok::Icon, toastGlyph_ == kGlyphError ? th.textDim : th.accent);
    p.Text(toastText_, D2D1::RectF(r.left + 40, r.top, r.right - 14, r.bottom), ui::Tok::Body, th.text);
    return false;
}

// ------------------------------------------------------------------ audio card (art + tags, loudness)
void MediaPreviewer::PaintCard(HDC dc, const RECT& rc) {
    const Theme& th = host.GetTheme();
    float s = host.Scale();
    if (!cardRt_) {
        // Software target: a static card doesn't need a GPU device (and can't be hurt by a busy GPU).
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                                                  96.f * s, 96.f * s);
        if (FAILED(host.D2DFactory()->CreateDCRenderTarget(&props, &cardRt_))) return;
    }
    if (FAILED(cardRt_->BindDC(dc, &rc))) return;
    cardRt_->BeginDraw();
    cardRt_->Clear(th.bg);
    ui::Painter p(cardRt_.Get(), th, host.DWrite());
    float W = (rc.right - rc.left) / s, H = (rc.bottom - rc.top) / s;
    // The waveform is the bar's seek row now: the card is art + tags + loudness above the bar.
    float areaB = H - (BarGeo::Margin + BarGeo::Shadow + BarGeo::PillHFor(barWave_)) - ui::Tok::S2;
    if (SpecOn()) {
        // title line, then the spectrogram over the rest.
        std::wstring name = title_.empty() ? file_.name : (artist_.empty() ? title_ : artist_ + L" \u2013 " + title_);
        std::wstring right = audio_ && audio_->musicDone ? KeyBpmLine(audio_->music) : std::wstring();
        float rw = right.empty() ? 0 : p.MeasureText(right, 12.f) + 4;
        p.Text(name, D2D1::RectF(16, 10, W - 16 - rw - 12, 34), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (!right.empty()) p.Text(right, D2D1::RectF(W - 16 - rw, 10, W - 16, 34), 12.f, th.textDim, 2);
        DrawSpectrogram(p, D2D1::RectF(16, 42, W - 16, std::max(80.f, areaB - 4)));
        if (cardRt_->EndDraw() == D2DERR_RECREATE_TARGET) { cardRt_.Reset(); specBmp_.Reset(); }
        return;
    }
    float art = std::clamp(std::min(W * 0.3f, areaB - 40), 64.f, 176.f);
    float gap = 28;
    float textW = std::min(380.f, W - 64 - art - gap);
    std::wstring title = title_;
    if (title.empty()) {
        title = file_.name;
        size_t dot = title.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) title = title.substr(0, dot);
    }
    std::wstring fmt;
    {
        std::wstring codec = acodec_.empty() ? std::wstring() : AudioCodecName(acodec_);
        fmt = codec;
        if (srate_ > 0) fmt += (fmt.empty() ? L"" : L" · ") + (srate_ % 1000 == 0 ? Format(L"%d kHz", int(srate_ / 1000)) : Format(L"%.1f kHz", srate_ / 1000.0));
        if (chans_ > 0) fmt += (fmt.empty() ? L"" : L" · ") + std::wstring(chans_ == 1 ? L"Mono" : chans_ == 2 ? L"Stereo" : Format(L"%d channels", (int)chans_).c_str());
    }
    // Loudness line (EBU R128), measured progressively on a worker.
    std::wstring loud;
    if (!PreviewIsolated() && audio_ && !audio_->failed) {
        if (audio_->loudDone && !std::isnan(audio_->lufs))
            loud = Format(L"%.1f LUFS  ·  %.1f dBTP  ·  LRA %.1f LU", audio_->lufs, audio_->truePeak, audio_->lra);
        else if (!audio_->loudDone) loud = L"Measuring loudness…";
    }
    // key and tempo under the loudness line once the first minutes are analysed.
    std::wstring keyBpm;
    if (audio_ && !audio_->failed && audio_->musicDone) keyBpm = KeyBpmLine(audio_->music);
    // Shrink the text column to its content so the art + text group is really centred.
    float need = std::max({p.MeasureText(title, ui::Tok::Subtitle, DWRITE_FONT_WEIGHT_SEMI_BOLD), p.MeasureText(artist_, ui::Tok::Body),
                           p.MeasureText(album_, ui::Tok::Body), p.MeasureText(fmt, 12.f), p.MeasureText(loud, 12.f),
                           p.MeasureText(keyBpm, 12.f)}) + 4;
    textW = std::min(textW, std::max(need, 120.f));
    bool stacked = textW < 120;
    D2D1_RECT_F artRc;
    float tx, ty, tw;
    float textH = float(32 + (artist_.empty() ? 0 : 22) + (album_.empty() ? 0 : 20) + (fmt.empty() ? 0 : 26) + (loud.empty() ? 0 : 18) +
                  (keyBpm.empty() ? 0 : 18));
    if (!stacked) {
        float groupW = art + gap + textW;
        float x0 = (W - groupW) / 2, y0 = std::max(16.f, (areaB - art) / 2);
        artRc = Rc(x0, y0, art, art);
        tx = x0 + art + gap; tw = textW;
        ty = y0 + (art - textH) / 2;
    } else {
        art = std::clamp(areaB - 110, 48.f, 140.f);
        float y0 = std::max(12.f, (areaB - art - 96) / 2);
        artRc = Rc((W - art) / 2, y0, art, art);
        tx = 16; tw = W - 32; ty = y0 + art + 14;
    }
    // Placeholder art: a card with the music glyph.
    p.FillRound(artRc, ui::Tok::Radius, th.card);
    p.StrokeRound(artRc, ui::Tok::Radius, th.cardStroke);
    p.Glyph(ui::Icon::Music, artRc, art * 0.36f, th.textDim);
    int align = stacked ? 1 : 0;
    p.Text(title, Rc(tx, ty, tw, 30), ui::Tok::Subtitle, th.text, align, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    float y = ty + 32;
    if (!artist_.empty()) { p.Text(artist_, Rc(tx, y, tw, 22), ui::Tok::Body, th.text, align); y += 22; }
    if (!album_.empty()) { p.Text(album_, Rc(tx, y, tw, 20), ui::Tok::Body, th.textDim, align); y += 20; }
    if (!fmt.empty()) { p.Text(fmt, Rc(tx, y + 6, tw, 20), 12.f, th.textDim, align); y += 26; }
    if (!loud.empty()) { p.Text(loud, Rc(tx, y, tw, 18), 12.f, audio_->loudDone ? th.textDim : ui::WithAlpha(th.textDim, 0.7f), align); y += 18; }
    if (!keyBpm.empty()) p.Text(keyBpm, Rc(tx, y, tw, 18), 12.f, th.textDim, align);

    if (cardRt_->EndDraw() == D2DERR_RECREATE_TARGET) { cardRt_.Reset(); specBmp_.Reset(); }
}

// ------------------------------------------------------------------ video window input
bool MediaPreviewer::OnVideoMessage(HWND w, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) {
    if (!attached_ || closed_) return false;
    bool still = IsStill();
    switch (msg) {
    case WM_ERASEBKGND:
        if (CardShown()) { result = 1; return true; }   // WM_PAINT covers everything
        return false;
    case WM_PAINT:
        if (!CardShown()) return false;
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            RECT rc; GetClientRect(w, &rc);
            PaintCard(dc, rc);
            EndPaint(w, &ps);
        }
        result = 0;
        return true;
    case WM_SIZE:
        if (CardShown()) InvalidateRect(w, nullptr, FALSE);
        return false;
    case WM_SETCURSOR:
        if (LOWORD(lp) != HTCLIENT || !IsReady()) return false;
        if (HasPicture() && !albumArt_ && !still && bar_ && !bar_->Visible() && !Engine::Get().Play().pause) SetCursor(nullptr);
        else SetCursor(LoadCursor(nullptr, still && dragging_ ? IDC_SIZEALL : IDC_ARROW));
        result = TRUE;
        return true;
    }
    if (!IsReady()) return false;

    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    switch (msg) {
    case WM_MOUSEMOVE: {
        POINT sp = pt;
        ClientToScreen(w, &sp);
        // Windows sends a synthetic WM_MOUSEMOVE when a window appears / disappears under the
        // cursor (our own bar fading out): only real movement counts as activity.
        if (sp.x != lastMouse_.x || sp.y != lastMouse_.y) {
            lastMouse_ = sp;
            host.PokeOverlays();
            if (GetCursor() == nullptr) SetCursor(LoadCursor(nullptr, IDC_ARROW));
        }
        if (still && dragging_) {
            RECT rc; GetClientRect(w, &rc);
            double s0 = std::min({1.0, rc.right / (double)std::max<int64_t>(w_, 1), rc.bottom / (double)std::max<int64_t>(h_, 1)});
            double k0 = std::pow(2.0, zoom_);
            double sw = w_ * s0 * k0, sh = h_ * s0 * k0;
            if (sw > 0 && sh > 0) {
                panX_ = LimitPan(panX_ + (pt.x - dragLast_.x) / sw, sw, rc.right);
                panY_ = LimitPan(panY_ + (pt.y - dragLast_.y) / sh, sh, rc.bottom);
                auto& e = Engine::Get();
                e.SetDouble("video-pan-x", panX_);
                e.SetDouble("video-pan-y", panY_);
            }
            dragLast_ = pt;
        }
        result = 0;
        return true;
    }
    case WM_LBUTTONDOWN:
        if (CardShown() && SpecOn() && Length() > 0) {
            // a click on the spectrogram seeks there.
            float s = host.Scale(), x = pt.x / s, y = pt.y / s;
            if (x >= specRc_.left && x <= specRc_.right && y >= specRc_.top && y <= specRc_.bottom && specRc_.right > specRc_.left) {
                double t = (x - specRc_.left) / (specRc_.right - specRc_.left) * Length();
                SeekTo(t, true);
                Log(L"media: spectrogram seek %.2f s", t);
                specClick_ = true;
                result = 0;
                return true;
            }
        }
        SetCapture(w);
        lDown_ = true;
        dblPending_ = false;
        dragLast_ = pt;
        lastDown_ = pt;
        if (still) dragging_ = true;
        result = 0;
        return true;
    case WM_LBUTTONDBLCLK:
        SetCapture(w);
        lDown_ = true;
        dblPending_ = true;   // the matching button-up must not toggle pause again
        if (still) {
            if (std::fabs(ZoomPercent() - 100) < 0.5 || zoom_ > 0) ResetZoom();
            else ZoomTo100();
        } else if (HasPicture() && !albumArt_) {
            // The first click of the pair already toggled pause: undo it, then go full screen.
            TogglePause();
            IHost* h = &host;
            host.Post([h] { h->HostAction(L"fullscreen"); });
        } else {
            TogglePause();   // audio: a double click is just two clicks
        }
        result = 0;
        return true;
    case WM_LBUTTONUP: {
        if (specClick_) { specClick_ = false; result = 0; return true; }
        bool wasDown = lDown_;
        lDown_ = false;
        dragging_ = false;
        if (GetCapture() == w) ReleaseCapture();
        bool moved = std::abs(pt.x - lastDown_.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(pt.y - lastDown_.y) > GetSystemMetrics(SM_CYDRAG);
        if (wasDown && !dblPending_ && !still && !moved) TogglePause();
        dblPending_ = false;
        result = 0;
        return true;
    }
    case WM_CAPTURECHANGED:
        lDown_ = dragging_ = false;
        return false;
    case WM_RBUTTONDOWN:
        result = 0;
        return true;
    case WM_RBUTTONUP: {
        POINT sp = pt;
        ClientToScreen(w, &sp);
        host.ShowContextMenu(sp);
        result = 0;
        return true;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        bool shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) || GetKeyState(VK_SHIFT) < 0;
        POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};   // wheel messages carry screen coordinates
        if (still) {
            POINT cp = sp;
            ScreenToClient(w, &cp);
            Zoom(0.25 * delta / WHEEL_DELTA, cp, true);
            if (zoomPill_) zoomPill_->Poke();
        } else if (shift) SeekRelative(delta > 0 ? 5 : -5);
        else ChangeVolume(5.0 * delta / WHEEL_DELTA);
        host.PokeOverlays();
        result = 0;
        return true;
    }
    }
    return false;
}

// ------------------------------------------------------------------ stills: zoom pill + zoom
// mpv video-zoom is log2 of the scale. The geometry mirrors mpv's: the image is fitted with
// video-unscaled=downscale-big, centred, then shifted by video-pan-* in units of the scaled size.
double MediaPreviewer::ZoomPercent() const {
    HWND v = Engine::Get().VideoWindow();
    if (!v || w_ <= 0 || h_ <= 0) return 100;
    RECT rc; GetClientRect(v, &rc);
    double s0 = std::min({1.0, rc.right / (double)w_, rc.bottom / (double)h_});
    return s0 * std::pow(2.0, zoom_) * 100.0;
}

void MediaPreviewer::Zoom(double delta, POINT anchor, bool atPoint) {
    HWND v = Engine::Get().VideoWindow();
    if (!v || w_ <= 0 || h_ <= 0) return;
    RECT rc; GetClientRect(v, &rc);
    double W = rc.right, H = rc.bottom;
    if (W <= 0 || H <= 0) return;
    double s0 = std::min({1.0, W / (double)w_, H / (double)h_});
    double k0 = std::pow(2.0, zoom_);
    double sw = w_ * s0 * k0, sh = h_ * s0 * k0;
    POINT pt{LONG(W / 2), LONG(H / 2)};
    if (atPoint && anchor.x >= 0 && anchor.y >= 0 && anchor.x < W && anchor.y < H) pt = anchor;
    double left = (W - sw) / 2 + panX_ * sw, top = (H - sh) / 2 + panY_ * sh;
    double u = (pt.x - left) / sw, t = (pt.y - top) / sh;
    double nz = std::clamp(zoom_ + delta, -3.0, 6.0);
    if (nz == zoom_) return;
    double k = std::pow(2.0, nz - zoom_);
    double sw2 = sw * k, sh2 = sh * k;
    zoom_ = nz;
    if (zoom_ <= 0) { panX_ = panY_ = 0; }   // fits the window again: re-centre
    else {
        panX_ = LimitPan((pt.x - u * sw2 - (W - sw2) / 2) / sw2, sw2, W);
        panY_ = LimitPan((pt.y - t * sh2 - (H - sh2) / 2) / sh2, sh2, H);
    }
    auto& e = Engine::Get();
    e.SetDouble("video-zoom", zoom_);
    e.SetDouble("video-pan-x", panX_);
    e.SetDouble("video-pan-y", panY_);
    if (zoomPill_) { zoomPill_->Invalidate(); zoomPill_->Poke(); }
}

std::vector<double> MediaPreviewer::SaveView() {
    if (IsStill()) return {zoom_, panX_, panY_};
    return {DisplayTime(), Engine::Get().Play().pause ? 1.0 : 0.0, dur_, 0};
}
void MediaPreviewer::RestoreView(const std::vector<double>& v) {
    auto& e = Engine::Get();
    if (v.size() == 3 && IsStill()) {
        zoom_ = v[0]; panX_ = v[1]; panY_ = v[2];
        e.SetDouble("video-zoom", zoom_);
        e.SetDouble("video-pan-x", panX_);
        e.SetDouble("video-pan-y", panY_);
    } else if (v.size() == 4 && !IsStill()) {
        const double now = dur_ > 0 ? dur_ : e.Play().duration;
        if (v[0] > 0.2 && (now <= 0 || v[0] < now - 0.2)) SeekTo(v[0], true);   // shorter now: from the start
        e.SetFlag("pause", v[1] != 0);
    }
}
void MediaPreviewer::ResetZoom() {
    zoom_ = panX_ = panY_ = 0;
    auto& e = Engine::Get();
    e.SetDouble("video-zoom", 0);
    e.SetDouble("video-pan-x", 0);
    e.SetDouble("video-pan-y", 0);
    if (zoomPill_) { zoomPill_->Invalidate(); zoomPill_->Poke(); }
}

void MediaPreviewer::ZoomTo100() {
    double fit = ZoomPercent() / std::pow(2.0, zoom_) / 100.0;   // fit scale s0
    zoom_ = fit > 0 ? -std::log2(fit) : 0;
    panX_ = panY_ = 0;
    auto& e = Engine::Get();
    e.SetDouble("video-zoom", zoom_);
    e.SetDouble("video-pan-x", 0);
    e.SetDouble("video-pan-y", 0);
    if (zoomPill_) { zoomPill_->Invalidate(); zoomPill_->Poke(); }
}

bool MediaPreviewer::RenderZoomPill(ID2D1RenderTarget* rt, D2D1_SIZE_F size) {
    using namespace ui;
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    auto& z = pill_w_;
    z.pill = D2D1::RectF(BarGeo::Side, 2, size.width - BarGeo::Side, 2 + Tok::PillH);
    Row r(D2D1::RectF(z.pill.left + Tok::PillPad, z.pill.top + Tok::PillPad, z.pill.right - Tok::PillPad, z.pill.bottom - Tok::PillPad));
    int iMinus = r.Left(Tok::Btn), iPct = r.Left(60), iPlus = r.Left(Tok::Btn);
    r.SepLeft();
    int iFit = r.Left(Tok::Btn);
    r.Layout();
    z.minus.rect = r.Rect(iMinus);
    z.pct.rect = r.Rect(iPct);
    z.plus.rect = r.Rect(iPlus);
    z.fit.rect = r.Rect(iFit);
    p.Panel(z.pill, Tok::Radius, 0.94f);
    p.IconButton(z.minus, ui::Icon::ZoomOut, 14.f);
    FlatTextButton(p, z.pct, Format(L"%d%%", (int)std::lround(ZoomPercent())), false);
    p.IconButton(z.plus, ui::Icon::ZoomIn, 14.f);
    RowSeparators(p, r);
    p.IconButton(z.fit, ui::Icon::FitPage, 14.f);
    bool anim = false;
    for (ui::Button* b : {&z.minus, &z.pct, &z.plus, &z.fit}) anim |= b->hoverAnim.Running();
    return anim;
}

bool MediaPreviewer::ZoomPillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    auto& z = pill_w_;
    if (msg == WM_MOUSEWHEEL) {
        Zoom(0.25 * GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA, POINT{-1, -1}, false);
        return true;
    }
    if (msg == WM_RBUTTONUP || msg == WM_RBUTTONDOWN) return false;
    if (z.minus.Track(msg, pt)) Zoom(-0.5, POINT{-1, -1}, false);
    if (z.plus.Track(msg, pt)) Zoom(0.5, POINT{-1, -1}, false);
    if (z.pct.Track(msg, pt)) { if (std::fabs(ZoomPercent() - 100) < 0.5) ResetZoom(); else ZoomTo100(); }
    if (z.fit.Track(msg, pt)) ResetZoom();
    if (zoomPill_) zoomPill_->Invalidate();
    return ui::InRect(z.pill, pt);
}

void MediaPreviewer::OnDeviceLost() { cardRt_.Reset(); }

} // namespace glimpse::media
