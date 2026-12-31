// Pluto image module - zoom / pan / rotate view shared by the WIC, animation and SVG previewers,
// plus its zoom pill overlay and the common right-click menu items.
//
// View model: the *target* (fit_ / zoom_ / cx_, cy_) changes instantly on input; Render eases the
// on-screen mapping towards it. A zoom animation is a pure zoom about the one screen point that
// is at the same place in the start and end mapping (for a wheel step: the cursor), with the
// scale eased in log space - so it reads as a smooth camera move, never a slide-then-zoom.
// Rotation additionally eases an extra rotation about the view centre from -/+90 deg to 0.
// At rest the image's top-left is snapped to device pixels, so 100% stays pixel exact.
#include "image/img_common.h"
#include "core/keymap.h"
#include "ui/flyout.h"
#include "ui/ui_accessible.h"
#include "ui/ui_native_dialog.h"
#include <commdlg.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>

namespace glimpse::img {

namespace {
constexpr double kMaxZoom = 64.0;     // 6400%
constexpr double kWheelStep = 1.2;    // per wheel notch (120 units); smaller deltas scale smoothly
constexpr double kAnimWheelMs = 120, kAnimStepMs = 200, kAnimToggleMs = 240, kAnimRotateMs = 260;
// Zoom ladder for the +/- buttons and keys (nice round percentages like Photos).
constexpr double kSteps[] = {0.02, 0.05, 0.1, 0.125, 1.0 / 6, 0.25, 1.0 / 3, 0.5, 2.0 / 3, 0.75, 1.0, 1.25, 1.5, 2.0,
                             3.0, 4.0, 6.0, 8.0, 12.0, 16.0, 24.0, 32.0, 48.0, 64.0};

enum : UINT {
    kMiCopy = 1, kMiZoomIn, kMiZoomOut, kMiFit, kMiActual, kMiRotL, kMiRotR, kMiPlay, kMiText, kMiCopySel, kMiCopyAll, kMiPick, kMiNextFrame, kMiPrevFrame,
    kMiBack,   // + BackKind, up to kMiBack + 4
};

// The background behind transparent pictures: for every file of this preview, the checkerboard again in the next.
enum class BackKind { Checker, White, Black, Grey, Custom };
struct Backdrop { BackKind kind = BackKind::Checker; uint32_t custom = 0x3A86FF; unsigned session = 0; } g_back;
struct BackName { BackKind kind; const wchar_t* name; };
constexpr BackName kBacks[] = {{BackKind::Checker, L"Checkerboard"}, {BackKind::White, L"White"}, {BackKind::Black, L"Black"},
                               {BackKind::Grey, L"Neutral grey"}, {BackKind::Custom, L"Custom colour\u2026"}};
HWND g_colorDlg = nullptr;

Backdrop& Back(IHost& host) {
    if (g_back.session != host.Session()) { g_back = {}; g_back.session = host.Session(); }
    return g_back;
}
uint32_t BackRgb(const Backdrop& b) {
    return b.kind == BackKind::White ? 0xFFFFFF : b.kind == BackKind::Black ? 0 : b.kind == BackKind::Grey ? 0x808080 : b.custom;
}

constexpr float kTipBand = 34;         // room above the pill for a button's tooltip
constexpr double kTipDelayMs = 450;
enum PillButton { kPbPlay, kPbOut, kPbPct, kPbIn, kPbRotate, kPbBack, kPbText, kPbCount };

// Pill geometry (DIPs). The overlay is larger than the pill by the shadow's extent.
namespace Tok = ui::Tok;
constexpr float kPctW = 56;   // "6400%" at 13 px
constexpr float kShL = 4, kShT = 2, kShR = 4, kShB = 8;
} // namespace

void ZoomView::SetNaturalSize(int w, int h) {
    natW_ = std::max(w, 1);
    natH_ = std::max(h, 1);
    fit_ = true;
    animOn_ = false;
    haveDisplay_ = false;
}

void ZoomView::SetStatusBase(std::wstring s) {
    statusBase_ = std::move(s);
    UpdateStatus();
}

void ZoomView::Note(const std::wstring& s) {
    note_ = s;
    noteUntil_ = NowMs() + 2500;
    UpdateStatus();
    if (pill_.ov) pill_.ov->Invalidate();   // its render loop expires the note
}

void ZoomView::UpdateStatus() {
    if (statusBase_.empty()) return;
    std::wstring t = statusBase_;
    if (HasNaturalSize()) t += Format(L" · %d%%", (int)std::lround(CurrentZoom() * 100.0));
    if (!note_.empty()) {
        if (NowMs() < noteUntil_) t += L" · " + note_;
        else note_.clear();
    }
    if (t != lastStatus_) {
        lastStatus_ = t;
        host.SetStatus(t);
        if (pill_.ov) pill_.ov->Invalidate();
    }
}

void ZoomView::RefreshPill() {
    if (!pill_.ov) return;
    if (pill_.anim != HasAnimation()) PlacePill();
    pill_.ov->Keep(HasAnimation() && AnimationPaused());
    pill_.ov->Invalidate();
}

void ZoomView::ViewSizeDip(double& w, double& h) const {
    if (vw_ > 0 && vh_ > 0) { w = vw_; h = vh_; return; }
    // Before the first Render: the content rect the host already laid out.
    RECT r = host.ContentRectPx();
    float s = host.Scale();
    w = std::max<LONG>(r.right - r.left, 1) / s;
    h = std::max<LONG>(r.bottom - r.top, 1) / s;
}

D2D1_POINT_2F ZoomView::ViewCenter() const {
    double w, h;
    ViewSizeDip(w, h);
    return D2D1::Point2F((float)w / 2, (float)h / 2);
}

double ZoomView::FitZoom() const {
    if (!HasNaturalSize()) return 1.0;
    double w, h;
    ViewSizeDip(w, h);
    double s = host.Scale();
    // Never enlarge in fit mode: small images stay at 100%, centered.
    const double most = PixelFit(), k = std::min({most, w * s / RotW(), h * s / RotH()});
    return most > 1 && k > 1 ? std::floor(k) : k;
}

std::vector<double> ZoomView::SaveView() {
    if (!HasNaturalSize()) return {};
    return {double(rot_), fit_ ? 1.0 : 0.0, zoom_ * RotW(), cx_ / RotW(), cy_ / RotH()};
}
// The same part of the picture at the same size on screen, also when it has more pixels now.
void ZoomView::RestoreView(const std::vector<double>& v) {
    if (v.size() != 5 || !HasNaturalSize()) return;
    rot_ = int(v[0]) & 3;
    fit_ = v[1] != 0;
    if (!fit_) {
        zoom_ = v[2] / RotW();
        cx_ = v[3] * RotW();
        cy_ = v[4] * RotH();
    }
    StopAnim();
    haveDisplay_ = false;
    UpdateStatus();
    OnViewChanged();
    host.Invalidate();
}

void ZoomView::Clamp() {
    double s = host.Scale(), kd = zoom_ / s;
    auto axis = [kd](double& c, double r, double v) {
        if (r * kd <= v) c = r / 2;
        else c = std::clamp(c, v / 2 / kd, r - v / 2 / kd);
    };
    axis(cx_, RotW(), vw_);
    axis(cy_, RotH(), vh_);
}

bool ZoomView::CanPan() const {
    if (!HasNaturalSize() || fit_) return false;
    double kd = zoom_ / host.Scale();
    return RotW() * kd > vw_ + 0.5 || RotH() * kd > vh_ + 0.5;
}

// kd: DIPs per natural pixel; (ox, oy): top-left of the rotated image in DIPs.
D2D1_MATRIX_3X2_F ZoomView::ViewMatrix(double kd, double ox, double oy, float extraDeg, D2D1_RECT_F* imageRectDip) const {
    double s = host.Scale();
    // natural -> rotated-natural (quarter turns clockwise, back into the positive quadrant)
    float tx = 0, ty = 0;
    if (rot_ == 1) tx = (float)natH_;
    else if (rot_ == 2) { tx = (float)natW_; ty = (float)natH_; }
    else if (rot_ == 3) ty = (float)natW_;
    // Snapped to device pixels so 100% is pixel exact.
    double sl = std::round(ox * s) / s, st = std::round(oy * s) / s;
    D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Rotation(90.f * rot_) * D2D1::Matrix3x2F::Translation(tx, ty) *
                         D2D1::Matrix3x2F::Scale((float)kd, (float)kd) * D2D1::Matrix3x2F::Translation((float)sl, (float)st);
    if (extraDeg != 0.f)
        m = m * D2D1::Matrix3x2F::Rotation(extraDeg, D2D1::Point2F((float)vw_ / 2, (float)vh_ / 2));
    if (imageRectDip) *imageRectDip = D2D1::RectF((float)sl, (float)st, (float)(sl + RotW() * kd), (float)(st + RotH() * kd));
    return m;
}

void ZoomView::StartAnim(double ms, float rotFromDeg) {
    if (!haveDisplay_) { animOn_ = false; return; }   // nothing on screen yet: just jump
    a0z_ = dz_; a0x_ = dox_; a0y_ = doy_;
    rotFrom_ = rotFromDeg;
    animT0_ = NowMs();
    animMs_ = ms;
    animOn_ = true;
}

void ZoomView::Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    vw_ = rc.right - rc.left;
    vh_ = rc.bottom - rc.top;
    if (!HasNaturalSize() || vw_ <= 0 || vh_ <= 0) return;
    EnsurePill();
    if (pill_.ov && (pill_.hasBack != SeeThrough() || pill_.hasText != CanReadText())) PlacePill();
    if (fit_) {
        zoom_ = FitZoom();
        cx_ = RotW() / 2;
        cy_ = RotH() / 2;
    }
    Clamp();
    double s = host.Scale();
    double kd = zoom_ / s, ox = vw_ / 2 - cx_ * kd, oy = vh_ / 2 - cy_ * kd;
    float extra = 0.f;
    if (animOn_) {
        double t = (NowMs() - animT0_) / std::max(1.0, animMs_);
        if (t >= 1.0) {
            animOn_ = false;
        } else {
            double e = 1 - (1 - t) * (1 - t) * (1 - t);   // ease-out cubic
            double kd0 = a0z_ / s, kd1 = kd;
            double k = std::exp(std::log(kd0) + (std::log(kd1) - std::log(kd0)) * e);
            // Offsets follow the scale so the fixed point stays put; plain ease for pure pans.
            double u = std::abs(kd1 - kd0) > 1e-6 * kd1 ? (k - kd0) / (kd1 - kd0) : e;
            ox = a0x_ + (ox - a0x_) * u;
            oy = a0y_ + (oy - a0y_) * u;
            kd = k;
            extra = float(rotFrom_ * (1 - e));
            host.Invalidate();   // next frame
        }
    }
    dz_ = kd * s; dox_ = ox; doy_ = oy;
    haveDisplay_ = true;

    D2D1_RECT_F image{};
    D2D1_MATRIX_3X2_F m = ViewMatrix(kd, ox, oy, extra, &image);
    dc->SetTransform(m);
    if (ContentHasAlpha()) DrawBackground(dc, kd, extra == 0.f ? &image : nullptr);
    DrawContent(dc, m);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    if (textOn_ && textDone_ && extra == 0.f) DrawText(dc, m, kd, image);
    if (pickOn_ && extra == 0.f) DrawPicker(dc);
    UpdateStatus();   // fit zoom depends on the window size
}

void ZoomView::DrawBackground(ID2D1DeviceContext* dc, double kd, const D2D1_RECT_F* r) {
    const Backdrop& b = Back(host);
    if (b.kind == BackKind::Checker) { DrawChecker(dc, kd); return; }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(BackRgb(b)), &brush))) return;
    if (!r) { dc->FillRectangle(D2D1::RectF(0, 0, (float)natW_, (float)natH_), brush.Get()); return; }   // turning
    // Whole device pixels only: the picture's last row and column may cover part of a pixel, and the colour must not
    // shine through there around an opaque edge.
    const float s = host.Scale();
    D2D1_MATRIX_3X2_F m;
    dc->GetTransform(&m);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->FillRectangle(D2D1::RectF(r->left, r->top, std::floor(r->right * s + .01f) / s, std::floor(r->bottom * s + .01f) / s), brush.Get());
    dc->SetTransform(m);
}

// The same list from the button and from the key; the arrow keys choose.
void ZoomView::PickBackground() {
    if (!pill_.ov || !SeeThrough()) return;
    if (ui::Flyout::IsOpen()) { ui::Flyout::CloseAll(); return; }
    pill_.ov->Poke();
    const Backdrop& b = Back(host);
    std::vector<ui::FlyoutItem> items;
    for (const auto& e : kBacks) {
        ui::FlyoutItem it{int(e.kind) + 1, e.name};
        it.checked = e.kind == b.kind;
        if (e.kind == BackKind::Checker) it.hint = L"default";
        if (e.kind == BackKind::Custom && b.kind == e.kind) it.hint = ui::HexColor(b.custom);
        items.push_back(std::move(it));
    }
    RECT o{};
    GetWindowRect(pill_.ov->Hwnd(), &o);
    const float s = host.Scale();
    const D2D1_RECT_F& r = pill_.back.rect;
    RECT anchor{o.left + LONG(r.left * s), o.top + LONG(r.top * s), o.left + LONG(r.right * s), o.top + LONG(r.bottom * s)};
    auto self = std::static_pointer_cast<ZoomView>(shared_from_this());
    pill_.ov->Keep(true);
    ui::Flyout::Show(host, host.Window(), anchor, std::move(items), [self](int id) { if (!self->Cancelled()) self->OnMenu(kMiBack + UINT(id - 1)); },
                     [self] { if (!self->Cancelled()) self->RefreshPill(); });
}

// Windows' own colour dialog, in the app's colours. Cancel leaves the background as it was.
void ZoomView::ChooseBackColor() {
    if (g_colorDlg) return;
    HMODULE dll = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);   // only when somebody asks for it
    auto choose = dll ? reinterpret_cast<decltype(&ChooseColorW)>(GetProcAddress(dll, "ChooseColorW")) : nullptr;
    if (!choose) { Note(L"The colour dialog is not available"); return; }
    auto self = std::static_pointer_cast<ZoomView>(shared_from_this());   // the preview may close while the dialog is open
    static ui::NativeDialogLook look;
    static COLORREF own[16] = {};
    const uint32_t was = Back(host).custom;
    CHOOSECOLORW cc{sizeof cc};
    cc.hwndOwner = host.Window();
    cc.rgbResult = RGB(was >> 16 & 255, was >> 8 & 255, was & 255);
    cc.lpCustColors = own;
    cc.Flags = CC_RGBINIT | CC_FULLOPEN | CC_ENABLEHOOK;
    cc.lpfnHook = [](HWND h, UINT msg, WPARAM w, LPARAM) -> UINT_PTR {
        if (msg == WM_INITDIALOG) {
            g_colorDlg = h;
            SetWindowTextW(h, L"Background colour");
            look.Apply(h);
            RECT o{}, r{};
            if (GetWindowRect(GetWindow(h, GW_OWNER), &o) && GetWindowRect(h, &r)) {
                MONITORINFO mi{sizeof mi};
                GetMonitorInfoW(MonitorFromRect(&o, MONITOR_DEFAULTTONEAREST), &mi);
                const LONG cw = r.right - r.left, ch = r.bottom - r.top;
                SetWindowPos(h, nullptr, std::clamp((o.left + o.right - cw) / 2, mi.rcWork.left, std::max(mi.rcWork.left, mi.rcWork.right - cw)),
                             std::clamp((o.top + o.bottom - ch) / 2, mi.rcWork.top, std::max(mi.rcWork.top, mi.rcWork.bottom - ch)), 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            }
            wchar_t t[16]{};   // tests: "ok" / "cancel" press the real dialog's buttons
            if (GetEnvironmentVariableW(L"PLUTO_TEST_COLOR_DIALOG", t, 16)) PostMessageW(h, WM_COMMAND, !wcscmp(t, L"ok") ? IDOK : IDCANCEL, 0);
            return TRUE;
        }
        if (msg == WM_NCDESTROY) g_colorDlg = nullptr;
        return UINT_PTR(look.Colors(msg, w));
    };
    const bool ok = choose(&cc);
    g_colorDlg = nullptr;
    FreeLibrary(dll);
    if (!ok || self->Cancelled()) return;
    Backdrop& b = Back(host);
    b.kind = BackKind::Custom;
    b.custom = uint32_t(GetRValue(cc.rgbResult)) << 16 | uint32_t(GetGValue(cc.rgbResult)) << 8 | GetBValue(cc.rgbResult);
    Note(L"Background: " + ui::HexColor(b.custom));
    host.Invalidate();
    RefreshPill();
}

void ZoomView::FillBackgrounds(Menu& m) {
    for (const auto& e : kBacks) m.Radio(kMiBack + UINT(e.kind), e.name, e.kind == Back(host).kind);
}

// Drawn in content space (under the view transform) so it zooms and rotates with the image;
// the brush is scaled back so squares stay 8 DIPs on screen.
void ZoomView::DrawChecker(ID2D1DeviceContext* dc, double kd) {
    const Theme& th = host.GetTheme();
    if (!checker_ || checkerDark_ != th.dark) {
        checker_.Reset();
        checkerDark_ = th.dark;
        // Subtle: a few levels either side of the window background (0x1B1B1D / 0xF6F6F7).
        uint32_t a = th.dark ? 0xFF262629 : 0xFFFFFFFF, b = th.dark ? 0xFF2E2E32 : 0xFFEDEDF0;
        uint32_t px[4] = {a, b, b, a};
        ComPtr<ID2D1Bitmap> bmp;
        auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(2, 2), px, 8, props, &bmp))) return;
        auto bp = D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                              D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        if (FAILED(static_cast<ID2D1RenderTarget*>(dc)->CreateBitmapBrush(bmp.Get(), bp, &checker_))) return;
    }
    float sq = float(8.0 / std::max(kd, 1e-6));
    checker_->SetTransform(D2D1::Matrix3x2F::Scale(sq, sq));
    dc->FillRectangle(D2D1::RectF(0, 0, (float)natW_, (float)natH_), checker_.Get());
}

D2D1_INTERPOLATION_MODE ZoomView::PickInterpolation(double k) {
    if (std::abs(k - 1.0) < 1e-3) return D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;   // 1:1, pixel exact
    // HIGH_QUALITY_CUBIC downscales in several passes through intermediate textures, and the driver keeps their
    // memory after the preview closes (~10-14 MB committed after one photo, PLUTO_MEMDUMP). Down to 50% a single
    // cubic pass looks the same, and the decoded bitmap is display-sized, so that's the common case (fit window).
    if (k < 0.5) return D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
    if (k < 1.0) return D2D1_INTERPOLATION_MODE_CUBIC;
    if (k <= 4.0) return D2D1_INTERPOLATION_MODE_LINEAR;
    return D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;   // pixel peeping
}

void ZoomView::OnResize(const RECT& contentPx) {
    (void)contentPx;
    host.Invalidate();   // Render picks up the new size; fit mode refits, zoomed mode keeps the zoom
}

void ZoomView::SetFit(double animMs) {
    StartAnim(animMs);
    fit_ = true;
    dragging_ = false;
    host.Invalidate();
    UpdateStatus();
    OnViewChanged();
}

void ZoomView::ZoomAt(D2D1_POINT_2F pt, double z, double animMs) {
    if (!HasNaturalSize()) return;
    double vw, vh;
    ViewSizeDip(vw, vh);
    vw_ = vw; vh_ = vh;
    double s = host.Scale(), fz = FitZoom();
    if (fit_) { zoom_ = fz; cx_ = RotW() / 2; cy_ = RotH() / 2; }
    z = std::clamp(z, std::min(1.0, fz), std::max(kMaxZoom, fz));
    if (std::abs(z - 1.0) < 0.03) z = 1.0;   // wheel steps snap onto 100%
    if (fz > 1 ? std::abs(z - fz) < 1e-3 * fz : z <= fz * 1.0001) { if (!fit_) SetFit(animMs); return; }
    if (!fit_ && std::abs(z - zoom_) < 1e-9) return;
    StartAnim(animMs);
    double kdOld = zoom_ / s;
    double px = (pt.x - vw_ / 2) / kdOld + cx_, py = (pt.y - vh_ / 2) / kdOld + cy_;
    zoom_ = z;
    fit_ = false;
    double kdNew = zoom_ / s;
    cx_ = px - (pt.x - vw_ / 2) / kdNew;
    cy_ = py - (pt.y - vh_ / 2) / kdNew;
    Clamp();
    host.Invalidate();
    UpdateStatus();
    OnViewChanged();
}

void ZoomView::StepZoom(int dir) {
    double z = CurrentZoom(), fz = FitZoom(), next = z;
    if (dir > 0) {
        next = kMaxZoom;
        for (double st : kSteps) if (st > z * 1.01) { next = st; break; }
    } else {
        const double least = std::min(1.0, fz);
        next = least;
        for (double st : kSteps) if (st < z / 1.01) next = st;
        next = std::max(next, least);
    }
    ZoomAt(ViewCenter(), next, kAnimStepMs);
}

void ZoomView::ToggleFitActual(D2D1_POINT_2F pt) {
    dragging_ = false;
    double fz = FitZoom();
    if (fit_) ZoomAt(pt, fz >= 0.999 ? fz * 2.0 : 1.0, kAnimToggleMs);   // already 100% in fit: go to 200%
    else SetFit(kAnimToggleMs);
}

void ZoomView::Rotate(bool cw) {
    if (!HasNaturalSize()) return;
    // The image point at the view centre stays there (target and on-screen mapping alike).
    double ow = RotW(), oh = RotH();
    auto turn = [&](double x, double y, double& nx, double& ny) {
        if (cw) { nx = oh - y; ny = x; }
        else { nx = y; ny = ow - x; }
    };
    double ncx, ncy;
    turn(cx_, cy_, ncx, ncy);
    double s = host.Scale();
    bool had = haveDisplay_;
    double dkd = dz_ / s, dcx = 0, dcy = 0;
    if (had) turn((vw_ / 2 - dox_) / dkd, (vh_ / 2 - doy_) / dkd, dcx, dcy);
    cx_ = ncx; cy_ = ncy;
    rot_ = (rot_ + (cw ? 1 : 3)) % 4;
    if (had) {
        StartAnim(kAnimRotateMs, cw ? -90.f : 90.f);
        a0x_ = vw_ / 2 - dcx * dkd;
        a0y_ = vh_ / 2 - dcy * dkd;
    }
    // Let the host re-fit the window to the rotated shape (it ignores this if the user sized it).
    host.SetContentSize((int)RotW(), (int)RotH());
    if (!fit_) Clamp();
    host.Invalidate();
    UpdateStatus();
    OnViewChanged();
    textDone_ = false;   // read again the way it is shown now
    words_.clear();
    selA_ = selB_ = -1;
    if (textOn_) ReadTextNow();
}

bool ZoomView::OnKey(UINT vk, bool ctrl, bool shift) {
    if (!HasNaturalSize()) return false;
    // Named, user-rebindable actions (core/keymap.h). Shift+R must be tested before R so a user
    // binding that only differs by Shift picks the right one.
    if (textOn_ && vk == VK_ESCAPE && !ctrl && !shift) { ToggleText(); return true; }
    if (pickOn_ && vk == VK_ESCAPE && !ctrl && !shift) { TogglePicker(); return true; }
    if (keys::Is(L"image.pick", vk, ctrl, shift)) { if (pickOn_ || CanPick()) TogglePicker(); return true; }
    if (textOn_ && textDone_ && !words_.empty()) {
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectWords(0, int(words_.size()) - 1); return true; }
        if (keys::Is(L"image.copy", vk, ctrl, shift)) { CopyText(!HasSelection()); return true; }
    }
    if (keys::Is(L"image.background", vk, ctrl, shift)) {
        if (SeeThrough()) PickBackground();
        else Note(L"This picture has no transparent parts");
        return true;
    }
    if (keys::Is(L"image.text", vk, ctrl, shift)) { if (CanReadText()) ToggleText(); return true; }
    if (keys::Is(L"image.copy", vk, ctrl, shift)) { CopyImage(); return true; }
    if (keys::Is(L"zoom_in", vk, ctrl, shift)) { StepZoom(+1); return true; }
    if (keys::Is(L"zoom_out", vk, ctrl, shift)) { StepZoom(-1); return true; }
    if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { if (!fit_) SetFit(kAnimToggleMs); return true; }
    if (keys::Is(L"zoom_100", vk, ctrl, shift)) { ZoomAt(ViewCenter(), 1.0, kAnimToggleMs); return true; }
    if (keys::Is(L"image.rotate_left", vk, ctrl, shift)) { Rotate(false); return true; }
    if (keys::Is(L"image.rotate_right", vk, ctrl, shift)) { Rotate(true); return true; }
    if (HasAnimation() && keys::Is(L"image.play_pause", vk, ctrl, shift)) { ToggleAnimation(); RefreshPill(); return true; }
    if (HasAnimation() && keys::Is(L"image.next_frame", vk, ctrl, shift)) { StepAnimation(1); RefreshPill(); return true; }
    if (HasAnimation() && keys::Is(L"image.prev_frame", vk, ctrl, shift)) { StepAnimation(-1); RefreshPill(); return true; }
    return false;
}

bool ZoomView::OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    if (!HasNaturalSize()) return false;
    if (pickOn_ && PickMouse(msg, pt, wp)) return true;
    if (textOn_ && textDone_ && TextMouse(msg, pt, wp)) return true;
    switch (msg) {
    case WM_MOUSEWHEEL: {
        double notches = GET_WHEEL_DELTA_WPARAM(wp) / 120.0;
        ZoomAt(pt, CurrentZoom() * std::pow(kWheelStep, notches), kAnimWheelMs);
        return true;
    }
    case WM_MOUSEHWHEEL:
        if (CanPan()) {
            StopAnim();
            cx_ += GET_WHEEL_DELTA_WPARAM(wp) / (zoom_ / host.Scale()) * 0.5;
            Clamp();
            host.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN:
        if (CanPan()) {
            StopAnim();   // grab the image where it is going
            dragging_ = true;
            dragStart_ = pt;
            dragCx_ = cx_;
            dragCy_ = cy_;
        }
        return true;
    case WM_MOUSEMOVE:
        if (dragging_) {
            if (!(wp & MK_LBUTTON)) { dragging_ = false; return true; }
            double kd = zoom_ / host.Scale();
            cx_ = dragCx_ - (pt.x - dragStart_.x) / kd;
            cy_ = dragCy_ - (pt.y - dragStart_.y) / kd;
            Clamp();
            host.Invalidate();
            return true;
        }
        return false;
    case WM_LBUTTONUP:
        dragging_ = false;
        return true;
    case WM_LBUTTONDBLCLK:
        ToggleFitActual(pt);
        return true;   // handled: the host must not toggle fullscreen
    case WM_RBUTTONDOWN:
        dragging_ = false;   // a right-click mid-drag ends the drag; the host shows the menu on button-up
        return false;
    }
    return false;   // WM_RBUTTONUP etc.: the host opens the context menu
}

HCURSOR ZoomView::CursorAt(D2D1_POINT_2F pt) {
    static HCURSOR hand = LoadCursor(nullptr, IDC_HAND);
    static HCURSOR beam = LoadCursor(nullptr, IDC_IBEAM);
    if (pickOn_) { static HCURSOR cross = LoadCursor(nullptr, IDC_CROSS); return cross; }
    if (selecting_ || (textOn_ && textDone_ && WordAt(pt, false) >= 0)) return beam;
    static HCURSOR move = LoadCursor(nullptr, IDC_SIZEALL);
    if (dragging_) return move;
    return CanPan() ? hand : nullptr;
}

void ZoomView::OnDeviceLost() {
    checker_.Reset();
    textMask_.Reset();
    textBrush_.Reset();
    DropDeviceResources();
}

void ZoomView::Close() {
    if (g_colorDlg) PostMessageW(g_colorDlg, WM_COMMAND, IDCANCEL, 0);
    pill_.ov.reset();   // destroys the overlay window right away
    std::fill(std::begin(pill_.access), std::end(pill_.access), nullptr);
    textOn_ = false;
    pickOn_ = pickHave_ = false;
    pickSrc_.Reset();
    std::vector<OcrWord>().swap(words_);
}

void ZoomView::PixelsChanged() {
    textOn_ = textDone_ = false;
    words_.clear();
    selA_ = selB_ = -1;
    pickOn_ = pickHave_ = false;
    pickSrc_.Reset();
    if (pill_.ov) pill_.ov->Invalidate();
}

// ---------------------------------------------------------------- colour picker
void ZoomView::TogglePicker() {
    pickOn_ = !pickOn_;
    if (pickOn_ && textOn_) ToggleText();
    pickHave_ = false;
    if (!pickOn_) { host.Invalidate(); return; }
    if (pickSrc_) { Note(L"Click to copy a colour (Shift+click: rgb), Esc to stop"); host.Invalidate(); return; }
    if (pickLoading_) return;
    auto source = TextSource();
    if (!source) { pickOn_ = false; return; }
    struct Res { ComPtr<IWICBitmapSource> src; UINT w = 0, h = 0; };
    auto r = std::make_shared<Res>();
    auto self = std::static_pointer_cast<ZoomView>(shared_from_this());
    pickLoading_ = true;
    Note(L"Reading the picture\u2026");
    Async([self, r, source] {
              ComPtr<IWICBitmap> b = source();
              if (!b || self->Cancelled()) return;
              ComPtr<IWICFormatConverter> cv;
              if (FAILED(self->host.WIC()->CreateFormatConverter(&cv)) ||
                  FAILED(cv->Initialize(b.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                  return;
              // Converting a whole in-memory bitmap once keeps every later sample a plain memory read.
              ComPtr<IWICBitmap> flat;
              if (FAILED(self->host.WIC()->CreateBitmapFromSource(cv.Get(), WICBitmapCacheOnLoad, &flat))) return;
              flat->GetSize(&r->w, &r->h);
              r->src = flat;
          },
          [this, r] {
              pickLoading_ = false;
              if (!r->src) { pickOn_ = false; Note(L"The colours could not be read"); host.Invalidate(); return; }
              pickSrc_ = r->src; pickW_ = r->w; pickH_ = r->h;
              if (pickOn_) {
                  Note(L"Click to copy a colour (Shift+click: rgb), Esc to stop");
                  host.Invalidate();
              }
          });
}

// The pixel under pt: view -> rotated natural -> natural -> the source bitmap (which may be smaller than natural).
bool ZoomView::SamplePick(D2D1_POINT_2F pt) {
    if (!pickSrc_ || dz_ <= 0 || pickW_ == 0 || pickH_ == 0) return false;
    double kd = dz_ / host.Scale();
    double rx = (pt.x - dox_) / kd, ry = (pt.y - doy_) / kd, nx = rx, ny = ry;
    switch (rot_ & 3) {   // undo the view's quarter turns (clockwise)
    case 1: nx = ry; ny = natH_ - rx; break;
    case 2: nx = natW_ - rx; ny = natH_ - ry; break;
    case 3: nx = natW_ - ry; ny = rx; break;
    }
    if (nx < 0 || ny < 0 || nx >= natW_ || ny >= natH_) return false;
    int x = std::clamp(int(nx * pickW_ / natW_), 0, int(pickW_) - 1), y = std::clamp(int(ny * pickH_ / natH_), 0, int(pickH_) - 1);
    for (int dy = -4; dy <= 4; ++dy)
        for (int dx = -4; dx <= 4; ++dx) {
            int sx = std::clamp(x + dx, 0, int(pickW_) - 1), sy = std::clamp(y + dy, 0, int(pickH_) - 1);
            WICRect rc{sx, sy, 1, 1};
            uint32_t v = 0;
            if (FAILED(pickSrc_->CopyPixels(&rc, 4, 4, (BYTE*)&v))) return false;
            pickPx_[(dy + 4) * 9 + dx + 4] = v;
        }
    pickX_ = x; pickY_ = y;
    return true;
}

bool ZoomView::PickMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEMOVE:
        if (dragging_) return false;   // panning while picking still works
        pickPt_ = pt;
        pickHave_ = SamplePick(pt);
        host.Invalidate();
        return false;
    case WM_LBUTTONUP:
        if (dragging_) return false;
        [[fallthrough]];
    case WM_LBUTTONDOWN: {
        if (msg == WM_LBUTTONDOWN) return false;   // a press may start a pan; the colour is taken on release
        pickPt_ = pt;
        if (!(pickHave_ = SamplePick(pt))) return false;
        uint32_t c = pickPx_[40];
        int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, a = (c >> 24) & 255;
        std::wstring text = (wp & MK_SHIFT) ? (a < 255 ? Format(L"rgba(%d, %d, %d, %.2f)", r, g, b, a / 255.0) : Format(L"rgb(%d, %d, %d)", r, g, b))
                                            : Format(L"#%02X%02X%02X", r, g, b);
        bool ok = PutClipText(host.Window(), text);
        Log(L"image: picked %s at %d,%d", text.c_str(), pickX_, pickY_);
        Note(ok ? L"Copied " + text : L"Copy failed");
        host.Invalidate();
        return true;
    }
    case WM_MOUSELEAVE:
        pickHave_ = false;
        host.Invalidate();
        return false;
    }
    return false;
}

// Loupe (9 x 9 pixels, nearest neighbour) + swatch + values, beside the pointer and kept inside the view.
void ZoomView::DrawPicker(ID2D1DeviceContext* dc) {
    if (!pickHave_) return;
    const Theme& th = host.GetTheme();
    ui::Painter p(dc, th, host.DWrite());
    constexpr float cell = 9, loupe = cell * 9, pad = ui::Tok::S2, textW = 132, H = loupe + 2 * pad;
    float W = loupe + textW + 3 * pad;
    float x = pickPt_.x + 18, y = pickPt_.y + 18;
    if (x + W > vw_) x = pickPt_.x - 18 - W;
    if (y + H > vh_) y = pickPt_.y - 18 - H;
    x = std::max(0.f, x); y = std::max(0.f, y);
    D2D1_RECT_F card = D2D1::RectF(x, y, x + W, y + H);
    dc->FillRoundedRectangle(D2D1::RoundedRect(card, ui::Tok::Radius, ui::Tok::Radius), p.Brush(th.flyout));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(card, ui::Tok::Radius, ui::Tok::Radius), p.Brush(th.flyoutStroke), 1.f);
    float lx = x + pad, ly = y + pad;
    for (int i = 0; i < 81; ++i) {
        uint32_t c = pickPx_[i];
        float a = ((c >> 24) & 255) / 255.f;
        D2D1_COLOR_F col = D2D1::ColorF(((c >> 16) & 255) / 255.f * a + (1 - a) * 0.5f, ((c >> 8) & 255) / 255.f * a + (1 - a) * 0.5f,
                                        (c & 255) / 255.f * a + (1 - a) * 0.5f);
        float cx = lx + (i % 9) * cell, cy = ly + (i / 9) * cell;
        dc->FillRectangle(D2D1::RectF(cx, cy, cx + cell, cy + cell), p.Brush(col));
    }
    dc->DrawRectangle(D2D1::RectF(lx + 4 * cell, ly + 4 * cell, lx + 5 * cell, ly + 5 * cell), p.Brush(th.text), 1.5f);
    uint32_t c = pickPx_[40];
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, a = (c >> 24) & 255;
    float tx = lx + loupe + pad;
    D2D1_RECT_F sw = D2D1::RectF(tx, ly, tx + textW, ly + 22);
    dc->FillRoundedRectangle(D2D1::RoundedRect(sw, ui::Tok::RadiusSm, ui::Tok::RadiusSm), p.Brush(D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f)));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(sw, ui::Tok::RadiusSm, ui::Tok::RadiusSm), p.Brush(th.border), 1.f);
    p.Text(Format(L"#%02X%02X%02X", r, g, b), D2D1::RectF(tx, ly + 28, tx + textW, ly + 46), ui::Tok::Body, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Text(a < 255 ? Format(L"%d, %d, %d  \u00B7  %d%%", r, g, b, a * 100 / 255) : Format(L"RGB %d, %d, %d", r, g, b),
           D2D1::RectF(tx, ly + 48, tx + textW, ly + 64), ui::Tok::Caption, th.textDim);
    p.Text(Format(L"x %d  y %d", pickX_, pickY_), D2D1::RectF(tx, ly + 64, tx + textW, ly + 80), ui::Tok::Caption, th.textDim);
}

// ---------------------------------------------------------------- text in the image
void ZoomView::ToggleText() {
    textOn_ = !textOn_;
    selA_ = selB_ = -1;
    selecting_ = false;
    if (textOn_) { if (textDone_ && textRot_ == rot_) Note(L"Drag over the text to select it"); else ReadTextNow(); }
    host.Invalidate();
    if (pill_.ov) pill_.ov->Invalidate();
}

void ZoomView::ReadTextNow() {
    if (textBusy_) return;
    auto source = TextSource();
    if (!source) return;
    struct Res { std::vector<OcrWord> words; std::wstring err; bool ok = false; };
    auto r = std::make_shared<Res>();
    auto self = std::static_pointer_cast<ZoomView>(shared_from_this());
    int rot = rot_;
    double w = RotW(), h = RotH();
    textBusy_ = true;
    Note(L"Reading text\u2026");
    Async([self, r, source, rot, w, h] {
              ComPtr<IWICBitmap> b = source();
              if (!b || self->Cancelled()) { r->err = L"Text could not be read"; return; }
              r->ok = ReadText(self->host.WIC(), b.Get(), rot, w, h, [self] { return self->Cancelled(); }, r->words, r->err);
          },
          [this, r, rot] {
              textBusy_ = false;
              if (rot != rot_) { if (textOn_ || copyAllWhenRead_) ReadTextNow(); return; }   // turned meanwhile
              textRot_ = rot;
              textDone_ = r->ok;
              words_ = std::move(r->words);
              tilt_ = words_.empty() || std::abs(words_[0].tilt) < 0.1f ? 0.f : words_[0].tilt;
              if (tilt_ != 0) {   // the boxes straight again: lines run level in them, and everything is drawn and hit with one turn
                  const auto back = D2D1::Matrix3x2F::Rotation(-tilt_, D2D1::Point2F(float(RotW() / 2), float(RotH() / 2)));
                  for (auto& o : words_) {
                      const D2D1_POINT_2F was{(o.box.left + o.box.right) / 2, (o.box.top + o.box.bottom) / 2}, now = back.TransformPoint(was);
                      const float dx = now.x - was.x, dy = now.y - was.y;
                      o.box = D2D1::RectF(o.box.left + dx, o.box.top + dy, o.box.right + dx, o.box.bottom + dy);
                  }
              }
              textMask_.Reset();
              selA_ = selB_ = -1;
              bool copy = copyAllWhenRead_;
              copyAllWhenRead_ = false;
              if (!r->ok) { textOn_ = false; Note(r->err); }
              else if (words_.empty()) { textOn_ = false; Note(L"No text found"); }
              else if (copy) CopyText(true);
              else Note(Format(L"%zu word%s: drag to select, %s copies", words_.size(), words_.size() == 1 ? L"" : L"s", std::wstring(keys::First(L"image.copy")).c_str()));
              host.Invalidate();
              if (pill_.ov) pill_.ov->Invalidate();
          });
}

D2D1::Matrix3x2F ZoomView::TiltAbout(float left, float top, double kd) const {
    if (tilt_ == 0) return D2D1::Matrix3x2F::Identity();
    return D2D1::Matrix3x2F::Rotation(tilt_, D2D1::Point2F(left + float(RotW() * kd / 2), top + float(RotH() * kd / 2)));
}

D2D1_RECT_F ZoomView::WordRect(int i, float pad) const {
    const double s = host.Scale(), kd = dz_ / s, left = std::round(dox_ * s) / s, top = std::round(doy_ * s) / s;
    const D2D1_RECT_F& w = words_[size_t(i)].box;
    return D2D1::RectF(float(left + w.left * kd) - pad, float(top + w.top * kd) - pad, float(left + w.right * kd) + pad, float(top + w.bottom * kd) + pad);
}

// What was found: the picture goes dark, the words keep their own pixels inside a neutral outline. What is selected: the
// accent colour, and only that. A contrast theme uses its own colours and wider lines.
void ZoomView::DrawText(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m, double kd, const D2D1_RECT_F& image) {
    if (!textBrush_) dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &textBrush_);
    if (!textBrush_ || words_.empty()) return;
    const Theme& th = host.GetTheme();
    const bool hc = th.highContrast;
    constexpr float pad = 2;
    const int n = int(words_.size());
    if (!textMask_ || textMaskKd_ != kd) {   // the union of the words, measured from the picture's corner
        textMask_.Reset();
        std::vector<ComPtr<ID2D1Geometry>> all;
        std::vector<ID2D1Geometry*> raw;
        for (int i = 0; i < n; ++i) {
            D2D1_RECT_F r = WordRect(i, pad);
            ComPtr<ID2D1RoundedRectangleGeometry> g;
            if (FAILED(host.D2DFactory()->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(r.left - image.left, r.top - image.top, r.right - image.left, r.bottom - image.top), 2, 2), &g))) continue;
            all.push_back(g);
            raw.push_back(g.Get());
        }
        host.D2DFactory()->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, raw.data(), UINT32(raw.size()), &textMask_);
        textMaskKd_ = kd;
    }
    const D2D1::Matrix3x2F at = TiltAbout(0, 0, kd) * D2D1::Matrix3x2F::Translation(image.left, image.top);
    ComPtr<ID2D1Layer> layer;
    textBrush_->SetColor(hc ? D2D1::ColorF(th.bg.r, th.bg.g, th.bg.b, 0.7f) : D2D1::ColorF(0, 0, 0, 0.55f));
    dc->FillRectangle(image, textBrush_.Get());
    if (textMask_ && SUCCEEDED(dc->CreateLayer(&layer))) {
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), textMask_.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, at), layer.Get());
        dc->SetTransform(m);
        if (ContentHasAlpha()) DrawBackground(dc, kd, &image);
        DrawContent(dc, m);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PopLayer();
    }
    const int a = std::min(selA_, selB_), b = std::max(selA_, selB_);
    dc->SetTransform(TiltAbout(image.left, image.top, kd));
    for (int i = 0; i < n; ++i) {
        if (selA_ >= 0 && i >= a && i <= b) continue;
        D2D1_RECT_F r = WordRect(i, pad);
        if (tilt_ == 0 && (r.right < 0 || r.bottom < 0 || r.left > vw_ || r.top > vh_)) continue;
        textBrush_->SetColor(hc ? th.text : D2D1::ColorF(1, 1, 1, 0.7f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 2, 2), textBrush_.Get(), hc ? 2.f : 1.f);
    }
    for (int i = a; selA_ >= 0 && i <= b;) {   // a selection runs through the gaps of a line
        D2D1_RECT_F r = WordRect(i, pad);
        float tall = r.bottom - r.top;
        int j = i + 1;
        for (; j <= b && words_[size_t(j)].line == words_[size_t(i)].line; ++j) {
            D2D1_RECT_F w = WordRect(j, pad);
            D2D1_RECT_F u = D2D1::RectF(std::min(r.left, w.left), std::min(r.top, w.top), std::max(r.right, w.right), std::max(r.bottom, w.bottom));
            tall = std::max(tall, w.bottom - w.top);
            if (u.bottom - u.top > tall * 1.6f) break;   // a crooked line: in steps, not one tall box
            r = u;
        }
        textBrush_->SetColor(D2D1::ColorF(th.accent.r, th.accent.g, th.accent.b, 0.3f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 2, 2), textBrush_.Get());
        textBrush_->SetColor(D2D1::ColorF(th.accent.r, th.accent.g, th.accent.b));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 2, 2), textBrush_.Get(), hc ? 3.f : 2.f);
        i = j;
    }
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

// The word under the pointer; nearest: else the closest one (line first), for a drag.
int ZoomView::WordAt(D2D1_POINT_2F pt, bool nearest) const {
    if (words_.empty() || dz_ <= 0) return -1;
    constexpr double slop = 3;
    if (tilt_ != 0) {
        const double s = host.Scale();
        D2D1::Matrix3x2F back = TiltAbout(float(std::round(dox_ * s) / s), float(std::round(doy_ * s) / s), dz_ / s);
        if (back.Invert()) pt = back.TransformPoint(pt);
    }
    const float x = pt.x, y = pt.y;
    int best = -1;
    double bd = 1e30;
    for (int i = 0; i < int(words_.size()); ++i) {
        const D2D1_RECT_F w = WordRect(i);
        double dx = x < w.left ? w.left - x : x > w.right ? x - w.right : 0, dy = y < w.top ? w.top - y : y > w.bottom ? y - w.bottom : 0;
        if (dx <= slop && dy <= slop) return i;
        double d = dy * 4 + dx;
        if (d < bd) { bd = d; best = i; }
    }
    return nearest ? best : -1;
}

void ZoomView::SelectWords(int a, int b) {
    selA_ = a;
    selB_ = b;
    host.Invalidate();
}

void ZoomView::CopyText(bool all) {
    if (all && !textDone_) {   // read first
        copyAllWhenRead_ = true;
        ReadTextNow();
        return;
    }
    if (words_.empty()) return;
    size_t a = 0, b = words_.size() - 1;
    if (!all) {
        if (selA_ < 0) return;
        a = size_t(std::min(selA_, selB_));
        b = size_t(std::max(selA_, selB_));
    }
    bool ok = PutClipText(host.Window(), OcrText(words_, a, b));
    Note(ok ? Format(L"%zu word%s copied", b - a + 1, b == a ? L"" : L"s") : L"Copy failed");
}

// Drags that start on a word select; everything else pans and zooms as usual.
bool ZoomView::TextMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_LBUTTONDOWN: {
        int i = WordAt(pt, false);
        if (i < 0) {
            if (HasSelection()) SelectWords(-1, -1);
            return false;
        }
        selecting_ = true;
        SelectWords((wp & MK_SHIFT) && selA_ >= 0 ? selA_ : i, i);
        return true;
    }
    case WM_MOUSEMOVE:
        if (!selecting_) return false;
        if (!(wp & MK_LBUTTON)) { selecting_ = false; return true; }
        if (int i = WordAt(pt, true); i >= 0 && i != selB_) SelectWords(selA_, i);
        return true;
    case WM_LBUTTONUP:
        if (!selecting_) return false;
        selecting_ = false;
        return true;
    case WM_LBUTTONDBLCLK: {   // the whole line
        int i = WordAt(pt, false);
        if (i < 0) return false;
        int a = i, b = i;
        while (a > 0 && words_[size_t(a) - 1].line == words_[size_t(i)].line) --a;
        while (b + 1 < int(words_.size()) && words_[size_t(b) + 1].line == words_[size_t(i)].line) ++b;
        SelectWords(a, b);
        return true;
    }
    }
    return false;
}

// ---------------------------------------------------------------- context menu
void ZoomView::BuildMenu(Menu& m) {
    if (!HasNaturalSize()) return;
    if (textOn_ && HasSelection()) m.Add(kMiCopySel, L"Copy selected text", m.Shortcut(L"image.copy"));
    m.Add(kMiCopy, L"Copy image", textOn_ ? std::wstring() : std::wstring(m.Shortcut(L"image.copy")));
    if (CanReadText()) {
        m.Add(kMiText, L"Select text in image", keys::First(L"image.text"), true, textOn_);
        m.Add(kMiCopyAll, L"Copy all text", textOn_ && !HasSelection() ? m.Shortcut(L"image.copy") : L"");
    }
    if (pickOn_ || CanPick()) m.Add(kMiPick, L"Pick a colour", keys::First(L"image.pick"), true, pickOn_);
    if (SeeThrough()) FillBackgrounds(m.Sub(L"Background"));
    m.Separator();
    double z = CurrentZoom(), fz = FitZoom();
    auto& view = m.Sub(L"Zoom and rotate");
    view.Add(kMiZoomIn, L"Zoom in", keys::First(L"zoom_in"), z < kMaxZoom - 1e-6);
    view.Add(kMiZoomOut, L"Zoom out", keys::First(L"zoom_out"), z > fz * 1.0001);
    view.Add(kMiFit, L"Zoom to fit", keys::First(L"zoom_fit"), true, fit_);
    view.Add(kMiActual, L"Actual size (100%)", keys::First(L"zoom_100"), true, std::abs(z - 1.0) < 1e-6);
    view.Separator();
    view.Add(kMiRotL, L"Rotate left", keys::First(L"image.rotate_left"));
    view.Add(kMiRotR, L"Rotate right", keys::First(L"image.rotate_right"));
    if (HasAnimation()) {
        m.Separator();
        m.Add(kMiPlay, AnimationPaused() ? L"Play animation" : L"Pause animation", keys::First(L"image.play_pause"));
        m.Add(kMiNextFrame, L"Next frame", keys::First(L"image.next_frame"));
        m.Add(kMiPrevFrame, L"Previous frame", keys::First(L"image.prev_frame"));
    }
    AddMenuItems(m);
}

void ZoomView::OnMenu(UINT id) {
    switch (id) {
    case kMiCopy: CopyImage(); return;
    case kMiBack + UINT(BackKind::Custom): ChooseBackColor(); return;
    case kMiBack: case kMiBack + 1: case kMiBack + 2: case kMiBack + 3:
        Back(host).kind = BackKind(id - kMiBack);
        host.Invalidate();
        RefreshPill();
        return;
    case kMiText: ToggleText(); return;
    case kMiPick: TogglePicker(); return;
    case kMiCopySel: CopyText(false); return;
    case kMiCopyAll: CopyText(true); return;
    case kMiZoomIn: StepZoom(+1); return;
    case kMiZoomOut: StepZoom(-1); return;
    case kMiFit: if (!fit_) SetFit(kAnimToggleMs); return;
    case kMiActual: ZoomAt(ViewCenter(), 1.0, kAnimToggleMs); return;
    case kMiRotL: Rotate(false); return;
    case kMiRotR: Rotate(true); return;
    case kMiPlay: if (HasAnimation()) { ToggleAnimation(); RefreshPill(); } return;
    case kMiNextFrame: case kMiPrevFrame: if (HasAnimation()) { StepAnimation(id == kMiNextFrame ? 1 : -1); RefreshPill(); } return;
    }
    if (id >= kMenuSubBase) OnSubMenu(id);
}

// ---------------------------------------------------------------- zoom pill
void ZoomView::EnsurePill() {
    if (pill_.ov) return;
    pill_.ov = host.CreateOverlay();
    if (!pill_.ov) return;
    pill_.ov->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderPill(rt, sz); };
    pill_.ov->onMouse = [this](UINT msg, D2D1_POINT_2F pt, WPARAM wp) { return PillMouse(msg, pt, wp); };
    pill_.ov->onAccess = [this] {
        if (pill_.access[0]) return;
        static constexpr const wchar_t* names[kPbCount] = {L"Play animation", L"Zoom out", L"Zoom to fit or actual size", L"Zoom in", L"Rotate right",
                                                           L"Background", L"Select text in image"};
        for (int i = 0; i < kPbCount; ++i)
            pill_.access[i] = ui::CreateAccessibleButton(pill_.ov->Hwnd(), names[i], i + 1, i == kPbPlay || i == kPbText ? ui::AccessibleRole::Toggle : ui::AccessibleRole::Button);
        pill_.ov->Invalidate();
    };
    pill_.ov->onControl = [this](int id, int) {
        if (ui::Flyout::IsOpen()) ui::Flyout::RouteKey(VK_RETURN);   // Enter or Space picks in the list, the focus stays here
        else PillClick(id - 1);
    };
    PlacePill();
}

// Layout (left to right, ui::Row + Tok): [play][3 / 24] | [-][100%][+] | [rotate][background][text]
void ZoomView::PlacePill() {
    if (!pill_.ov) return;
    pill_.anim = HasAnimation();
    pill_.hasText = CanReadText();
    pill_.hasBack = SeeThrough();
    UINT idx = 0, total = 0;
    AnimationPosition(idx, total);
    pill_.digits = 1;
    for (UINT t = total; t >= 10; t /= 10) ++pill_.digits;
    float frameW = pill_.anim ? 16.f + 2 * 7.5f * pill_.digits : 0.f;   // "12 / 48" at 12 px
    auto build = [&](ui::Row& r, int* slots) {
        if (pill_.anim) { slots[0] = r.Left(Tok::Btn); slots[1] = r.Left(frameW); r.SepLeft(); }
        slots[2] = r.Left(Tok::Btn);
        slots[3] = r.Left(kPctW);
        slots[4] = r.Left(Tok::Btn);
        r.SepLeft();
        slots[5] = r.Left(Tok::Btn);
        if (pill_.hasBack) slots[7] = r.Left(Tok::Btn);
        if (pill_.hasText) slots[6] = r.Left(Tok::Btn);
    };
    int slots[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    ui::Row probe(D2D1::RectF(0, 0, 0, Tok::Btn));
    build(probe, slots);
    float w = probe.MinWidth();
    const float top = kTipBand + kShT + Tok::PillPad;
    ui::Row r(D2D1::RectF(kShL + Tok::PillPad, top, kShL + Tok::PillPad + w, top + Tok::Btn));
    build(r, slots);
    r.Layout();
    pill_.play.rect = pill_.anim ? r.Rect(slots[0]) : D2D1_RECT_F{};
    pill_.frameRect = pill_.anim ? r.Rect(slots[1]) : D2D1_RECT_F{};
    pill_.zoomOut.rect = r.Rect(slots[2]);
    pill_.zoomPct.rect = r.Rect(slots[3]);
    pill_.zoomIn.rect = r.Rect(slots[4]);
    pill_.rotate.rect = r.Rect(slots[5]);
    pill_.text.rect = pill_.hasText ? r.Rect(slots[6]) : D2D1_RECT_F{};
    pill_.text.enabled = pill_.hasText;
    pill_.back.rect = pill_.hasBack ? r.Rect(slots[7]) : D2D1_RECT_F{};
    pill_.back.enabled = pill_.hasBack;
    pill_.seps = r.Separators();
    pill_.ov->Place(ui::Anchor::BottomCenter, kShL + w + 2 * Tok::PillPad + kShR, kTipBand + kShT + Tok::PillH + kShB, Tok::S2);
    pill_.ov->Keep(pill_.anim && AnimationPaused());
    pill_.ov->Invalidate();
}

std::wstring ZoomView::PillTip(int b) const {
    auto key = [](const wchar_t* label, const wchar_t* action) {
        std::wstring k(keys::First(action));
        return k.empty() ? std::wstring(label) : std::wstring(label) + L" (" + k + L")";
    };
    switch (b) {
    case kPbPlay: return key(AnimationPaused() ? L"Play" : L"Pause", L"image.play_pause");
    case kPbOut: return key(L"Zoom out", L"zoom_out");
    case kPbPct: return fit_ ? key(L"Actual size", L"zoom_100") : key(L"Zoom to fit", L"zoom_fit");
    case kPbIn: return key(L"Zoom in", L"zoom_in");
    case kPbRotate: return key(L"Rotate right", L"image.rotate_right");
    case kPbBack: return key(L"Background", L"image.background");
    case kPbText: return key(L"Select text in image", L"image.text");
    }
    return {};
}

void ZoomView::PillClick(int b) {
    switch (b) {
    case kPbPlay: if (HasAnimation()) { ToggleAnimation(); RefreshPill(); } break;
    case kPbOut: StepZoom(-1); break;
    case kPbPct: ToggleFitActual(ViewCenter()); break;
    case kPbIn: StepZoom(+1); break;
    case kPbRotate: Rotate(true); break;
    case kPbBack: PickBackground(); break;
    case kPbText: if (CanReadText()) ToggleText(); break;
    }
}

bool ZoomView::RenderPill(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    D2D1_RECT_F panel = D2D1::RectF(kShL, kTipBand + kShT, sz.width - kShR, kTipBand + kShT + Tok::PillH);
    p.Panel(panel, Tok::Radius);

    double z = CurrentZoom(), fz = FitZoom();
    pill_.zoomOut.enabled = z > fz * 1.0001;
    pill_.zoomIn.enabled = z < kMaxZoom - 1e-6;
    pill_.play.enabled = pill_.anim;

    for (auto& s : pill_.seps) p.FillRound(s, 0, th.border);
    if (pill_.anim) {
        p.IconButton(pill_.play, AnimationPaused() ? ui::Icon::Play : ui::Icon::Pause, Tok::Icon);
        UINT idx = 0, total = 0;
        AnimationPosition(idx, total);
        p.Text(Format(L"%u / %u", idx + 1, total), pill_.frameRect, Tok::TextSm, th.textDim, 1);
    }
    p.IconButton(pill_.zoomOut, ui::Icon::ZoomOut, Tok::Icon);
    // Zoom percentage: a text button (click = fit <-> 100%).
    {
        ui::Button& b = pill_.zoomPct;
        float h = std::max(b.hoverAnim.Value(), b.pressed ? 1.f : 0.f);
        if (h > 0.01f)
            p.FillRound(b.rect, Tok::RadiusSm, ui::WithAlpha(b.pressed ? th.subtlePressed : th.subtleHover, (b.pressed ? th.subtlePressed.a : th.subtleHover.a) * h));
        std::wstring pct = Format(L"%d%%", (int)std::lround(z * 100.0));
        p.Text(pct, b.rect, Tok::Text, b.pressed ? ui::WithAlpha(th.text, 0.75f) : th.text, 1);
    }
    p.IconButton(pill_.zoomIn, ui::Icon::ZoomIn, Tok::Icon);
    p.IconButton(pill_.rotate, ui::Icon::Rotate, Tok::Icon);
    if (pill_.hasBack) {   // a small checkerboard, or the colour that is on
        p.IconButton(pill_.back, L' ', Tok::Icon);
        const float x = std::round((pill_.back.rect.left + pill_.back.rect.right) / 2) - 7, y = std::round((pill_.back.rect.top + pill_.back.rect.bottom) / 2) - 7;
        const Backdrop& b = Back(host);
        if (b.kind == BackKind::Checker) {
            for (int i = 0; i < 9; i += 2) {
                const float cx = x + 1 + (i % 3) * 4.f, cy = y + 1 + (i / 3) * 4.f;
                rt->FillRectangle(D2D1::RectF(cx, cy, cx + 4, cy + 4), p.Brush(th.text));
            }
        } else rt->FillRectangle(D2D1::RectF(x + 1, y + 1, x + 13, y + 13), p.Brush(D2D1::ColorF(BackRgb(b))));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + .5f, y + .5f, x + 13.5f, y + 13.5f), 2, 2), p.Brush(th.text), 1.f);
    }
    if (pill_.hasText) {   // text in a frame: four corners around a T
        pill_.text.toggled = textOn_;
        p.IconButton(pill_.text, L' ', Tok::Icon);
        const float cx = (pill_.text.rect.left + pill_.text.rect.right) / 2, cy = (pill_.text.rect.top + pill_.text.rect.bottom) / 2;
        auto* br = p.Brush(textOn_ ? th.accent : th.text);
        for (float u : {-1.f, 1.f})
            for (float v : {-1.f, 1.f}) {
                rt->DrawLine({cx + u * 7.5f, cy + v * 8.1f}, {cx + u * 7.5f, cy + v * 4.5f}, br, 1.2f);
                rt->DrawLine({cx + u * 8.1f, cy + v * 7.5f}, {cx + u * 4.5f, cy + v * 7.5f}, br, 1.2f);
            }
        rt->DrawLine({cx - 3.6f, cy - 3.6f}, {cx + 3.6f, cy - 3.6f}, br, 1.3f);
        rt->DrawLine({cx, cy - 3.6f}, {cx, cy + 4.2f}, br, 1.3f);
    }

    ui::Button* all[kPbCount] = {&pill_.play, &pill_.zoomOut, &pill_.zoomPct, &pill_.zoomIn, &pill_.rotate, &pill_.back, &pill_.text};
    bool anim = false;
    int hot = -1;
    for (int i = 0; i < kPbCount; ++i) {
        anim |= all[i]->hoverAnim.Running();
        if (all[i]->hover && !all[i]->pressed) hot = i;
    }
    if (pill_.access[0]) {
        const float scale = host.Scale();
        const HWND focus = GetFocus();
        for (int i = 0; i < kPbCount; ++i) {
            const D2D1_RECT_F& r = all[i]->rect;
            RECT px{LONG(r.left * scale), LONG(r.top * scale), LONG(r.right * scale), LONG(r.bottom * scale)}, now{};
            GetWindowRect(pill_.access[i], &now);
            MapWindowPoints(nullptr, pill_.ov->Hwnd(), reinterpret_cast<POINT*>(&now), 2);
            const bool show = px.right > px.left;
            if (!EqualRect(&px, &now) || show != !!(GetWindowLongW(pill_.access[i], GWL_STYLE) & WS_VISIBLE))
                SetWindowPos(pill_.access[i], nullptr, px.left, px.top, px.right - px.left, px.bottom - px.top,
                             SWP_NOZORDER | SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
            if (pill_.access[i] == focus) { p.StrokeRound(r, Tok::RadiusSm, th.text); hot = i; }
        }
        ui::SetAccessibleValue(pill_.access[kPbPlay], pill_.anim && !AnimationPaused());
        ui::SetAccessibleValue(pill_.access[kPbText], textOn_);
    }
    ui::Button* over = hot >= 0 ? all[hot] : nullptr;
    if (over != pill_.tip) { pill_.tip = over; pill_.tipSince = NowMs(); }
    if (over && !ui::Flyout::IsOpen()) {
        if (NowMs() - pill_.tipSince >= kTipDelayMs) p.Tooltip(PillTip(hot), D2D1::Point2F((over->rect.left + over->rect.right) / 2, panel.top - 4));
        else anim = true;
    }
    if (!note_.empty()) {
        if (NowMs() >= noteUntil_) UpdateStatus();   // expires the note
        else anim = true;
    }
    return anim;
}

bool ZoomView::PillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEWHEEL:
        ZoomAt(ViewCenter(), CurrentZoom() * std::pow(kWheelStep, GET_WHEEL_DELTA_WPARAM(wp) / 120.0), kAnimWheelMs);
        return true;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        return false;   // the overlay forwards it: preview context menu
    }
    ui::Button* all[kPbCount] = {&pill_.play, &pill_.zoomOut, &pill_.zoomPct, &pill_.zoomIn, &pill_.rotate, &pill_.back, &pill_.text};
    const bool there[kPbCount] = {pill_.anim, true, true, true, true, pill_.hasBack, pill_.hasText};
    int clicked = -1;
    for (int i = 0; i < kPbCount; ++i) if (there[i] && all[i]->Track(msg, pt)) clicked = i;
    if (clicked >= 0) PillClick(clicked);
    if (pill_.ov) pill_.ov->Invalidate();
    return msg != WM_MOUSELEAVE;
}

} // namespace glimpse::img
