// Pluto - Quick Edit image editor (edit.image): crop / rotate / flip / straighten, resize, annotations
// (pen, highlighter, line, arrow, rectangle, ellipse, text), redaction (black box, pixelate, blur), adjustments
// (light, colour, vibrance, hue, sharpen, blur, black & white + tint, auto levels), background / padding for social
// posts, save options (quality with an estimated size, fit in a size, location / camera data, author / copyright),
// save to the original format or PNG / JPEG / WebP / AVIF / BMP / TIFF / HEIC.
//
// Interaction runs on a display-size proxy (<= 3072 px) on the GPU; Save decodes the original at full
// resolution on a worker and renders the same composition (edit_image_render.cpp) in tiles.
#include "edit/edit_copy_review.h"
#include "edit/edit_image_perspective.h"
#include "edit/edit_image_project.h"
#include "edit/edit_animation.h"
#include "core/sequence.h"
#include <set>
#include "edit/edit_doc.h"
#include "edit/edit_save.h"
#include "core/config.h"
#include "core/menu.h"
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace glimpse::edit {
using namespace img;
using D2D1::Matrix3x2F;

namespace {

enum ToolId { tSelect = 1, tCrop, tPen, tHighlight, tLine, tArrow, tRect, tEllipse, tText, tRedact, tAdjust, tResize, tBackground, tSaveOpts, tStep, tCallout, tSpotlight, tProject };

constexpr UINT kProxyMax = 3072, kProxyQuick = 1600;
uint32_t g_rev = 1;

const D2D1_COLOR_F kPalette[] = {Rgb(0xE81123), Rgb(0xFF8C00), Rgb(0xFFD400), Rgb(0x16C60C), Rgb(0x0099FF), Rgb(0x8764B8),
                                 Rgb(0xFFFFFF), Rgb(0x000000)};
const wchar_t* const kFonts[] = {L"Segoe UI", L"Arial", L"Calibri", L"Georgia", L"Times New Roman", L"Consolas",
                                 L"Comic Sans MS", L"Impact"};
struct AspectDef { const wchar_t* name; float w, h; };
const AspectDef kAspects[] = {{L"Free", 0, 0}, {L"Original", -1, -1}, {L"Square (1:1)", 1, 1}, {L"4:5", 4, 5}, {L"16:9", 16, 9},
                              {L"9:16", 9, 16}, {L"3:2", 3, 2}, {L"4:3", 4, 3}, {L"2:3", 2, 3}};
const int kQualities[] = {-1, 100, 95, 92, 85, 75, 60};
// Background tool: canvas shapes (width / height; 0 = the picture's own shape)
struct PadShape { const wchar_t* name; const wchar_t* hint; float aspect; };
const PadShape kPadShapes[] = {{L"Picture's shape", L"", 0}, {L"Square", L"1:1", 1}, {L"Portrait", L"4:5", 4.f / 5}, {L"Story", L"9:16", 9.f / 16},
                               {L"Landscape", L"16:9", 16.f / 9}, {L"Link preview", L"1.91:1", 1.91f}, {L"Photo", L"3:2", 3.f / 2},
                               {L"Photo portrait", L"2:3", 2.f / 3}, {L"Classic", L"4:3", 4.f / 3}};
const D2D1_COLOR_F kPadColors[] = {Rgb(0xFFFFFF), Rgb(0xF3F1EC), Rgb(0x1F1F1F), Rgb(0x000000), Rgb(0xE9E4FF), Rgb(0xDFF3E4),
                                   Rgb(0xFFE7D6), Rgb(0xD6E9FF)};
// B&W tints: sepia, cool, green, rose, gold
const D2D1_COLOR_F kTints[] = {Rgb(0xB0875A), Rgb(0x6F8FB8), Rgb(0x7E9A6A), Rgb(0xB07A8A), Rgb(0xC8A84E)};
// Save options: "Fit in" sizes (KB; 0 = off, -1 = custom)
const int kFitKB[] = {0, 100, 250, 500, 1024, 2048, 5120, 10240, -1};

bool IsRawExtension(const std::wstring& e) {
    static const wchar_t* r[] = {L"cr2", L"cr3", L"crw", L"nef", L"nrw", L"arw", L"srf", L"sr2", L"dng", L"orf", L"rw2", L"raf",
                                 L"pef", L"srw", L"x3f", L"3fr", L"erf", L"kdc", L"mos", L"mrw", L"raw", L"rwl", L"iiq", L"ori", L"dcr"};
    for (auto* x : r) if (e == x) return true;
    return false;
}

float Dist2Seg(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) {
    float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / l2, 0.f, 1.f) : 0.f;
    float x = a.x + t * dx - p.x, y = a.y + t * dy - p.y;
    return x * x + y * y;
}
D2D1_RECT_F NormRect(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
}
D2D1_POINT_2F Linear(const D2D1_MATRIX_3X2_F& m, D2D1_POINT_2F v) { return {v.x * m._11 + v.y * m._21, v.x * m._12 + v.y * m._22}; }

struct Style { D2D1_COLOR_F color; float width; float opacity; bool filled; };

} // namespace

class ImageEditor final : public EditorWindow {
public:
    ImageEditor() = default;

protected:
    wchar_t Icon() const override { return ui::Icon::Picture; }

    // ============================================================ open / load
    bool OnOpen(std::wstring& err) override {
        (void)err;
        srcPath_ = Path();
        project_.sourcePath = srcPath_;
        auto loaded = std::make_shared<Loaded>();
        std::wstring path = srcPath_;
        IWICImagingFactory* wic = WIC();
        double t0 = NowMs();
        // Big pictures: a quick coarse proxy first (JPEG 1/8 DCT scale), the sharp one right after.
        auto decoded = std::make_shared<std::wstring>();
        auto motion = std::make_shared<anim::Info>();
        auto revision = std::make_shared<EditFileRevision>();
        auto original = std::make_shared<EditFileRevision>();
        auto pages = std::make_shared<UINT>(1);
        RunJob(L"Opening",
            [loaded, path, wic, decoded, motion, revision, original, pages](Job& j, std::wstring& e) {
                *original = *revision = ReadEditFileRevision(path);
                auto ext = ToLower(ExtOf(path));
                if (anim::Candidate(ext)) {
                    UINT frames = 0;
                    if (ext == L"gif") {
                        ComPtr<IWICBitmapDecoder> dec;
                        if (SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                WICDecodeMetadataCacheOnDemand, &dec))) dec->GetFrameCount(&frames);
                    }
                    *motion = anim::Inspect(path, ext, frames, [&] { return j.Cancelled(); });
                    if (j.Cancelled()) return false;
                }
                if (LoadProxy(wic, path, kProxyMax, *loaded, e, kProxyQuick)) {
                    *pages = FrameCount(wic, path);
                    return true;
                }
                // Windows can't decode it (EXR, DPX, TGA, PSD without a codec, ...): let ffmpeg turn it into a PNG.
                std::wstring png, e2;
                if (!DecodeViaFfmpeg(path, png, e2, [&j] { return j.Cancelled(); })) { e = e2; return false; }
                *decoded = png;
                *revision = ReadEditFileRevision(png);
                *loaded = Loaded{};
                return LoadProxy(wic, png, kProxyMax, *loaded, e, kProxyQuick);
            },
            [this, loaded, t0, decoded, motion, revision, original, pages](bool ok, bool, const std::wstring& e) {
                sourceRevision_ = *revision;
                project_.sourceRevision = *original;
                animation_ = *motion;
                animated_ = motion->animated;
                if (animated_) Note(L"Editing a still. Save a copy or open the animation timeline.");
                pages_ = *pages;
                if (pages_ > 1 && !animated_ && FormatForExt(Ext()) >= 0)
                    Note(Format(L"Editing the first of %u pages. Pluto saves it as a copy, so the other pages stay in the original.", pages_));
                if (!decoded->empty()) {
                    decodedTmp_ = *decoded;
                    if (ok) {
                        srcPath_ = decodedTmp_;
                        std::wstring x = Ext();
                        if (x == L"exr" || x == L"hdr" || x == L"pfm" || x == L"phm" || x == L"pic")
                            Note(L"High-dynamic-range image: edited as 16-bit sRGB (values above white are clipped)");
                    }
                }
                if (!ok) {
                    OpenFailed(e);
                    failed_ = true;
                    ContentReady();
                    return;
                }
                L_ = std::move(*loaded);
                src_ = L_.src;
                proxyScale_ = L_.proxyScale;
                saveQ_ = DefaultQuality();
                // Location data: removed by default when a JPEG says where it was taken (the photo most often shared).
                strip_ = L_.gps && L_.format == L"JPEG";
                InitStyles();
                AcceptFileDrops();
                Fit(false);
                RebuildPanel();
                ContentReady();
                Log(L"edit.image: %s %ux%u (orient %u) proxy %.3f in %.1f ms (decode %.1f ms), jpeg q %d", FileName().c_str(),
                    src_.rawW, src_.rawH, src_.orient, proxyScale_, NowMs() - t0, L_.ms, L_.jpegQuality);
                Invalidate();
                if (L_.quick) LoadSharpProxy();
            },
            JobFlags::Quiet);
        SetStatusButtons({
            {0, L"Hold to see original (" + keys::First(L"edit.image_original") + L")", {}, L"Original", true,
             [this](bool down) { Compare(down); }},
            {0, L"Zoom to selection (" + keys::First(L"edit.image_zoom_selection") + L")", [this] { ZoomSelection(); }, L"Selection", true},
            {ui::Icon::ZoomOut, L"Zoom out (" + keys::First(L"zoom_out") + L")", [this] { ZoomBy(1 / 1.25f, CanvasCenterPx()); }, {}, true},
            {0, L"Actual size (" + keys::First(L"zoom_100") + L")", [this] { ZoomTo(1.f, CanvasCenterPx()); }, L"100%", true},
            {ui::Icon::ZoomIn, L"Zoom in (" + keys::First(L"zoom_in") + L")", [this] { ZoomBy(1.25f, CanvasCenterPx()); }, {}, true},
            {ui::Icon::FitPage, L"Fit to window (" + keys::First(L"zoom_fit") + L")", [this] { Fit(true); }, {}, true},
            {0, L"Toggle properties (" + keys::First(InspectorAction()) + L")", [this] { ToggleInspector(); }, L"Properties", true},
        });
        return true;
    }

    void InitStyles() {
        D2D1_SIZE_F c = CSize(src_, st_.g);
        float base = std::max(c.width, c.height);
        float w = std::clamp(base / 320.f, 2.f, 60.f);
        pen_ = {kPalette[0], w, 1.f, false};
        hl_ = {kPalette[2], w * 4.f, 1.f, false};
        shape_ = {kPalette[0], std::clamp(base / 380.f, 2.f, 48.f), 1.f, false};
        textColor_ = kPalette[0];
        labelSize_ = std::clamp(base / 42.f, 12.f, 400.f);
        textSize_ = std::clamp(base / 22.f, 12.f, 600.f);
        maxWidth_ = std::max(40.f, base / 30.f);
        maxFont_ = std::max(200.f, base / 5.f);
    }

    // ============================================================ tools
    bool CanDragSavedFile() const override {
        return !EditsInProject() && !Dirty() && !editId_ && (!cropMode_ ||
            (pend_.left == st_.g.crop.left && pend_.top == st_.g.crop.top &&
             pend_.right == st_.g.crop.right && pend_.bottom == st_.g.crop.bottom));
    }
    const wchar_t* InspectorAction() const override { return L"edit.image_inspector"; }

    std::vector<Tool> Tools() override {
        return {
            {tSelect, 0xE8B0, L"Select and move", L"edit.tool_select", false, L"Select"},
            {tCrop, ui::Icon::Crop, L"Crop and rotate", L"edit.tool_crop", false, L"Crop"},
            {tAdjust, 0xE706, L"Adjust colours", nullptr, true, L"Adjust"},
            {tPen, ui::Icon::Pen, L"Pen", L"edit.tool_pen", true, L"Mark up"},
            {tHighlight, ui::Icon::Highlight, L"Highlighter", L"edit.tool_highlight", false, L"Mark up", tPen},
            {tLine, 0xE738, L"Line", L"edit.tool_line", false, L"Mark up", tPen},
            {tArrow, 0xE72A, L"Arrow", L"edit.tool_arrow", false, L"Mark up", tPen},
            {tRect, 0xE739, L"Rectangle", L"edit.tool_rect", false, L"Mark up", tPen},
            {tEllipse, 0xEA3A, L"Ellipse", L"edit.tool_ellipse", false, L"Mark up", tPen},
            {tText, 0xE8D2, L"Text", L"edit.tool_text", false, L"Mark up", tPen},
            {tStep, 0xE8FD, L"Numbered step", nullptr, false, L"Mark up", tPen},
            {tCallout, 0xE90A, L"Callout", nullptr, false, L"Mark up", tPen},
            {tSpotlight, 0xE7B3, L"Spotlight", nullptr, false, L"Mark up", tPen},
            {tRedact, 0xE72E, L"Redact", L"edit.tool_redact", true, L"Hide details"},
            {tResize, 0xE740, L"Resize", L"edit.tool_resize", false, L"Resize"},
            {tBackground, ui::Icon::Frame, L"Background and padding", nullptr, false, L"Resize", tResize},
            {tSaveOpts, ui::Icon::Save, L"Save options", nullptr, true, L"Export"},
            {tProject, ui::Icon::Folder, L"Image project", nullptr, false, L"Export", tSaveOpts},
        };
    }

    void OnToolChanged(int oldTool, int newTool) override {
        FinishText();
        ClearPrivacy();
        if (oldTool == tCrop) { ApplyCrop(); cropMode_ = false; }
        // Switching drawing tools means "create here", even directly over the last shape.
        if (IsDrawTool(newTool) && SelObj() &&
            (SelObj()->kind != ToolKind(newTool) || SelectionLocked() || !also_.empty())) SelectOnly(0);
        if (newTool == tCrop) { cropMode_ = true; pend_ = st_.g.crop; }
        if (newTool != tSelect && newTool != oldTool && !IsDrawTool(newTool)) SelectOnly(0);
        if (fit_) Fit(oldTool == tCrop || newTool == tCrop);
        static const wchar_t* hints[] = {L"",
            L"Ctrl+click to select several · drag to move · Escape to cancel · drag empty space to pan",
            L"Drag the corners or edges · drag inside to move · Enter applies · Esc cancels",
            L"Drag to draw", L"Drag over text to highlight it", L"Drag to draw a line · Shift snaps to 45°",
            L"Drag from the tail to the tip · Shift snaps to 45°", L"Drag to draw a rectangle · Shift for a square",
            L"Drag to draw an ellipse · Shift for a circle", L"Click to place text, then type · Esc or Ctrl+Enter finishes",
            L"Drag to mask an area · choose Black box for an opaque fill",
            L"Adjust light, colour and detail · Double-click a slider to reset it",
            L"Set the size in pixels or percent · high-quality resampling",
            L"Set the outer size and align the picture within the margins",
            L"Check size measures a full encode · Save a copy writes the file",
            L"Click to add a numbered step · add a label in Properties",
            L"Drag from the detail to the label · edit its text in Properties",
            L"Drag a rectangle to keep an area bright",
            L"Save editable work separately · share a flattened copy"};
        SetHint(newTool >= 1 && newTool <= tProject ? hints[newTool] : L"");
        MarkEstimate();
        Invalidate();
    }
    static bool IsDrawTool(int t) { return (t >= tPen && t <= tRedact) || (t >= tStep && t <= tSpotlight); }

    std::wstring PanelTitle() override {
        switch (CurrentTool()) {
        case tSelect: return SelObj() ? KindName(SelObj()->kind) : L"Select";
        case tCrop: return L"Crop & rotate";
        case tPen: return L"Pen";
        case tHighlight: return L"Highlighter";
        case tLine: return L"Line";
        case tArrow: return L"Arrow";
        case tRect: return L"Rectangle";
        case tEllipse: return L"Ellipse";
        case tText: return L"Text";
        case tRedact: return L"Hide details";
        case tAdjust: return L"Adjust";
        case tResize: return L"Resize";
        case tBackground: return L"Background";
        case tSaveOpts: return L"Export";
        case tProject: return L"Image project";
        case tStep: case tCallout: case tSpotlight: return KindName(ToolKind(CurrentTool()));
        }
        return {};
    }
    static std::wstring KindName(Kind k) {
        switch (k) {
        case Kind::Pen: return L"Pen drawing"; case Kind::Highlight: return L"Highlight"; case Kind::Line: return L"Line";
        case Kind::Arrow: return L"Arrow"; case Kind::Rect: return L"Rectangle"; case Kind::Ellipse: return L"Ellipse";
        case Kind::Step: return L"Numbered step"; case Kind::Callout: return L"Callout";
        case Kind::Spotlight: return L"Spotlight"; case Kind::Artwork: return L"Artwork";
        case Kind::Text: return L"Text"; case Kind::Redact: return L"Redaction";
        }
        return L"";
    }

    // ============================================================ panel
    void BuildPanel(Panel& p) override {
        if (!Ready()) { p.Label(failed_ ? L"This image couldn't be opened." : L"Opening…"); return; }
        int t = CurrentTool();
        Obj* so = SelObj();
        if (t == tRedact) {
            PrivacyPanel(p);
            if (review_ || !suggestions_.empty()) return;
        }
        if (IsDrawTool(t) && so && (SelectionLocked() || !also_.empty())) {
            ArrangePanel(p);
            return;
        }
        if ((IsDrawTool(t) && t != tRedact) || t == tResize || t == tBackground) {
            const int group = IsDrawTool(t) ? tPen : tResize;
            std::vector<std::wstring> names;
            std::vector<int> ids;
            int current = 0;
            for (auto& item : Tools()) {
                if (item.id != group && item.group != group) continue;
                if (item.id == t) current = (int)ids.size();
                names.push_back(item.label);
                ids.push_back(item.id);
            }
            p.Dropdown(group == tPen ? L"Mark up" : L"Size and canvas", names, current,
                       [this, ids](int i) { if (i >= 0 && i < (int)ids.size()) SetTool(ids[i]); });
        }
        switch (t) {
        case tSelect:
            if (!so) {
                auto size = OutSize(src_, st_.g);
                p.Section(Format(L"%u × %u px", size.width, size.height));
                p.Label(st_.objs.empty() ? L"Choose a tool on the left or drop a picture here."
                                         : L"Select an object on the picture or choose one below.");
            }
            if (!st_.objs.empty() && !editId_) {
                std::vector<std::wstring> names{L"None"};
                std::vector<uint32_t> ids{0};
                int index = 0;
                for (int layer = 2; layer >= 0; --layer) for (auto i = st_.objs.rbegin(); i != st_.objs.rend(); ++i) {
                    if (Layer(*i) != layer) continue;
                    if (sel_ == i->id) index = int(ids.size());
                    ids.push_back(i->id);
                    names.push_back(KindName(i->kind) + Format(L"  #%u", i->id) + (i->locked ? L"  ·  Locked" : L""));
                }
                p.Dropdown(L"Object", std::move(names), index, [this, ids = std::move(ids)](int i) {
                    if (i >= 0 && i < int(ids.size())) { SelectOnly(ids[i]); RebuildPanel(); Invalidate(); }
                });
            }
            if (so) {
                if (!editId_) ArrangePanel(p);
                if (also_.empty() && !so->locked) StylePanel(p, so->kind, so);
            }
            p.Section(L"Clipboard");
            p.Buttons({{0, L"Copy image", [this] { CopyImage(); }, false, true, L"Copy the finished image (" + keys::First(L"image.copy") + L")"},
                       {0, L"Paste image", [this] { PasteImage(); }, false, true, L"Paste artwork (" + keys::First(L"edit.clip_paste") + L")"}});
            if (!so) {
                p.Label(L"Paste one picture up to 4 MP, 4,096 px per side and 32 MiB.");
                MotionPanel(p);
            }
            break;
        case tProject: ProjectPanel(p); break;
        case tCrop: {
            std::vector<std::wstring> names;
            for (auto& a : kAspects) names.push_back(a.name);
            names.push_back(L"Custom");
            auto b = CropPixels();
            auto f = FSize(src_, st_.g);
            double w = std::max(1.f, std::round(f.width)), h = std::max(1.f, std::round(f.height));
            auto pending = st_.g;
            pending.crop = pend_;
            auto out = OutSize(src_, pending);
            p.Label(Format(L"Output  %u × %u px", out.width, out.height));
            p.Buttons({{0, L"Reset", [this] { ResetGeometry(); }},
                       {0, L"Apply", [this] { SetTool(tSelect); }, true, true, L"Apply the crop (Enter)"}});
            p.Dropdown(L"Aspect ratio", names, aspect_, [this](int i) { SetAspect(i); });
            if (aspect_ == kCustom) {
                p.Numbers({{L"Ratio width", double(ratioW_), 1, 262144, 0, L"", [this](double v) { ratioW_ = int(std::round(std::clamp(v, 1., 262144.))); SetAspect(kCustom); }},
                           {L"Ratio height", double(ratioH_), 1, 262144, 0, L"", [this](double v) { ratioH_ = int(std::round(std::clamp(v, 1., 262144.))); SetAspect(kCustom); }}});
            }
            p.Buttons({{0, L"Swap orientation", [this] { SwapAspect(); }}});
            p.Numbers({{L"Width", double(b.w), 1, w, 0, L"px", [this](double v) { EditCrop(2, v); }},
                       {L"Height", double(b.h), 1, h, 0, L"px", [this](double v) { EditCrop(3, v); }}});
            p.Numbers({{L"Left", double(b.x), 0, w - 1, 0, L"px", [this](double v) { EditCrop(0, v); }},
                       {L"Top", double(b.y), 0, h - 1, 0, L"px", [this](double v) { EditCrop(1, v); }}});
            if (src_.alpha) p.Buttons({{ui::Icon::Crop, L"Trim transparent edges", [this] { TrimTransparent(); },
                                       false, true, L"Find visible source pixels in this crop before markup and padding"}});
            p.Buttons({{0, L"Correct perspective…", [this] {
                if (Dirty() || !st_.objs.empty() || !(st_.g == Geometry{}) || !st_.a.Identity() ||
                    pend_.left || pend_.top || pend_.right != 1 || pend_.bottom != 1 || srcPath_ != Path()) {
                    Note(L"Correct perspective first, or save and reopen a flattened PNG copy."); return;
                }
                if (animated_) { Note(L"Save a still picture first."); return; }
                auto ctx = Context();
                ctx.path = Path(); ctx.more.clear(); ctx.owner = Hwnd();
                if (!OpenPerspective(ctx, sourceRevision_)) Note(L"Cannot open perspective correction.", true);
            }, false, true, L"Straighten a photographed page before adding markup. Saves a new PNG."}});
            p.Section(L"Rotate & flip");
            p.Buttons({{ui::Icon::RotateLeft, L"Left", [this] { Rotate(false); }, false, true, L"Rotate left (" + keys::First(L"image.rotate_left") + L")"},
                       {ui::Icon::Rotate, L"Right", [this] { Rotate(true); }, false, true, L"Rotate right (" + keys::First(L"image.rotate_right") + L")"}});
            p.Buttons({{0, L"↔  Flip", [this] { Flip(true); }, false, true, L"Flip horizontal"},
                       {0, L"↕  Flip", [this] { Flip(false); }, false, true, L"Flip vertical"}});
            p.Slider(L"Straighten", -45, 45, st_.g.straighten, [](float v) { return Format(L"%.1f°", v); },
                     [this](float v, bool fin) { SetStraighten(v, fin); }, 0.1f, 0.f);
            p.Numbers({{L"Angle", double(st_.g.straighten), -45, 45, 1, L"°",
                        [this](double v) { SetStraighten(float(v), true); }, 0.1}});
            break;
        }
        case tStep: case tCallout: case tSpotlight:
        case tPen: case tHighlight: case tLine: case tArrow: case tRect: case tEllipse:
            StylePanel(p, ToolKind(t), so && so->kind == ToolKind(t) ? so : nullptr);
            break;
        case tText:
            StylePanel(p, Kind::Text, so && so->kind == Kind::Text ? so : nullptr);
            break;
        case tRedact: {
            StylePanel(p, Kind::Redact, so && so->kind == Kind::Redact ? so : nullptr);
            break;
        }
        case tAdjust: {
            AdjustOverview(p);
            p.Section(L"Light");
            auto slider = [&](const wchar_t* name, float Adjust::*field, float lo, float hi, float step, const wchar_t* fmt) {
                p.Slider(name, lo, hi, st_.a.*field, [fmt](float v) { return Format(fmt, v); },
                         [this, field, name](float v, bool fin) {
                             if (!adjBefore_) adjBefore_ = std::make_unique<State>(st_);
                             st_.a.*field = v;
                             Invalidate();
                             if (fin) { Commit(name, *adjBefore_, std::wstring(L"adj.") + name); adjBefore_.reset(); }
                         }, step, 0.f);
            };
            slider(L"Brightness", &Adjust::brightness, -100, 100, 1, L"%+.0f");
            slider(L"Contrast", &Adjust::contrast, -100, 100, 1, L"%+.0f");
            slider(L"Exposure", &Adjust::exposure, -3, 3, 0.05f, L"%+.2f EV");
            slider(L"Highlights", &Adjust::highlights, -100, 100, 1, L"%+.0f");
            slider(L"Shadows", &Adjust::shadows, -100, 100, 1, L"%+.0f");
            p.Toggle(L"Auto levels", st_.a.levels, [this](bool on) {
                State b = st_;
                st_.a.levels = on;
                for (int c = 0; c < 3; ++c) { st_.a.lo[c] = on ? L_.lo[c] : 0.f; st_.a.hi[c] = on ? L_.hi[c] : 1.f; }
                Commit(on ? L"Auto levels" : L"Auto levels off", b);
                RebuildPanel();
            });
            p.Buttons({{0, L"Reset light", [this] { ResetAdjustments(1); }}});
            p.Section(L"Colour");
            slider(L"Temperature", &Adjust::temperature, -100, 100, 1, L"%+.0f");
            slider(L"Tint", &Adjust::balanceTint, -100, 100, 1, L"%+.0f");
            slider(L"Saturation", &Adjust::saturation, -100, 100, 1, L"%+.0f");
            slider(L"Vibrance", &Adjust::vibrance, -100, 100, 1, L"%+.0f");
            slider(L"Hue", &Adjust::hue, -180, 180, 1, L"%+.0f°");
            p.Toggle(L"Black & white", st_.a.bw, [this](bool on) {
                State b = st_;
                st_.a.bw = on;
                Commit(on ? L"Black & white" : L"Colour", b);
                RebuildPanel();
            });
            if (st_.a.bw) {
                std::vector<D2D1_COLOR_F> tints(std::begin(kTints), std::end(kTints));
                p.Swatches(L"Monochrome tint", tints, st_.a.tint, [this](D2D1_COLOR_F c, bool fin) {
                    if (!adjBefore_) adjBefore_ = std::make_unique<State>(st_);
                    st_.a.tint = c;
                    if (st_.a.tintAmount == 0) st_.a.tintAmount = 40;
                    Invalidate();
                    if (fin) { Commit(L"Tint", *adjBefore_, L"adj.tint"); adjBefore_.reset(); RebuildPanel(); }
                });
                slider(L"Tint strength", &Adjust::tintAmount, 0, 100, 1, L"%.0f%%");
            }
            p.Buttons({{0, L"Reset colour", [this] { ResetAdjustments(2); }}});
            p.Section(L"Detail");
            slider(L"Sharpen", &Adjust::sharpen, 0, 100, 1, L"%.0f");
            slider(L"Blur", &Adjust::blur, 0, 100, 1, L"%.0f");
            p.Gap(4);
            p.Buttons({{0, L"Reset detail", [this] { ResetAdjustments(3); }}});
            break;
        }
        case tBackground: BackgroundPanel(p); break;
        case tSaveOpts: SaveOptionsPanel(p); break;
        case tResize: {
            D2D1_SIZE_F c = CSize(src_, st_.g);
            p.Label(Format(L"Picture after cropping · %.0f × %.0f px", c.width, c.height));
            OutputDimensions(p);
            if (st_.g.pad.Exact()) {
                p.Label(L"These dimensions set the outer canvas. The picture keeps its proportions.");
                p.Buttons({{0, L"Canvas settings", [this] { SetTool(tBackground); }}});
                break;
            }
            p.Numbers({{L"Scale", st_.g.sx * 100.0, 1, 400, 0, L"%", [this](double v) { SetScale((float)v / 100.f); }, 5}});
            p.Buttons({{0, L"25%", [this] { SetScale(0.25f); }}, {0, L"50%", [this] { SetScale(0.5f); }},
                       {0, L"75%", [this] { SetScale(0.75f); }}, {0, L"100%", [this] { SetScale(1.f); }}});
            p.Label(L"Resampling uses a high-quality cubic filter at full resolution when you save.");
            break;
        }
        }
    }

    // ============================================================ background / padding
    void ExactCanvas(double width, double height) {
        auto w = UINT(std::lround(std::clamp(width, 1., 30000.)));
        auto h = UINT(std::lround(std::clamp(height, 1., 30000.)));
        if (w > 100 * h || h > 100 * w) {
            Note(L"Choose a canvas with a ratio between 1 × 100 and 100 × 1", true);
            RebuildPanel(); return;
        }
        ChangePad(L"Canvas size", [=](Pad& pad) { pad.width = w; pad.height = h; pad.aspect = 0; });
    }
    void OutputDimensions(Panel& p) {
        auto o = OutSize(src_, st_.g);
        p.Numbers({{L"Width", (double)o.width, 1, 30000, 0, L"px", [this](double v) { SetOutWidth(v); }, 1},
                   {L"Height", (double)o.height, 1, 30000, 0, L"px", [this](double v) { SetOutHeight(v); }, 1}});
        p.Toggle(L"Keep aspect ratio", lockAspect_, [this](bool on) {
            lockAspect_ = on;
            if (on && !st_.g.pad.Exact() && st_.g.sy != st_.g.sx) {
                State b = st_; st_.g.sy = st_.g.sx; Commit(L"Resize", b);
            }
            RebuildPanel();
        });
    }
    int PadShapeIndex() const {
        if (st_.g.pad.Exact()) return int(std::size(kPadShapes));
        for (int i = 0; i < (int)std::size(kPadShapes); ++i) if (kPadShapes[i].aspect == st_.g.pad.aspect) return i;
        return 0;
    }
    // Change the padding live (slider drags) and record one undo step at the end.
    template <class F> void ChangePad(const wchar_t* label, F f, bool fin = true, const wchar_t* merge = nullptr) {
        if (!padBefore_) padBefore_ = std::make_unique<State>(st_);
        f(st_.g.pad);
        if (fit_) Fit(false);
        Invalidate();
        if (fin) {
            State b = *padBefore_;
            padBefore_.reset();
            if (!(b.g == st_.g)) Commit(label, b, merge ? std::wstring(merge) : std::wstring());
            RebuildPanel();
        }
    }
    void BackgroundPanel(Panel& p) {
        const Pad& pd = st_.g.pad;
        std::vector<std::wstring> shapes;
        for (auto& s : kPadShapes) shapes.push_back(DropdownOption(0, s.name, s.hint));
        shapes.push_back(L"Exact size");
        p.Dropdown(L"Canvas shape", shapes, PadShapeIndex(), [this](int i) {
            if (i == int(std::size(kPadShapes))) {
                auto o = OutSize(src_, st_.g);
                ExactCanvas(o.width, o.height); return;
            }
            float a = kPadShapes[std::clamp(i, 0, (int)std::size(kPadShapes) - 1)].aspect;
            ChangePad(L"Canvas shape", [a](Pad& x) { x.width = x.height = 0; x.aspect = a; });
        });
        auto o = OutSize(src_, st_.g);
        p.Numbers({{L"Canvas width", double(o.width), 1, 30000, 0, L"px",
                        [this](double v) { ExactCanvas(v, OutSize(src_, st_.g).height); }, 1},
                   {L"Canvas height", double(o.height), 1, 30000, 0, L"px",
                        [this](double v) { ExactCanvas(OutSize(src_, st_.g).width, v); }, 1}});
        if (pd.Grows()) {
            p.Segmented(L"Horizontal", {{0,L"Left"}, {0,L"Centre"}, {0,L"Right"}}, pd.alignX, [this](int i) {
                ChangePad(L"Horizontal alignment", [i](Pad& x) { x.alignX = i; });
            });
            p.Segmented(L"Vertical", {{0,L"Top"}, {0,L"Middle"}, {0,L"Bottom"}}, pd.alignY, [this](int i) {
                ChangePad(L"Vertical alignment", [i](Pad& x) { x.alignY = i; });
            });
        }
        p.Slider(L"Margin", 0, 30, pd.margin, [](float v) { return Format(L"%.1f%%", v); },
                 [this](float v, bool fin) { ChangePad(L"Margin", [v](Pad& x) { x.margin = v; }, fin, L"pad.margin"); }, 0.5f, 0.f);
        p.Dropdown(L"Background", {L"Colour", L"Blurred", L"Transparent", L"Gradient"}, int(pd.bg),
                   [this](int i) { ChangePad(L"Background", [i](Pad& x) { x.bg = PadBg(i); }); });
        if (pd.bg == PadBg::Color || pd.bg == PadBg::Gradient) {
            std::vector<D2D1_COLOR_F> cols(std::begin(kPadColors), std::end(kPadColors));
            p.Swatches(pd.bg == PadBg::Gradient ? L"Start colour" : L"Colour", cols, pd.color, [this](D2D1_COLOR_F c, bool fin) {
                ChangePad(L"Background colour", [c](Pad& x) { x.color = c; }, fin, L"pad.color");
            });
            if (pd.bg == PadBg::Gradient)
                p.Swatches(L"End colour", cols, pd.endColor, [this](D2D1_COLOR_F c, bool fin) {
                    ChangePad(L"Gradient end", [c](Pad& x) { x.endColor = c; }, fin, L"pad.end");
                });
        }
        if (pd.Grows()) p.Toggle(L"Soft shadow", pd.shadow, [this](bool on) {
            ChangePad(L"Soft shadow", [on](Pad& x) { x.shadow = on; });
        });
        p.Slider(L"Corner radius", 0, 100, pd.radius, [](float v) { return Format(L"%.0f%%", v); },
                 [this](float v, bool fin) { ChangePad(L"Corner radius", [v](Pad& x) { x.radius = v; }, fin, L"pad.radius"); }, 1, 0.f);
        p.Label(Format(L"Output · %u × %u px", o.width, o.height));
        if (pd.bg == PadBg::Transparent && pd.Active())
            p.Label(L"Choose PNG to keep transparent areas. JPEG fills them white.");
        p.Gap(4);
        p.Buttons({{0, L"Remove background", [this] { ChangePad(L"Remove background", [](Pad& x) { x = Pad{}; }); }, false, pd.Active()}});
    }

    // ============================================================ save options
    int DefaultEncoder() {
        int f = FormatForExt(Ext());
        if (f < 0) f = EncoderForExt(src_.alpha || st_.g.pad.NeedsAlpha() ? L"png" : L"jpg");
        return std::max(0, f);
    }
    int SaveEncoder() { return saveFmt_ >= 0 && saveFmt_ < (int)Encoders().size() ? saveFmt_ : DefaultEncoder(); }
    int DefaultQuality() const { return L_.jpegQuality > 0 ? std::clamp(L_.jpegQuality, 60, 100) : 92; }
    uint64_t FitBytes() const {
        int kb = kFitKB[std::clamp(fitIdx_, 0, (int)std::size(kFitKB) - 1)];
        if (kb < 0) kb = fitCustomKB_;
        return kb > 0 ? uint64_t(kb) * 1024 : 0;
    }
#include "edit/edit_image_inspector.h"
    bool OmitSourceMetadata() const {
        return EditsInProject() || std::any_of(st_.objs.begin(), st_.objs.end(),
            [](const Obj& x) { return x.kind == Kind::Redact; });
    }
    void SaveOptionsPanel(Panel& p) {
        p.Section(animated_ || pages_ > 1 ? L"First image only" : L"Finished image");
        p.Label(L"Saving an image merges all objects into the picture. Save an image project to edit them later.");
        auto& encs = Encoders();
        int fi = SaveEncoder();
        std::vector<std::wstring> names;
        for (auto& e : encs) names.push_back(e.label);
        p.Dropdown(L"Format", names, fi, [this](int i) { saveFmt_ = i; MarkEstimate(); RebuildPanel(); });
        const Encoder& E = encs[fi];
        OutputDimensions(p);
        const bool alpha = src_.alpha || st_.g.pad.NeedsAlpha();
        p.Label(!alpha ? L"Opaque output" : E.alpha ? L"Transparency retained" : L"Transparent areas will be filled white", !alpha || E.alpha);
        if (OmitSourceMetadata())
            p.Label(L"Masked images and project exports omit source metadata, embedded thumbnails and author fields.");
        else if (!E.ffCodec.empty()) p.Label(L"This encoder omits source metadata and colour profiles.");
        else p.Label(!src_.usePreview && decodedTmp_.empty() ? L"Colour profile retained when supported."
                                                             : L"Source colour profile unavailable.");
        if (E.quality) {
            p.Slider(L"Quality", 1, 100, (float)saveQ_, [](float v) { return Format(L"%.0f", v); },
                     [this](float v, bool fin) { saveQ_ = (int)std::lround(v); if (fin) { MarkEstimate(); RebuildPanel(); } }, 1,
                     (float)DefaultQuality());
            std::vector<std::wstring> fits;
            for (int kb : kFitKB) fits.push_back(kb == 0 ? L"Off" : kb < 0 ? L"Custom size" : kb < 1024 ? Format(L"%d KB", kb) : Format(L"%d MB", kb / 1024));
            p.Dropdown(L"Fit in", fits, fitIdx_, [this](int i) { fitIdx_ = i; MarkEstimate(); RebuildPanel(); });
            if (kFitKB[fitIdx_] < 0)
                p.Numbers({{L"Largest size", (double)fitCustomKB_, 10, 2000000, 0, L"KB", [this](double v) { fitCustomKB_ = (int)v; MarkEstimate(); RebuildPanel(); }, 50}});
        }
        p.Label(EstimateText(), false);
        p.Buttons({{0, L"Check size", [this] { CheckSize(); }, false, true, L"Measure a full encode without saving a file"},
                   {ui::Icon::SaveAs, L"Save a copy…", [this] { SaveAs(); }, true}});
        p.Section(L"Share or continue editing");
        p.Buttons({{ui::Icon::Export, L"Share-ready copy…", [this] { FinishText(); ReviewSavedCopy(CopyReviewAction::Share); }},
                       {ui::Icon::Add, L"Create ordered PDF…", [this] { FinishText(); ReviewSavedCopy(CopyReviewAction::Pack); }}});
        p.Buttons({{ui::Icon::Folder, L"Image project…", [this] { SetTool(tProject); }}});
        if (OmitSourceMetadata() || !E.ffCodec.empty()) return;
        p.Section(L"Metadata");
        p.Toggle(L"Remove location and camera data", strip_, [this](bool on) {
            bool old = strip_;
            strip_ = on;
            PushUndo(on ? L"Remove location and camera data" : L"Keep location and camera data",
                     [this, old] { strip_ = old; }, [this, on] { strip_ = on; });
            RebuildPanel();
        });
        if (L_.gps || L_.camera)
            p.Label(L_.gps && L_.camera ? L"This picture says where it was taken and with which camera."
                    : L_.gps ? L"This picture says where it was taken." : L"This picture names the camera it was taken with.");
        if (strip_ && (L_.gps || L_.camera) && !Dirty() && !savedOnce_)
            p.Label(L"They are removed in the next file you save - Save a copy writes one now.");
        p.TextBox(L"Author", author_, [this](const std::wstring& t) { SetMetaText(author_, t, L"Author"); }, L"Unchanged");
        p.TextBox(L"Copyright", copyright_, [this](const std::wstring& t) { SetMetaText(copyright_, t, L"Copyright"); }, L"Unchanged");
    }
    void SetMetaText(std::wstring& field, const std::wstring& t, const wchar_t* label) {
        if (field == t) return;
        std::wstring old = field;
        field = t;
        std::wstring* f = &field;
        PushUndo(label, [this, f, old] { *f = old; }, [this, f, t] { *f = t; });
        RebuildPanel();
    }
    static Kind ToolKind(int t) {
        switch (t) {
        case tPen: return Kind::Pen; case tHighlight: return Kind::Highlight; case tLine: return Kind::Line;
        case tArrow: return Kind::Arrow; case tRect: return Kind::Rect; case tEllipse: return Kind::Ellipse;
        case tStep: return Kind::Step; case tCallout: return Kind::Callout; case tSpotlight: return Kind::Spotlight;
        case tText: return Kind::Text; case tRedact: return Kind::Redact;
        }
        return Kind::Pen;
    }
    Style& StyleFor(Kind k) {
        switch (k) {
        case Kind::Pen: return pen_;
        case Kind::Highlight: return hl_;
        default: return shape_;
        }
    }

    int NextStep() const {
        int n = 1;
        for (const auto& x : st_.objs) if (x.kind == Kind::Step) n = std::max(n, x.step + 1);
        if (n <= 9999) return n;
        // Manual numbering may have used the upper bound. Fill an available gap.
        bool used[10000]{};
        for (const auto& x : st_.objs) if (x.kind == Kind::Step) used[x.step] = true;
        for (n = 1; n <= 9999; ++n) if (!used[n]) return n;
        return 0;
    }
    void Renumber() {
        State before = st_;
        int n = 0;
        for (const auto& o : st_.objs) if (o.kind == Kind::Step && o.locked) {
            Note(L"Unlock all steps before renumbering"); return;
        }
        bool changed = false;
        for (auto& o : st_.objs) if (o.kind == Kind::Step && o.step != ++n) {
            o.step = n;
            o.rev = ++g_rev;
            changed = true;
        }
        if (changed) { Commit(L"Renumber steps", before); RebuildPanel(); }
        Note(L"Steps numbered from back to front");
    }

    void StylePanel(Panel& p, Kind k, Obj* o) {
        std::vector<D2D1_COLOR_F> pal(std::begin(kPalette), std::end(kPalette));
        if (k == Kind::Artwork && o) {
            p.Label(Format(L"Artwork  %u × %u px", o->art->w, o->art->h));
            p.Slider(L"Opacity", 10, 100, o->opacity*100, [](float v) { return Format(L"%.0f%%", v); },
                     [this](float v, bool fin) {
                         ChangeSelected(Kind::Artwork, L"Artwork opacity", [v](Obj& x) { x.opacity = v/100; }, fin, L"opacity");
                     }, 1);
            return;
        }
        if (k == Kind::Step || k == Kind::Callout) {
            if (o) {
                if (k == Kind::Step) {
                    p.Numbers({{L"Step number", double(o->step), 1, 9999, 0, L"", [this](double value) {
                        ChangeSelected(Kind::Step, L"Step number", [value](Obj& x) { x.step = std::clamp(int(value), 1, 9999); });
                    }}});
                }
                p.TextBox(L"Label", o->text, [this, k](const std::wstring& text) {
                    if (text.size() > 256 || (k == Kind::Callout && text.empty())) {
                        Note(L"Use a label of 1 to 256 characters"); RebuildPanel(); return;
                    }
                    ChangeSelected(k, L"Edit label", [&](Obj& x) { x.text = text; });
                }, L"Optional description");
            } else p.Label(k == Kind::Step ? L"Click the picture to add a step. Each new step gets the next number."
                                           : L"Drag from a detail to place its label, then edit the text here.");
            p.Slider(L"Label size", 8, maxFont_, o ? o->fontSize : labelSize_, [](float v) { return Format(L"%.0f px", v); },
                     [this, k](float v, bool fin) {
                         labelSize_ = v;
                         ChangeSelected(k, L"Label size", [v](Obj& x) { x.fontSize = v; }, fin, L"labelsize");
                     }, 1);
            p.Swatches(L"Colour", pal, o ? o->color : labelColor_, [this, k](D2D1_COLOR_F c, bool fin) {
                labelColor_ = c;
                ChangeSelected(k, L"Label colour", [c](Obj& x) { x.color = c; }, fin, L"labelcolor");
            });
            if (k == Kind::Step) p.Buttons({{0, L"Renumber steps", [this] { Renumber(); }, false, true,
                                            L"Number in stacking order, from back to front"}});
            return;
        }
        if (k == Kind::Redact) {
            p.Segmented(L"Style", {{0, L"Black box"}, {0, L"Pixelate"}, {0, L"Blur"}}, (int)(o ? o->redact : redact_), [this](int i) {
                redact_ = (Redact)i;
                ChangeSelected(Kind::Redact, L"Redaction style", [i](Obj& x) { x.redact = (Redact)i; });
            });
            p.Label(L"Black box replaces the selected pixels with an opaque fill in the exported image. "
                    L"Blur and pixelate are cosmetic. Details may still be recognisable.");
            return;
        }
        if (k == Kind::Text) {
            std::wstring font = o ? o->font : font_;
            int fi = 0;
            for (int i = 0; i < (int)std::size(kFonts); ++i) if (font == kFonts[i]) fi = i;
            std::vector<std::wstring> fonts(std::begin(kFonts), std::end(kFonts));
            p.Dropdown(L"Font", fonts, fi, [this](int i) {
                font_ = kFonts[i];
                ChangeSelected(Kind::Text, L"Font", [i](Obj& x) { x.font = kFonts[i]; });
            });
            p.Slider(L"Size", 8, maxFont_, o ? o->fontSize : textSize_, [](float v) { return Format(L"%.0f px", v); },
                     [this](float v, bool fin) {
                         textSize_ = v;
                         ChangeSelected(Kind::Text, L"Text size", [v](Obj& x) { x.fontSize = v; }, fin, L"textsize");
                     }, 1);
            p.Toggle(L"Bold", o ? o->bold : bold_, [this](bool on) {
                bold_ = on;
                ChangeSelected(Kind::Text, L"Bold", [on](Obj& x) { x.bold = on; });
            });
            p.Toggle(L"Background box", o ? o->textBg : textBg_, [this](bool on) {
                textBg_ = on;
                ChangeSelected(Kind::Text, L"Text background", [on](Obj& x) { x.textBg = on; });
            });
            p.Swatches(L"Colour", pal, o ? o->color : textColor_, [this](D2D1_COLOR_F c, bool fin) {
                textColor_ = c;
                ChangeSelected(Kind::Text, L"Text colour", [c](Obj& x) { x.color = c; }, fin, L"textcolor");
            });
            return;
        }
        Style& s = StyleFor(k);
        D2D1_COLOR_F col = o ? o->color : s.color;
        p.Swatches(L"Colour", pal, col, [this, k](D2D1_COLOR_F c, bool fin) {
            StyleFor(k).color = c;
            ChangeSelected(k, L"Colour", [c](Obj& x) { x.color = c; }, fin, L"color");
        });
        if ((k == Kind::Rect || k == Kind::Ellipse)) {
            p.Segmented(L"Fill", {{0, L"Outline"}, {0, L"Filled"}}, (o ? o->filled : s.filled) ? 1 : 0, [this, k](int i) {
                StyleFor(k).filled = i == 1;
                ChangeSelected(k, L"Fill", [i](Obj& x) { x.filled = i == 1; });
            });
        }
        p.Slider(k == Kind::Highlight ? L"Marker size" : L"Stroke width", 1, k == Kind::Highlight ? maxWidth_ * 3 : maxWidth_,
                 o ? o->width : s.width, [](float v) { return Format(L"%.0f px", v); },
                 [this, k](float v, bool fin) {
                     StyleFor(k).width = v;
                     ChangeSelected(k, L"Stroke width", [v](Obj& x) { x.width = v; }, fin, L"width");
                 }, 1);
        p.Slider(L"Opacity", 10, 100, (o ? o->opacity : s.opacity) * 100, [](float v) { return Format(L"%.0f%%", v); },
                 [this, k](float v, bool fin) {
                     StyleFor(k).opacity = v / 100.f;
                     ChangeSelected(k, L"Opacity", [v](Obj& x) { x.opacity = v / 100.f; }, fin, L"opacity");
                 }, 1);
    }

    // Apply a style change to the selected object (if it is of kind k): live while dragging, one undo step at the end.
    template <class F>
    void ChangeSelected(Kind k, const wchar_t* label, F f, bool fin = true, const wchar_t* merge = nullptr) {
        Obj* o = SelObj();
        if (!o || o->locked || !also_.empty() || o->kind != k) { Invalidate(); return; }
        if (!styleBefore_) styleBefore_ = std::make_unique<State>(st_);
        f(*o);
        o->rev = ++g_rev;
        Invalidate();
        if (fin) {
            Commit(label, *styleBefore_, merge ? std::wstring(merge) + std::to_wstring(o->id) : std::wstring());
            styleBefore_.reset();
            if (!merge) RebuildPanel();
        }
    }

    // ============================================================ state / undo
    bool Ready() const { return L_.proxy != nullptr || proxyBmp_ != nullptr; }

    void Commit(const std::wstring& label, const State& before, const std::wstring& merge = {}) {
        State after = st_;
        PushUndo(label, [this, before] { SetState(before); }, [this, after] { SetState(after); }, merge);
    }
    void SetState(const State& s) {
        bool geo = !(s.g == st_.g);
        st_ = s;
        MarkEstimate();
        for (auto& o : st_.objs) o.rev = ++g_rev;   // force cache refresh
        if (!SelObj()) SelectOnly(0);
        else std::erase_if(also_, [this](uint32_t id) { return !FindObj(id); });
        if (editId_ && !FindObj(editId_)) editId_ = 0;
        pend_ = st_.g.crop;
        if (geo) aspect_ = 0;
        if (geo && fit_) Fit(false);
        Invalidate();
    }
    void SelectOnly(uint32_t id) { sel_ = id; also_.clear(); }
    bool Selected(uint32_t id) const {
        return sel_ == id || std::find(also_.begin(), also_.end(), id) != also_.end();
    }
    bool SelectionLocked() {
        for (const auto& x : st_.objs) if (x.locked && Selected(x.id)) return true;
        return false;
    }
    void ToggleSelection(Obj& o) {
        if (sel_ == o.id) {
            sel_ = also_.empty() ? 0 : also_.back();
            if (!also_.empty()) also_.pop_back();
        } else if (auto it = std::find(also_.begin(), also_.end(), o.id); it != also_.end()) {
            also_.erase(it);
        } else {
            if (sel_) also_.push_back(sel_);
            sel_ = o.id;
        }
        RebuildPanel();
        Invalidate();
    }
    Obj* FindObj(uint32_t id) {
        for (auto& o : st_.objs) if (o.id == id) return &o;
        return nullptr;
    }
    Obj* SelObj() { return sel_ ? FindObj(sel_) : nullptr; }

    void MoveObject(Obj& o, D2D1_POINT_2F delta) {
        auto dl = Linear(Inverse(LocalToV(o)), delta);
        for (auto& p : o.pts) { p.x += dl.x; p.y += dl.y; }
        o.rev = ++g_rev;
    }
    D2D1_RECT_F ViewBox(const Obj& o) {
        auto q = HandlesFor(o, SToV());
        D2D1_RECT_F r{q.quad[0].x, q.quad[0].y, q.quad[0].x, q.quad[0].y};
        for (auto pt : q.quad) {
            r.left = std::min(r.left, pt.x); r.top = std::min(r.top, pt.y);
            r.right = std::max(r.right, pt.x); r.bottom = std::max(r.bottom, pt.y);
        }
        return r;
    }
    D2D1_RECT_F SelectedBounds() {
        auto r = ViewBox(*SelObj());
        for (uint32_t id : also_) if (auto* o = FindObj(id)) {
            auto b = ViewBox(*o);
            r = {std::min(r.left, b.left), std::min(r.top, b.top),
                 std::max(r.right, b.right), std::max(r.bottom, b.bottom)};
        }
        return r;
    }
    void AlignSelected(int axis) {
        if (!SelObj() || also_.empty() || SelectionLocked()) return;
        State before = st_;
        auto r = SelectedBounds();
        auto edge = [axis](D2D1_RECT_F b) {
            switch (axis) {
            case 0: return b.left; case 1: return (b.left + b.right)/2; case 2: return b.right;
            case 3: return b.top; case 4: return (b.top + b.bottom)/2; default: return b.bottom;
            }
        };
        bool changed = false;
        for (auto& o : st_.objs) if (Selected(o.id)) {
            float d = edge(r) - edge(ViewBox(o));
            if (std::fabs(d) < .001f) continue;
            MoveObject(o, {axis < 3 ? d : 0.f, axis < 3 ? 0.f : d});
            changed = true;
        }
        if (changed) Commit(L"Align", before);
    }
    void Stack(bool front) {
        if (!SelObj() || SelectionLocked()) return;
        State before = st_;
        std::stable_partition(st_.objs.begin(), st_.objs.end(), [this, front](const Obj& o) {
            return Selected(o.id) != front;
        });
        if (!std::equal(st_.objs.begin(), st_.objs.end(), before.objs.begin(),
                        [](auto& x, auto& y) { return x.id == y.id; })) {
            Commit(front ? L"Bring to front" : L"Send to back", before);
            RebuildPanel();
        }
    }
    void SetLock(bool locked) {
        if (!SelObj()) return;
        State before = st_;
        for (auto& x : st_.objs) if (Selected(x.id)) x.locked = locked;
        Commit(locked ? L"Lock" : L"Unlock", before);
        RebuildPanel();
    }
    void Duplicate() {
        if (!SelObj() || editId_) return;
        State before = st_;
        std::vector<uint32_t> ids;
        const float offset = 18.f * Scale() / std::max(.01f, vs_);
        for (const auto& item : before.objs) if (Selected(item.id)) {
            Obj o = item;
            if (o.kind == Kind::Step && !(o.step = NextStep())) {
                st_ = before; Note(L"No more step numbers available"); return;
            }
            o.id = nextId_++;
            o.locked = false;
            MoveObject(o, {offset, offset});
            ids.push_back(o.id);
            st_.objs.push_back(std::move(o));
        }
        sel_ = ids.back();
        ids.pop_back();
        also_ = std::move(ids);
        Commit(L"Duplicate", before);
        RebuildPanel();
    }
    void ArrangePanel(Panel& p) {
        const bool locked = SelectionLocked();
        if (!also_.empty()) p.Section(Format(L"%zu objects selected", also_.size() + 1));
        p.Buttons({{0, L"Duplicate", [this] { Duplicate(); }},
                   {0, locked ? L"Unlock" : L"Lock", [this, locked] { SetLock(!locked); }}});
        if (locked) { p.Label(L"Unlock the selection to make changes."); return; }
        p.Buttons({{0, L"Bring to front", [this] { Stack(true); }},
                   {0, L"Send to back", [this] { Stack(false); }}});
        if (!also_.empty()) {
            p.Section(L"Align");
            p.Buttons({{0, L"Left", [this] { AlignSelected(0); }}, {0, L"Centre", [this] { AlignSelected(1); }},
                       {0, L"Right", [this] { AlignSelected(2); }}});
            p.Buttons({{0, L"Top", [this] { AlignSelected(3); }}, {0, L"Middle", [this] { AlignSelected(4); }},
                       {0, L"Bottom", [this] { AlignSelected(5); }}});
        }
        p.Buttons({{ui::Icon::Delete, L"Delete", [this] { DeleteSelection(); }}});
    }
    uint64_t change_ = 0;
    std::vector<D2D1_RECT_F> suggestions_;
    size_t region_ = 0;
    std::shared_ptr<PrivacyReview> review_;
    ComPtr<ID2D1Bitmap1> reviewBmp_;
    bool applyingMask_ = false;

    void ClearPrivacy() {
        suggestions_.clear();
        region_ = 0;
        reviewBmp_.Reset();
        if (review_) { review_.reset(); Fit(false); }
    }
    void OnHistoryChanged() override {
        ++change_;
        separateOutput_ = false;
        if (recoveryOn_) ScheduleRecovery(1500);
        if (CurrentTool() == tProject && EditsInProject()) RebuildPanel();
        if (!applyingMask_ && (review_ || !suggestions_.empty())) { ClearPrivacy(); RebuildPanel(); }
        MarkEstimate();
        Invalidate();
    }
    void PrivacyPanel(Panel& p) {
        if (review_) {
            p.Label(L"Flattened preview · Zoom to inspect the covered details. This is a scaled rendering before compression.");
            p.Buttons({{0, L"Back to editing", [this] { ClearPrivacy(); RebuildPanel(); Invalidate(); }, true},
                       {0, L"Copy image", [this] { CopyImage(); }}});
            return;
        }
        if (!suggestions_.empty()) {
            p.Label(Format(L"Text region %zu of %zu · Check the outline before covering it.", region_+1, suggestions_.size()));
            p.Buttons({{0, L"Cover line", [this] { ReviewLine(true); }, true}, {0, L"Skip", [this] { ReviewLine(false); }}});
            p.Buttons({{0, L"Zoom to line", [this] { ZoomSelection(); }},
                       {0, L"Finish review", [this] { ClearPrivacy(); RebuildPanel(); Invalidate(); }}});
            p.Label(L"Only confirmed lines get black boxes. Check the rest of the picture manually.");
            return;
        }
        p.Buttons({{ui::Icon::Search, L"Find text", [this] { StartReview(true); }},
                   {0, L"Preview output", [this] { StartReview(false); }}});
        p.Label(L"Find text on this PC. Review each line before covering it. Some text may be missed.");
    }
    void StartReview(bool scan) {
        if (!Ready() || JobRunning() || CurrentTool() != tRedact || drag_ != Drag::None || original_) return;
        const auto token = change_;
        auto result = std::make_shared<PrivacyReview>();
        auto sj = std::make_shared<SaveJob>();
        sj->src = src_; sj->srcPath = srcPath_; sj->st = st_;
        auto wic = WIC();
        auto opened = sourceRevision_;
        RunJob(scan ? L"Finding text" : L"Preparing preview", [wic, sj, result, opened, scan](Job& j, std::wstring& err) {
            auto start = ReadEditFileRevision(sj->srcPath);
            if (!start.Valid() || (opened.Valid() && !start.Matches(opened))) {
                err = L"Source changed. Reopen the picture to review it."; return false;
            }
            if (!ReviewImage(wic, *sj, scan, *result, j, err)) return false;
            if (scan) result->frame = {};
            if (!start.Matches(ReadEditFileRevision(sj->srcPath))) { err = L"Source changed during review"; return false; }
            return true;
        }, [this, result, token, scan](bool ok, bool cancelled, const std::wstring& err) {
            if (token != change_ || CurrentTool() != tRedact || cancelled) return;
            if (!ok) { Note(err, true); return; }
            ClearPrivacy();
            SelectOnly(0);
            if (scan) {
                suggestions_ = std::move(result->regions);
                if (suggestions_.empty()) NoteInfo(L"No text found. Check for missed details.");
                else ZoomSelection();
            } else { review_ = result; Fit(false); }
            RebuildPanel();
            Invalidate();
        });
    }
    void ReviewLine(bool cover) {
        if (region_ >= suggestions_.size()) return;
        if (cover) {
            auto r = suggestions_[region_];
            State before = st_;
            Obj mask = NewObj(Kind::Redact, {r.left, r.top});
            mask.redact = Redact::Black;
            mask.pts.push_back({r.right, r.bottom});
            st_.objs.push_back(std::move(mask));
            applyingMask_ = true;
            Commit(L"Cover line", before);
            applyingMask_ = false;
        }
        if (++region_ >= suggestions_.size()) {
            ClearPrivacy();
            Fit(false);
            Note(L"Review complete. Check the output for missed details.");
        } else ZoomSelection();
        RebuildPanel();
        Invalidate();
    }

    // ============================================================ geometry ops
    void Rotate(bool right) {
        FinishText();
        State b = st_;
        auto rot = [right](D2D1_RECT_F r) {
            float x = r.left, y = r.top, w = r.right - r.left, h = r.bottom - r.top;
            return right ? D2D1_RECT_F{1 - y - h, x, 1 - y, x + w} : D2D1_RECT_F{y, 1 - x - w, y + h, 1 - x};
        };
        st_.g.quarter = (st_.g.quarter + (right ? 1 : 3)) & 3;
        st_.g.crop = rot(st_.g.crop);
        pend_ = rot(pend_);
        if (aspect_ == kCustom) std::swap(ratioW_, ratioH_);
        else if (aspect_ > 1) {
            ratioW_ = int(kAspects[aspect_].h);
            ratioH_ = int(kAspects[aspect_].w);
            aspect_ = kCustom;
        }
        std::swap(st_.g.sx, st_.g.sy);
        Commit(right ? L"Rotate right" : L"Rotate left", b);
        if (fit_) Fit(true);
        RebuildPanel();
    }
    void Flip(bool horizontal) {
        FinishText();
        State b = st_;
        bool odd = st_.g.quarter & 1;
        if (horizontal == !odd) st_.g.flipH = !st_.g.flipH; else st_.g.flipV = !st_.g.flipV;
        st_.g.straighten = -st_.g.straighten;
        auto fl = [horizontal](D2D1_RECT_F r) {
            return horizontal ? D2D1_RECT_F{1 - r.right, r.top, 1 - r.left, r.bottom} : D2D1_RECT_F{r.left, 1 - r.bottom, r.right, 1 - r.top};
        };
        st_.g.crop = fl(st_.g.crop);
        pend_ = fl(pend_);
        Commit(horizontal ? L"Flip horizontal" : L"Flip vertical", b);
        RebuildPanel();
    }
    void SetStraighten(float v, bool fin) {
        if (!geoBefore_) geoBefore_ = std::make_unique<State>(st_);
        st_.g.straighten = std::clamp(v, -45.f, 45.f);
        if (fit_) Fit(false);
        Invalidate();
        if (fin) { Commit(L"Straighten", *geoBefore_, L"straighten"); geoBefore_.reset(); RebuildPanel(); }
    }
    void ResetGeometry() {
        State b = st_;
        st_.g = Geometry{};
        st_.g.pad = b.g.pad;
        st_.g.sx = b.g.sx;
        st_.g.sy = b.g.sy;
        if (b.g.quarter & 1) std::swap(st_.g.sx, st_.g.sy);
        pend_ = st_.g.crop;
        aspect_ = 0;
        if (!(b.g == st_.g)) Commit(L"Reset crop & rotation", b);
        Invalidate();
        if (fit_) Fit(true);
        RebuildPanel();
    }
    static constexpr int kCustom = int(std::size(kAspects));
    int ratioW_ = 3, ratioH_ = 2;
    struct PixelBox { int x, y, w, h; };
    PixelBox CropPixels() const {
        const auto f = FSize(src_, st_.g);
        const int W = std::max(1, int(std::lround(f.width))), H = std::max(1, int(std::lround(f.height)));
        const int w = std::clamp(int(std::lround((pend_.right - pend_.left) * f.width)), 1, W);
        const int h = std::clamp(int(std::lround((pend_.bottom - pend_.top) * f.height)), 1, H);
        return {std::clamp(int(std::lround(pend_.left * f.width)), 0, W - w),
                std::clamp(int(std::lround(pend_.top * f.height)), 0, H - h), w, h};
    }
    void PutCrop(PixelBox b) {
        auto f = FSize(src_, st_.g);
        float w = std::max(1.f, std::round(f.width)), h = std::max(1.f, std::round(f.height));
        b.w = std::clamp(b.w, 1, int(w)); b.h = std::clamp(b.h, 1, int(h));
        b.x = std::clamp(b.x, 0, int(w) - b.w); b.y = std::clamp(b.y, 0, int(h) - b.h);
        pend_ = {b.x / w, b.y / h, (b.x + b.w) / w, (b.y + b.h) / h};
        RebuildPanel();
        Invalidate();
    }
    void EditCrop(int axis, double value) {
        if (!std::isfinite(value)) return;
        auto b = CropPixels();
        const auto f = FSize(src_, st_.g);
        const int W = std::max(1, int(std::lround(f.width))), H = std::max(1, int(std::lround(f.height)));
        const int n = int(std::round(std::clamp(value, 0., double(std::max(W, H)))));
        if (axis == 0) { b.x = std::min(n, W - 1); b.w = std::min(b.w, W - b.x); }
        if (axis == 1) { b.y = std::min(n, H - 1); b.h = std::min(b.h, H - b.y); }
        if (axis == 2) b.w = std::clamp(n, 1, W - b.x);
        if (axis == 3) b.h = std::clamp(n, 1, H - b.y);
        const double a = AspectValue(aspect_);
        if (a > 0) {
            // Keep the chosen origin fixed. Clamp both sides together when a
            // requested dimension would push the other edge beyond the frame.
            double w = (axis == 1 || axis == 3) ? b.h * a : b.w;
            w = std::min({w, double(W - b.x), (H - b.y) * a});
            b.w = std::max(1, int(std::round(w)));
            b.h = std::max(1, int(std::round(w / a)));
        }
        PutCrop(b);
    }
    void SwapAspect() {
        const auto b = CropPixels();
        if (aspect_ == kCustom) std::swap(ratioW_, ratioH_);
        else {
            if (aspect_ > 1) {
                ratioW_ = int(kAspects[aspect_].h);
                ratioH_ = int(kAspects[aspect_].w);
            } else { ratioW_ = b.h; ratioH_ = b.w; }
        }
        SetAspect(kCustom);
    }
    void TrimTransparent() {
        if (!cropMode_ || JobRunning()) { Note(L"Wait for the image to finish loading"); return; }
        auto result = std::make_shared<D2D1_RECT_F>();
        auto geometry = st_.g;
        geometry.crop = pend_;
        const auto before = st_.g;
        auto path = srcPath_;
        auto info = src_;
        auto wic = WIC();
        auto opened = sourceRevision_;
        RunJob(L"Finding transparent edges", [wic, info, geometry, path, opened, result](Job& job, std::wstring& err) {
            auto start = ReadEditFileRevision(path);
            if (!start.Valid() || (opened.Valid() && !opened.Matches(start))) {
                err = L"The image changed. Reopen it before trimming."; return false;
            }
            if (!ScanAlphaBounds(wic, path, info, geometry, job, *result, err)) return false;
            if (!start.Matches(ReadEditFileRevision(path))) { err = L"The image changed during the scan"; return false; }
            return true;
        }, [this, result, before, geometry, path](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled) return;
            if (!ok) { Note(err, true); return; }
            Geometry now = st_.g; now.crop = pend_;
            if (!cropMode_ || path != srcPath_ || !(before == st_.g) || !(now == geometry)) return;
            const auto& r = *result;
            int x = int(std::lround(r.left)), y = int(std::lround(r.top));
            auto b = CropPixels();
            PixelBox next{x, y, int(std::lround(r.right)) - x, int(std::lround(r.bottom)) - y};
            if (b.x == next.x && b.y == next.y && b.w == next.w && b.h == next.h) {
                NoteInfo(L"No transparent border found"); return;
            }
            aspect_ = 0;
            PutCrop(next);
            Note(L"Review the trimmed edges and choose Apply");
        });
    }
    float AspectValue(int i) {
        if (i == kCustom) return float(ratioW_) / ratioH_;
        const AspectDef& a = kAspects[std::clamp(i, 0, (int)std::size(kAspects) - 1)];
        if (a.w == 0) return 0;
        if (a.w < 0) { D2D1_SIZE_F r = RSize(src_, st_.g); return r.width / r.height; }
        return a.w / a.h;
    }
    void SetAspect(int i) {
        aspect_ = i;
        float a = AspectValue(i);
        if (a > 0) {
            D2D1_SIZE_F f = FSize(src_, st_.g);
            float cx = (pend_.left + pend_.right) / 2 * f.width, cy = (pend_.top + pend_.bottom) / 2 * f.height;
            float w = f.width, h = w / a;
            if (h > f.height) { h = f.height; w = h * a; }
            PutCrop({int(std::lround(cx - w / 2)), int(std::lround(cy - h / 2)),
                     int(std::lround(w)), int(std::lround(h))});
            return;
        }
        RebuildPanel();
        Invalidate();
    }
    void ApplyCrop() {
        if (pend_.left == st_.g.crop.left && pend_.top == st_.g.crop.top && pend_.right == st_.g.crop.right && pend_.bottom == st_.g.crop.bottom)
            return;
        State b = st_;
        st_.g.crop = pend_;
        Commit(L"Crop", b);
    }

    void SetScale(float s) {
        s = std::clamp(s, 0.01f, 4.f);
        D2D1_SIZE_F c = PSize(src_, st_.g);
        float mx = 30000.f / std::max(c.width, c.height);
        s = std::min(s, mx);
        if (st_.g.sx == s && st_.g.sy == s) { RebuildPanel(); return; }
        State b = st_;
        st_.g.sx = st_.g.sy = s;
        Commit(L"Resize", b);
        RebuildPanel();
    }
    void SetOutWidth(double w) {
        const auto& p = st_.g.pad;
        if (p.Exact()) {
            if (lockAspect_ && w * p.height / p.width > 30000) w = 30000. * p.width / p.height;
            ExactCanvas(w, lockAspect_ ? w * p.height / p.width : p.height); return;
        }
        D2D1_SIZE_F c = PSize(src_, st_.g);
        float sx = std::min(float(w / c.width), 30000.f / (lockAspect_ ? std::max(c.width, c.height) : c.width));
        State b = st_;
        st_.g.sx = sx;
        if (lockAspect_) st_.g.sy = sx;
        Commit(L"Resize", b);
        RebuildPanel();
    }
    void SetOutHeight(double h) {
        const auto& p = st_.g.pad;
        if (p.Exact()) {
            if (lockAspect_ && h * p.width / p.height > 30000) h = 30000. * p.height / p.width;
            ExactCanvas(lockAspect_ ? h * p.width / p.height : p.width, h); return;
        }
        D2D1_SIZE_F c = PSize(src_, st_.g);
        float sy = std::min(float(h / c.height), 30000.f / (lockAspect_ ? std::max(c.width, c.height) : c.height));
        State b = st_;
        st_.g.sy = sy;
        if (lockAspect_) st_.g.sx = sy;
        Commit(L"Resize", b);
        RebuildPanel();
    }

    // ============================================================ view
    // View space V = C (normal) or F (crop tool). vs_ = canvas px per V px, (cx_, cy_) = V point at the canvas centre.
    // V includes the background / padding (P) outside the crop tool.
    D2D1_SIZE_F VSize() {
        if (review_) { auto out = OutSize(src_, st_.g); return {float(out.width), float(out.height)}; }
        return cropMode_ ? FSize(src_, st_.g) : PSize(src_, st_.g); }
    D2D1_MATRIX_3X2_F SToV() { return cropMode_ ? SToF(src_, st_.g) : SToP(src_, st_.g); }
    D2D1_SIZE_F CanvasPx() { auto s = CanvasSize(); return {s.width * Scale(), s.height * Scale()}; }
    D2D1_POINT_2F CanvasCenterPx() { auto c = CanvasPx(); return {c.width / 2, c.height / 2}; }
    D2D1_MATRIX_3X2_F VToCanvas() {   // canvas px, origin at the canvas top-left
        auto c = CanvasPx();
        return Matrix3x2F::Translation(-cx_, -cy_) * Matrix3x2F::Scale(vs_, vs_) * Matrix3x2F::Translation(c.width / 2, c.height / 2);
    }
    D2D1_POINT_2F CanvasToV(D2D1_POINT_2F px) { return Apply(Inverse(VToCanvas()), px); }
    float FitScale(D2D1_SIZE_F v) {
        D2D1_SIZE_F c = CanvasPx();
        float m = 28.f * Scale();
        float s = std::min((c.width - 2 * m) / v.width, (c.height - 2 * m) / v.height);
        return std::clamp(std::min(s, std::max(1.f, Scale())), 0.005f, 64.f);   // small images: up to 1 DIP per pixel
    }
    void Fit(bool animate) {
        fit_ = true;
        if (!Ready() || src_.rawW == 0) { vs_ = 0; return; }   // fitted on the first frame after loading
        D2D1_SIZE_F v = VSize();
        AnimateTo(FitScale(v), {v.width / 2, v.height / 2}, animate);
    }
    void AnimateTo(float s, D2D1_POINT_2F c, bool animate) {
        if (!animate || !ui::AnimationsEnabled() || vs_ <= 0) { vs_ = s; cx_ = c.x; cy_ = c.y; anim_ = false; Invalidate(); return; }
        anim_ = true; a0_ = NowMs(); as0_ = vs_; as1_ = s; ac0_ = {cx_, cy_}; ac1_ = c; anchored_ = false;
        Invalidate();
    }
    void ZoomTo(float s, D2D1_POINT_2F anchorPx) {
        s = std::clamp(s, 0.01f, 32.f);
        fit_ = false;
        D2D1_POINT_2F av = CanvasToV(anchorPx);
        if (!ui::AnimationsEnabled()) {
            auto mid = CanvasCenterPx();
            AnimateTo(s, {av.x + (mid.x - anchorPx.x) / s, av.y + (mid.y - anchorPx.y) / s}, false);
            return;
        }
        anim_ = true; a0_ = NowMs(); as0_ = vs_; as1_ = s; anchored_ = true; anchorPx_ = anchorPx; anchorV_ = av;
        Invalidate();
    }
    void ZoomBy(float k, D2D1_POINT_2F anchorPx) { ZoomTo((anim_ ? as1_ : vs_) * k, anchorPx); }
    void StepAnim() {
        if (!anim_) return;
        float t = std::clamp(float((NowMs() - a0_) / 160.0), 0.f, 1.f);
        float e = 1 - (1 - t) * (1 - t) * (1 - t);
        vs_ = as0_ * std::pow(as1_ / as0_, e);
        if (anchored_) {   // keep the point under the cursor fixed
            auto c = CanvasPx();
            cx_ = anchorV_.x - (anchorPx_.x - c.width / 2) / vs_;
            cy_ = anchorV_.y - (anchorPx_.y - c.height / 2) / vs_;
        } else {
            cx_ = ac0_.x + (ac1_.x - ac0_.x) * e;
            cy_ = ac0_.y + (ac1_.y - ac0_.y) * e;
        }
        if (t >= 1) anim_ = false; else RequestAnimationFrame();
    }
    void OnCanvasResize(D2D1_SIZE_F) override { if (fit_ && Ready()) Fit(false); }

    bool original_ = false;
    UINT originalKey_ = 0;
    void Compare(bool on, UINT key = 0) {
        if (on && (!Ready() || review_ || !suggestions_.empty() || drag_ != Drag::None || editId_ || original_)) return;
        if (!on && !original_) return;
        original_ = on;
        originalKey_ = on ? key : 0;
        Invalidate();
    }
    void CancelDrag() {
        if (drag_ == Drag::None) return;
        if (drag_ == Drag::Move || drag_ == Drag::Handle) {
            st_ = std::move(before_);
            origObj_ = {};
        }
        if (drag_ == Drag::CropHandle || drag_ == Drag::CropMove || drag_ == Drag::CropNew) pend_ = cropStart_;
        drag_ = Drag::None;
        liveActive_ = false;
        RebuildPanel();
        Invalidate();
    }
    void OnViewInterrupted() override { spaceDown_ = false; Compare(false); CancelDrag(); }

    void ZoomSelection() {
        if (!Ready()) return;
        D2D1_RECT_F r{};
        if (!suggestions_.empty()) {
            auto b = suggestions_[region_];
            r = {b.left-32, b.top-32, b.right+32, b.bottom+32};
        } else if (cropMode_) {
            auto f = FSize(src_, st_.g);
            r = {pend_.left * f.width, pend_.top * f.height, pend_.right * f.width, pend_.bottom * f.height};
        } else if (Obj* o = SelObj()) {
            r = SelectedBounds();
        } else { Note(L"Select a drawing or crop first"); return; }
        auto c = CanvasPx();
        const float pad = 56.f * Scale();
        float z = std::min((c.width - pad) / std::max(1.f, r.right - r.left),
                           (c.height - pad) / std::max(1.f, r.bottom - r.top));
        fit_ = false;
        AnimateTo(std::clamp(z, 0.005f, 32.f), {(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f}, true);
    }

    std::wstring StatusText() override {
        if (review_) return L"Flattened preview";
        if (original_) return Format(L"Source  %.0f × %.0f", src_.W0(), src_.H0());
        if (!Ready()) return failed_ ? L"" : L"Opening…";
        auto shown = st_.g;
        if (cropMode_) shown.crop = pend_;
        D2D1_SIZE_U o = OutSize(src_, shown);
        std::wstring s = Format(L"%u × %u", o.width, o.height);
        std::wstring e = Ext();
        for (auto& ch : e) ch = (wchar_t)towupper(ch);
        if (e == L"JPG" || e == L"JPE" || e == L"JFIF") e = L"JPEG";
        if (!e.empty()) s = e + L"  ·  " + s;
        return s;
    }
    void UpdateZoomButton() {
        // Keep mouse capture and hover state while only the percentage changes.
        const float pct = (original_ && fit_ ? FitScale({src_.W0(), src_.H0()}) : vs_) * 100.f;
        SetStatusCaption(3, Format(pct < 10 ? L"%.1f%%" : L"%.0f%%", pct));
    }

    // ============================================================ rendering
    void OnDeviceLost() override {
        cache_.Reset();
        checker_.Reset();
        reviewBmp_.Reset();
        bool had = proxyBmp_ != nullptr;
        proxyBmp_.Reset();
        if (had && !L_.proxy) Reload();
    }
    void LoadSharpProxy() {
        auto loaded = std::make_shared<Loaded>();
        std::wstring path = srcPath_;
        IWICImagingFactory* wic = WIC();
        double t0 = NowMs();
        RunJob(L"Loading", [loaded, path, wic](Job&, std::wstring& e) { return LoadProxy(wic, path, kProxyMax, *loaded, e); },
               [this, loaded, t0](bool ok, bool, const std::wstring&) {
                   if (!ok || loaded->src.rawW != src_.rawW || loaded->src.rawH != src_.rawH) return;
                   L_.proxy = loaded->proxy;
                   proxyScale_ = loaded->proxyScale;
                   proxyBmp_.Reset();   // re-uploaded on the next frame
                   cache_.Reset();
                   Log(L"edit.image: sharp proxy %.3f in %.1f ms", proxyScale_, NowMs() - t0);
                   Invalidate();
               }, JobFlags::Quiet);
    }
    void Reload() {   // device lost after the CPU copy was dropped: decode the proxy again
        auto loaded = std::make_shared<Loaded>();
        std::wstring path = srcPath_;
        IWICImagingFactory* wic = WIC();
        RunJob(L"Reloading", [loaded, path, wic](Job&, std::wstring& e) { return LoadProxy(wic, path, kProxyMax, *loaded, e); },
               [this, loaded](bool ok, bool, const std::wstring&) { if (ok) { L_.proxy = loaded->proxy; Invalidate(); } }, JobFlags::Quiet);
    }
    void OnThemeChanged() override { checker_.Reset(); }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        if (!Ready()) {
            p.Text(failed_ ? L"This image couldn't be opened" : L"Opening…", rc, 14.f, th.textDim, 1);
            return;
        }
        if (!proxyBmp_ && L_.proxy) {
            auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
            if (SUCCEEDED(dc->CreateBitmapFromWicBitmap(L_.proxy.Get(), &props, &proxyBmp_))) L_.proxy.Reset();   // CPU copy not needed any more
        }
        if (!proxyBmp_) return;
        if (vs_ <= 0) Fit(false);
        StepAnim();
        UpdateZoomButton();
        // Work in physical pixels at 96 DPI: effects then run at exactly the resolution we describe.
        D2D1_MATRIX_3X2_F t0;
        dc->GetTransform(&t0);
        float dpx, dpy;
        dc->GetDpi(&dpx, &dpy);
        float s = Scale();
        D2D1_MATRIX_3X2_F org = Matrix3x2F::Translation(t0._31 * s, t0._32 * s);
        dc->SetDpi(96, 96);
        dc->SetTransform(Matrix3x2F::Identity());
        D2D1_MATRIX_3X2_F vToT = VToCanvas() * org;
        D2D1_SIZE_F v = VSize();
        if (original_) {
            // S is already upright. Invert the crop, padding and rotation only
            // for the focal point. The live view and history remain untouched.
            v = {src_.W0(), src_.H0()};
            auto focal = fit_ ? D2D1_POINT_2F{v.width / 2, v.height / 2} : Apply(Inverse(SToV()), {cx_, cy_});
            auto center = CanvasCenterPx();
            float z = fit_ ? FitScale(v) : vs_;
            vToT = Matrix3x2F::Translation(-focal.x, -focal.y) * Matrix3x2F::Scale(z, z) *
                   Matrix3x2F::Translation(center.x, center.y) * org;
        }
        D2D1_POINT_2F a = Apply(vToT, {0, 0}), b = Apply(vToT, {v.width, v.height});
        D2D1_RECT_F frame{std::round(a.x), std::round(a.y), std::round(b.x), std::round(b.y)};
        frameDip_ = {(frame.left - org._31) / s, (frame.top - org._32) / s, (frame.right - org._31) / s, (frame.bottom - org._32) / s};
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.25f), &br);
        // soft shadow
        for (int i = 3; i >= 1; --i) {
            float e = i * 2.f * s;
            br->SetColor(D2D1::ColorF(0, 0, 0, th.dark ? 0.12f : 0.05f));
            dc->FillRectangle({frame.left - e * 0.5f, frame.top - e * 0.3f, frame.right + e * 0.5f, frame.bottom + e}, br.Get());
        }
        const bool opaqueExport = CurrentTool() == tSaveOpts && !original_ && !Encoders()[SaveEncoder()].alpha;
        if (!opaqueExport && (src_.alpha || (st_.g.pad.NeedsAlpha() && !cropMode_))) {
            EnsureChecker(dc);
            if (checker_) { checker_->SetTransform(Matrix3x2F::Translation(frame.left, frame.top)); dc->FillRectangle(frame, checker_.Get()); }
        } else {
            br->SetColor(D2D1::ColorF(1, 1, 1, 1));
            dc->FillRectangle(frame, br.Get());
        }
        dc->PushAxisAlignedClip(frame, D2D1_ANTIALIAS_MODE_ALIASED);
        RenderInput in;
        in.dc = dc;
        in.dw = DWrite();
        in.base = proxyBmp_.Get();
        in.baseScale = proxyScale_;
        in.src = src_;
        in.sToTarget = original_ ? vToT : SToV() * vToT;
        in.highQuality = drag_ == Drag::None && !anim_;
        in.noPad = cropMode_;
        if (!original_ && liveActive_) in.live = &live_;
        if (review_) {
            const auto& pixels = review_->frame;
            if (!reviewBmp_) {
                auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
                dc->CreateBitmap({pixels.w, pixels.h}, pixels.pixels.data(), pixels.w*4,
                                 D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf, 96, 96), &reviewBmp_);
            }
            if (reviewBmp_) dc->DrawBitmap(reviewBmp_.Get(), frame, 1, D2D1_INTERPOLATION_MODE_LINEAR);
            else { ClearPrivacy(); Note(L"Preview unavailable", true); RebuildPanel(); }
        } else if (original_) Compose(in, State{}, cache_); else Compose(in, st_, cache_);
        if (!suggestions_.empty()) {
            auto r = suggestions_[region_];
            auto tl = Apply(vToT, {r.left, r.top}), rb = Apply(vToT, {r.right, r.bottom});
            br->SetColor(D2D1::ColorF(0, 0, 0, .85f));
            dc->DrawRectangle(NormRect(tl, rb), br.Get(), 4*s);
            br->SetColor(th.accent);
            dc->DrawRectangle(NormRect(tl, rb), br.Get(), 2*s);
        }
        dc->PopAxisAlignedClip();
        if (!original_) {
            if (cropMode_) DrawCropOverlay(dc, br.Get(), vToT, frame);
            else DrawSelection(dc, br.Get(), in.sToTarget);
        }
        dc->SetTransform(t0);
        dc->SetDpi(dpx, dpy);

    }

    void EnsureChecker(ID2D1DeviceContext* dc) {
        if (checker_) return;
        const Theme& th = GetTheme();
        uint32_t c1 = th.dark ? 0xFF3A3A3F : 0xFFFFFFFF, c2 = th.dark ? 0xFF2A2A2E : 0xFFE3E3E6;
        const int n = 10;   // px per square
        std::vector<uint32_t> px(size_t(4 * n * n));
        for (int y = 0; y < 2 * n; ++y)
            for (int x = 0; x < 2 * n; ++x) px[size_t(y) * 2 * n + x] = ((x / n) ^ (y / n)) ? c2 : c1;
        ComPtr<ID2D1Bitmap> bm;
        if (FAILED(dc->CreateBitmap({UINT32(2 * n), UINT32(2 * n)}, px.data(), 2 * n * 4,
                                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96), &bm)))
            return;
        ComPtr<ID2D1BitmapBrush> bb;
        dc->CreateBitmapBrush(bm.Get(), D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP), &bb);
        checker_ = bb;
    }

    // crop overlay: dim outside, border, rule of thirds, handles (target px)
    D2D1_RECT_F CropRectPx(const D2D1_MATRIX_3X2_F& vToT) {
        D2D1_SIZE_F f = FSize(src_, st_.g);
        D2D1_POINT_2F a = Apply(vToT, {pend_.left * f.width, pend_.top * f.height}), b = Apply(vToT, {pend_.right * f.width, pend_.bottom * f.height});
        return {a.x, a.y, b.x, b.y};
    }
    void DescribeCanvas(std::vector<ui::Node>& out) override {
        if (!cropMode_) return;
        auto r = CropRectPx(VToCanvas());
        auto b = CropPixels();
        auto size = FSize(src_, st_.g);
        const double w = std::max(1., std::round(double(size.width))), h = std::max(1., std::round(double(size.height)));
        const float x = (r.left + r.right) / 2, y = (r.top + r.bottom) / 2, s = Scale();
        auto handle = [&](int index, const wchar_t* label, float cx, float cy, int now, double high) {
            auto& n = CanvasNode(out, 20 + index, ui::NodeRole::Slider, label,
                                 {cx/s - 8, cy/s - 8, cx/s + 8, cy/s + 8});
            n.low = index < 2 ? 0 : 1; n.high = std::max(n.low, high);
            n.now = std::clamp(double(now), n.low, n.high);
            n.value = std::to_wstring(now) + L" px";
            n.help = L"Use arrows for one pixel or Shift and arrows for ten.";
        };
        handle(0, L"Crop left", r.left, y, b.x, w - 1);
        handle(1, L"Crop top", x, r.top, b.y, h - 1);
        handle(2, L"Crop width", r.right, y, b.w, w - b.x);
        handle(3, L"Crop height", x, r.bottom, b.h, h - b.y);
    }
    void CanvasValue(int id, double value, const std::wstring&) override {
        if (cropMode_ && id >= 20 && id < 24) EditCrop(id - 20, value);
    }

    void DrawCropOverlay(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const D2D1_MATRIX_3X2_F& vToT, const D2D1_RECT_F& frame) {
        D2D1_RECT_F r = CropRectPx(vToT);
        float s = Scale();
        br->SetColor(D2D1::ColorF(0, 0, 0, 0.55f));
        dc->FillRectangle({frame.left, frame.top, frame.right, r.top}, br);
        dc->FillRectangle({frame.left, r.bottom, frame.right, frame.bottom}, br);
        dc->FillRectangle({frame.left, r.top, r.left, r.bottom}, br);
        dc->FillRectangle({r.right, r.top, frame.right, r.bottom}, br);
        br->SetColor(D2D1::ColorF(1, 1, 1, 0.45f));
        for (int i = 1; i <= 2; ++i) {
            float x = r.left + (r.right - r.left) * i / 3.f, y = r.top + (r.bottom - r.top) * i / 3.f;
            dc->DrawLine({x, r.top}, {x, r.bottom}, br, 1.f);
            dc->DrawLine({r.left, y}, {r.right, y}, br, 1.f);
        }
        br->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
        dc->DrawRectangle({r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f}, br, 1.f * s);
        // L-shaped corner handles + edge bars (Windows Photos style)
        float L = 18 * s, T = 3.5f * s;
        auto corner = [&](float x, float y, float dx, float dy) {
            dc->FillRectangle(NormRect({x - (dx < 0 ? 0 : T) + (dx < 0 ? T : 0) * 0, y}, {x + dx * L, y + dy * T}), br);
            dc->FillRectangle(NormRect({x, y}, {x + dx * T, y + dy * L}), br);
        };
        corner(r.left - T, r.top - T, 1, 1);
        corner(r.right + T, r.top - T, -1, 1);
        corner(r.left - T, r.bottom + T, 1, -1);
        corner(r.right + T, r.bottom + T, -1, -1);
        float mx = (r.left + r.right) / 2, my = (r.top + r.bottom) / 2, E = 12 * s;
        dc->FillRectangle({mx - E, r.top - T, mx + E, r.top}, br);
        dc->FillRectangle({mx - E, r.bottom, mx + E, r.bottom + T}, br);
        dc->FillRectangle({r.left - T, my - E, r.left, my + E}, br);
        dc->FillRectangle({r.right, my - E, r.right + T, my + E}, br);
    }

    // selection handles and the text caret
    struct Handles { std::vector<D2D1_POINT_2F> pts; std::vector<int> ids; D2D1_POINT_2F quad[4]; bool line = false; };
    std::map<uint32_t, std::pair<uint32_t, D2D1_RECT_F>> labelBounds_;
    D2D1_RECT_F ObjectBounds(const Obj& o) {
        if (o.kind != Kind::Step && o.kind != Kind::Callout && o.kind != Kind::Text)
            return LocalBounds(o, DWrite());
        auto& entry = labelBounds_[o.id];
        if (entry.first != o.rev) entry = {o.rev, LocalBounds(o, DWrite())};
        return entry.second;
    }
    Handles HandlesFor(const Obj& o, const D2D1_MATRIX_3X2_F& sToT) {
        Handles h;
        D2D1_MATRIX_3X2_F m = o.toS * sToT;
        if ((o.kind == Kind::Line || o.kind == Kind::Arrow) && o.pts.size() >= 2) {
            h.line = true;
            h.pts = {Apply(m, o.pts[0]), Apply(m, o.pts[1])};
            h.ids = {0, 1};
            for (int i = 0; i < 4; ++i) h.quad[i] = h.pts[i / 2];
            return h;
        }
        D2D1_RECT_F b = ObjectBounds(o);
        D2D1_POINT_2F c[4] = {{b.left, b.top}, {b.right, b.top}, {b.right, b.bottom}, {b.left, b.bottom}};
        for (int i = 0; i < 4; ++i) h.quad[i] = Apply(m, c[i]);
        // ids: 0 TL 1 T 2 TR 3 R 4 BR 5 B 6 BL 7 L
        D2D1_POINT_2F local[8] = {{b.left, b.top}, {(b.left + b.right) / 2, b.top}, {b.right, b.top}, {b.right, (b.top + b.bottom) / 2},
                                  {b.right, b.bottom}, {(b.left + b.right) / 2, b.bottom}, {b.left, b.bottom}, {b.left, (b.top + b.bottom) / 2}};
        for (int i = 0; i < 8; ++i) {
            if ((o.kind == Kind::Text || o.kind == Kind::Step || o.kind == Kind::Callout || o.kind == Kind::Artwork) && (i & 1)) continue;   // text scales from the corners only
            h.pts.push_back(Apply(m, local[i]));
            h.ids.push_back(i);
        }
        return h;
    }
    void DrawSelection(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const D2D1_MATRIX_3X2_F& sToT) {
        Obj* o = SelObj();
        if (editId_) o = FindObj(editId_);
        if (!o) return;
        DrawSelectedObject(dc, br, sToT, o);
        for (uint32_t id : also_) if (Obj* other = FindObj(id)) DrawSelectedObject(dc, br, sToT, other);
    }
    void DrawSelectedObject(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const D2D1_MATRIX_3X2_F& sToT, Obj* o) {
        float s = Scale();
        const Theme& th = GetTheme();
        Handles h = HandlesFor(*o, sToT);
        D2D1_COLOR_F acc = th.accent;
        if (h.line && (o->locked || !also_.empty())) {
            br->SetColor(acc);
            dc->DrawLine(h.pts[0], h.pts[1], br, 2.f * s);
        }
        if (!h.line) {
            // No path allocation per selected object on every pointer move.
            for (int pass = 0; pass < 2; ++pass) {
                if (pass) br->SetColor(acc);
                else br->SetColor(D2D1::ColorF(0, 0, 0, .35f));
                for (int edge = 0; edge < 4; ++edge)
                    dc->DrawLine(h.quad[edge], h.quad[(edge+1)%4], br, (pass ? 1.5f : 3.f)*s);
            }
        }
        if (editId_ == o->id) DrawCaret(dc, br, *o, sToT);
        if (editId_ || o->locked || !also_.empty()) return;
        for (auto& p : h.pts) {
            float r = 5.f * s;
            br->SetColor(D2D1::ColorF(0, 0, 0, 0.3f));
            dc->FillEllipse(D2D1::Ellipse(p, r + 1.5f * s, r + 1.5f * s), br);
            br->SetColor(D2D1::ColorF(1, 1, 1, 1));
            dc->FillEllipse(D2D1::Ellipse(p, r, r), br);
            br->SetColor(acc);
            dc->DrawEllipse(D2D1::Ellipse(p, r, r), br, 1.5f * s);
        }
    }
    void DrawCaret(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const Obj& o, const D2D1_MATRIX_3X2_F& sToT) {
        ComPtr<IDWriteTextFormat> f;
        if (FAILED(DWrite()->CreateTextFormat(o.font.c_str(), nullptr, o.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, std::max(1.f, o.fontSize), L"", &f))) return;
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        std::wstring t = o.text.empty() ? std::wstring(L" ") : o.text;
        ComPtr<IDWriteTextLayout> l;
        if (FAILED(DWrite()->CreateTextLayout(t.c_str(), (UINT32)t.size(), f.Get(), 100000.f, 100000.f, &l))) return;
        FLOAT x = 0, y = 0;
        DWRITE_HIT_TEST_METRICS hm{};
        l->HitTestTextPosition((UINT32)std::min(caret_, o.text.size()), FALSE, &x, &y, &hm);
        if (o.text.empty()) x = 0;
        D2D1_MATRIX_3X2_F m = o.toS * sToT;
        D2D1_POINT_2F a = Apply(m, {o.pts[0].x + x, o.pts[0].y + y}), b = Apply(m, {o.pts[0].x + x, o.pts[0].y + y + hm.height});
        // blink
        bool on = std::fmod((NowMs() - caretT0_) / 530.0, 2.0) < 1.0;
        RequestAnimationFrame();
        if (!on) return;
        br->SetColor(o.color);
        dc->DrawLine(a, b, br, std::max(1.5f, o.fontSize * 0.06f * vs_));
    }

    // ============================================================ hit testing
    D2D1_MATRIX_3X2_F LocalToV(const Obj& o) { return o.toS * SToV(); }
    bool HitObj(const Obj& o, D2D1_POINT_2F v, float tolV) {
        D2D1_MATRIX_3X2_F inv = Inverse(LocalToV(o));
        D2D1_POINT_2F p = Apply(inv, v);
        float sc = std::sqrt(std::fabs(inv._11 * inv._22 - inv._12 * inv._21));   // V px -> local px
        float tol = tolV * sc;
        switch (o.kind) {
        case Kind::Pen: case Kind::Highlight: case Kind::Line: case Kind::Arrow: {
            float r = o.width / 2 + tol;
            if (o.kind == Kind::Arrow) r += o.width;
            if (o.pts.size() == 1) return Dist2Seg(p, o.pts[0], o.pts[0]) <= r * r;
            for (size_t i = 1; i < o.pts.size(); ++i) if (Dist2Seg(p, o.pts[i - 1], o.pts[i]) <= r * r) return true;
            return false;
        }
        default: {
            D2D1_RECT_F b = ObjectBounds(o);
            return p.x >= b.left - tol && p.x <= b.right + tol && p.y >= b.top - tol && p.y <= b.bottom + tol;
        }
        }
    }
    Obj* HitTop(D2D1_POINT_2F v, float tolV) {
        for (int layer = 2; layer >= 0; --layer)
            for (auto i = st_.objs.rbegin(); i != st_.objs.rend(); ++i)
                if (Layer(*i) == layer && HitObj(*i, v, tolV)) return &*i;
        return nullptr;
    }
    int HitHandle(D2D1_POINT_2F px) {
        Obj* o = SelObj();
        if (!o || o->locked || !also_.empty() || editId_) return -1;
        D2D1_MATRIX_3X2_F sToCanvas = SToV() * VToCanvas();
        Handles h = HandlesFor(*o, sToCanvas);
        float r = 9.f * Scale();
        for (size_t i = 0; i < h.pts.size(); ++i)
            if (std::hypot(px.x - h.pts[i].x, px.y - h.pts[i].y) <= r) return h.ids[i];
        return -1;
    }
    int HitCrop(D2D1_POINT_2F px) {   // 0..7 handles (TL T TR R BR B BL L), 8 inside, -1 outside
        D2D1_RECT_F r = CropRectPx(VToCanvas());
        float t = 12.f * Scale();
        bool nl = std::fabs(px.x - r.left) <= t, nr = std::fabs(px.x - r.right) <= t;
        bool nt = std::fabs(px.y - r.top) <= t, nb = std::fabs(px.y - r.bottom) <= t;
        bool inX = px.x > r.left - t && px.x < r.right + t, inY = px.y > r.top - t && px.y < r.bottom + t;
        if (nl && nt) return 0;
        if (nr && nt) return 2;
        if (nr && nb) return 4;
        if (nl && nb) return 6;
        if (nt && inX) return 1;
        if (nr && inY) return 3;
        if (nb && inX) return 5;
        if (nl && inY) return 7;
        if (px.x > r.left && px.x < r.right && px.y > r.top && px.y < r.bottom) return 8;
        return -1;
    }

    // ============================================================ mouse
    enum class Drag { None, Pan, Create, Move, Handle, CropNew, CropMove, CropHandle };

    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        if (!Ready()) return nullptr;
        D2D1_POINT_2F px{pt.x * Scale(), pt.y * Scale()};
        if (drag_ == Drag::Pan || spaceDown_) return LoadCursorW(nullptr, IDC_SIZEALL);
        int t = CurrentTool();
        auto sizeCursor = [](int h) {
            static const LPCWSTR c[] = {IDC_SIZENWSE, IDC_SIZENS, IDC_SIZENESW, IDC_SIZEWE, IDC_SIZENWSE, IDC_SIZENS, IDC_SIZENESW, IDC_SIZEWE};
            return LoadCursorW(nullptr, c[h & 7]);
        };
        if (cropMode_) {
            int h = drag_ == Drag::CropHandle ? cropHandle_ : HitCrop(px);
            if (h >= 0 && h < 8) return sizeCursor(h);
            if (h == 8 || drag_ == Drag::CropMove) return LoadCursorW(nullptr, IDC_SIZEALL);
            return LoadCursorW(nullptr, IDC_CROSS);
        }
        if (drag_ == Drag::Move) return LoadCursorW(nullptr, IDC_SIZEALL);
        int hh = HitHandle(px);
        if (hh >= 0) { Obj* o = SelObj(); return (o && (o->kind == Kind::Line || o->kind == Kind::Arrow)) ? LoadCursorW(nullptr, IDC_CROSS) : sizeCursor(hh); }
        if (t == tText) {
            Obj* o = HitTop(CanvasToV(px), 4 / vs_);
            return LoadCursorW(nullptr, o && o->kind == Kind::Text ? IDC_IBEAM : IDC_IBEAM);
        }
        if (t == tSelect) return HitTop(CanvasToV(px), 4 / vs_) ? LoadCursorW(nullptr, IDC_SIZEALL) : LoadCursorW(nullptr, IDC_ARROW);
        if (IsDrawTool(t)) {
            if (SelObj() && HitObj(*SelObj(), CanvasToV(px), 3 / vs_)) return LoadCursorW(nullptr, IDC_SIZEALL);
            return LoadCursorW(nullptr, IDC_CROSS);
        }
        return LoadCursorW(nullptr, IDC_ARROW);
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM w) override {
        if (original_) return true;
        if (!Ready()) return false;
        if (review_ || !suggestions_.empty()) {
            if (msg == WM_LBUTTONDOWN) { StartPan({pt.x*Scale(), pt.y*Scale()}); return true; }
            if (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONUP) return true;
        }
        D2D1_POINT_2F px{pt.x * Scale(), pt.y * Scale()};
        bool shift = (w & MK_SHIFT) != 0;
        switch (msg) {
        case WM_MOUSEWHEEL: {
            float notches = GET_WHEEL_DELTA_WPARAM(w) / 120.f;
            ZoomBy(std::pow(1.2f, notches), px);
            return true;
        }
        case WM_MBUTTONDOWN:
            StartPan(px);
            return true;
        case WM_LBUTTONDBLCLK: {
            Obj* o = HitTop(CanvasToV(px), 4 / vs_);
            if (o && !o->locked && o->kind == Kind::Text && !cropMode_) { BeginEdit(o->id, false, CanvasToV(px)); return true; }
            return CanvasMouse(WM_LBUTTONDOWN, pt, w);
        }
        case WM_LBUTTONDOWN:
            if (spaceDown_) { StartPan(px); return true; }
            if ((w & MK_CONTROL) && !cropMode_ && !editId_) {
                if (auto* o = HitTop(CanvasToV(px), 4 / vs_)) {
                    if (CurrentTool() != tSelect) SetTool(tSelect);
                    ToggleSelection(*o);
                }
                return true;
            }
            return Down(px, shift);
        case WM_MOUSEMOVE:
            if (drag_ != Drag::None) Move(px, shift);
            else Invalidate();
            return true;
        case WM_LBUTTONUP: case WM_MBUTTONUP:
            Up(px, shift);
            return true;
        case WM_RBUTTONUP:
            if (editId_ || drag_ != Drag::None || cropMode_) return false;
            ContextMenu(px);
            return true;
        }
        return false;
    }

    // Right-click on the picture: the object under the pointer, the picture's geometry, the tools, zoom, saving.
    void ContextMenu(D2D1_POINT_2F px) {
        if (Obj* o = HitTop(CanvasToV(px), 4 / vs_)) { if (!Selected(o->id)) { SelectOnly(o->id); RebuildPanel(); Invalidate(); } }
        else if (sel_) { SelectOnly(0); RebuildPanel(); Invalidate(); }
        enum : UINT { kDel = 1, kRotL, kRotR, kFlipH, kFlipV, kCrop, kAdjust, kResize, kBack, kZin, kZout, kFit, k100, kSave, kSaveAs };
        Menu m;
        constexpr UINT kCopyImage = 50, kPasteImage = 51;
        m.Add(kCopyImage, L"Copy image", keys::First(L"image.copy"));
        m.Add(kPasteImage, L"Paste image", keys::First(L"edit.clip_paste"));
        m.Separator();
        enum : UINT { kDup = 60, kLock, kFront, kRear, kArrange };
        if (SelObj()) {
            m.Add(kArrange, L"Arrange selection");
            m.Add(kDup, L"Duplicate", keys::First(L"edit.duplicate"));
            m.Add(kLock, SelectionLocked() ? L"Unlock" : L"Lock");
            if (!SelectionLocked()) {
                m.Add(kFront, L"Bring to front"); m.Add(kRear, L"Send to back");
                m.Add(kDel, L"Delete", L"Delete");
            }
            m.Separator();
        }
        m.Add(kRotL, L"Rotate left", keys::First(L"image.rotate_left"));
        m.Add(kRotR, L"Rotate right", keys::First(L"image.rotate_right"));
        m.Add(kFlipH, L"Flip horizontal");
        m.Add(kFlipV, L"Flip vertical");
        m.Separator();
        m.Add(kCrop, L"Crop", keys::First(L"edit.tool_crop"));
        m.Add(kAdjust, L"Adjust colours");
        m.Add(kResize, L"Resize");
        m.Add(kBack, L"Background and padding");
        m.Separator();
        m.Add(kZin, L"Zoom in", keys::First(L"zoom_in"));
        m.Add(kZout, L"Zoom out", keys::First(L"zoom_out"));
        m.Add(kFit, L"Zoom to fit", keys::First(L"zoom_fit"));
        m.Add(k100, L"Actual size (100%)", keys::First(L"zoom_100"));
        m.Separator();
        constexpr UINT kOptions = 100;
        m.Add(kOptions, L"Save options");
        if (!NewCopyOnly() || EditsInProject()) m.Add(kSave, SaveName(), keys::First(L"edit.save"));
        m.Add(kSaveAs, L"Save a copy…", keys::First(L"edit.save_as"));
        POINT sp;
        GetCursorPos(&sp);
        switch (m.Show(Hwnd(), sp)) {
        case kCopyImage: CopyImage(); break;
        case kPasteImage: PasteImage(); break;
        case kArrange: SetTool(tSelect); break;
        case kDup: Duplicate(); break;
        case kLock: SetLock(!SelectionLocked()); break;
        case kFront: Stack(true); break;
        case kRear: Stack(false); break;
        case kDel: DeleteSelection(); break;
        case kRotL: Rotate(false); break;
        case kRotR: Rotate(true); break;
        case kFlipH: Flip(true); break;
        case kFlipV: Flip(false); break;
        case kCrop: SetTool(tCrop); break;
        case kAdjust: SetTool(tAdjust); break;
        case kResize: SetTool(tResize); break;
        case kBack: SetTool(tBackground); break;
        case kZin: ZoomBy(1.25f, CanvasCenterPx()); break;
        case kZout: ZoomBy(1 / 1.25f, CanvasCenterPx()); break;
        case kFit: Fit(true); break;
        case k100: ZoomTo(1.f, CanvasCenterPx()); break;
        case kSave: Save(); break;
        case kOptions: SetTool(tSaveOpts); break;
        case kSaveAs: SaveAs(); break;
        }
    }

    void StartPan(D2D1_POINT_2F px) {
        drag_ = Drag::Pan;
        downPx_ = lastPx_ = px;
        anim_ = false;
        fit_ = false;
    }

    bool Down(D2D1_POINT_2F px, bool shift) {
        downPx_ = lastPx_ = px;
        D2D1_POINT_2F v = CanvasToV(px);
        int t = CurrentTool();
        if (cropMode_) {
            int h = HitCrop(px);
            cropStart_ = pend_;
            if (h >= 0 && h < 8) { drag_ = Drag::CropHandle; cropHandle_ = h; }
            else if (h == 8) drag_ = Drag::CropMove;
            else drag_ = Drag::CropNew;
            return true;
        }
        if (editId_) {
            Obj* e = FindObj(editId_);
            if (e && HitObj(*e, v, 4 / vs_)) { caret_ = CaretAt(*e, v); caretT0_ = NowMs(); return true; }
            FinishText();
            if (t != tText) return true;
        }
        // handles of the selection first
        int hh = HitHandle(px);
        if (hh >= 0) {
            before_ = st_;
            drag_ = Drag::Handle;
            handle_ = hh;
            if (Obj* o = SelObj()) { origObj_ = *o; origBounds_ = LocalBounds(*o, DWrite()); }
            return true;
        }
        if (t == tSelect || (IsDrawTool(t) && t != tText && SelObj() && HitObj(*SelObj(), v, 3 / vs_))) {
            Obj* o = (t == tSelect) ? HitTop(v, 4 / vs_) : SelObj();
            if (o) {
                if (!Selected(o->id)) { SelectOnly(o->id); RebuildPanel(); }
                if (SelectionLocked()) { Note(L"Unlock the selection to move it"); return true; }
                before_ = st_;
                drag_ = Drag::Move;
                moved_ = false;
                return true;
            }
            if (sel_) { SelectOnly(0); RebuildPanel(); }
            StartPan(px);   // drag on empty space pans
            return true;
        }
        if (t == tText) {
            Obj* o = HitTop(v, 4 / vs_);
            if (o && !o->locked && o->kind == Kind::Text) { BeginEdit(o->id, false, v); return true; }
            // new text box at the click, the first line centred vertically on the cursor
            Obj n = NewObj(Kind::Text, v);
            n.pts[0].y -= n.fontSize * 0.65f;
            before_ = st_;
            st_.objs.push_back(n);
            BeginEdit(n.id, true, v);
            return true;
        }
        if (IsDrawTool(t)) {
            live_ = NewObj(ToolKind(t), v);
            if (live_.kind == Kind::Step && !live_.step) { Note(L"No more step numbers available"); return true; }
            if (live_.kind != Kind::Pen && live_.kind != Kind::Highlight && live_.kind != Kind::Step)
                live_.pts.push_back(live_.pts[0]);
            liveActive_ = true;
            drag_ = Drag::Create;
            (void)shift;
            return true;
        }
        StartPan(px);
        return true;
    }

    Obj NewObj(Kind k, D2D1_POINT_2F v) {
        Obj o;
        o.id = nextId_++;
        o.rev = ++g_rev;
        o.kind = k;
        // Local space = the view space V (the picture as the user sees it, with its padding), anchored to S through toS.
        o.toS = Inverse(SToV());
        o.pts = {v};
        if (k == Kind::Step || k == Kind::Callout) {
            o.fontSize = labelSize_;
            o.color = labelColor_;
            if (k == Kind::Step) o.step = NextStep();
            else o.text = L"Label";
        } else if (k == Kind::Text) {
            o.color = textColor_; o.font = font_; o.fontSize = textSize_; o.bold = bold_; o.textBg = textBg_; o.width = 1;
        } else if (k == Kind::Redact) {
            o.redact = redact_; o.color = D2D1::ColorF(0, 0, 0);
        } else {
            Style& s = StyleFor(k);
            o.color = s.color; o.width = s.width; o.opacity = s.opacity; o.filled = s.filled;
        }
        return o;
    }

    void Move(D2D1_POINT_2F px, bool shift) {
        D2D1_POINT_2F v = CanvasToV(px), lv = CanvasToV(lastPx_);
        switch (drag_) {
        case Drag::Pan:
            cx_ -= (px.x - lastPx_.x) / vs_;
            cy_ -= (px.y - lastPx_.y) / vs_;
            break;
        case Drag::Create: {
            if (live_.kind == Kind::Step) live_.pts[0] = v;
            else if (live_.kind == Kind::Pen || live_.kind == Kind::Highlight) {
                D2D1_POINT_2F last = live_.pts.back();
                float minStep = 1.5f / vs_;
                if (std::hypot(v.x - last.x, v.y - last.y) >= minStep) live_.pts.push_back(v);
            } else {
                D2D1_POINT_2F a = live_.pts[0], b = v;
                if (shift) {
                    float dx = b.x - a.x, dy = b.y - a.y;
                    if (live_.kind == Kind::Line || live_.kind == Kind::Arrow) {
                        float ang = std::atan2(dy, dx), step = 3.14159265f / 4;
                        ang = std::round(ang / step) * step;
                        float len = std::hypot(dx, dy);
                        b = {a.x + std::cos(ang) * len, a.y + std::sin(ang) * len};
                    } else {
                        float m = std::max(std::fabs(dx), std::fabs(dy));
                        b = {a.x + (dx < 0 ? -m : m), a.y + (dy < 0 ? -m : m)};
                    }
                }
                live_.pts[1] = b;
            }
            live_.rev = ++g_rev;
            break;
        }
        case Drag::Move: {
            Obj* o = SelObj();
            if (!o) break;
            D2D1_POINT_2F dv{v.x - lv.x, v.y - lv.y};
            if (dv.x == 0 && dv.y == 0) break;
            for (auto& x : st_.objs) if (Selected(x.id)) MoveObject(x, dv);
            moved_ = true;
            break;
        }
        case Drag::Handle: DragHandle(v, shift); break;
        case Drag::CropNew: case Drag::CropMove: case Drag::CropHandle: DragCrop(px, shift); break;
        default: break;
        }
        lastPx_ = px;
        Invalidate();
    }

    void DragHandle(D2D1_POINT_2F v, bool shift) {
        Obj* o = SelObj();
        if (!o) return;
        D2D1_POINT_2F p = Apply(Inverse(LocalToV(*o)), v);   // mouse in local space
        if (o->kind == Kind::Line || o->kind == Kind::Arrow) {
            int i = handle_ ? 1 : 0;
            D2D1_POINT_2F a = o->pts[1 - i];
            if (shift) {
                float ang = std::atan2(p.y - a.y, p.x - a.x), step = 3.14159265f / 4, len = std::hypot(p.x - a.x, p.y - a.y);
                ang = std::round(ang / step) * step;
                p = {a.x + std::cos(ang) * len, a.y + std::sin(ang) * len};
            }
            o->pts[i] = p;
            o->rev = ++g_rev;
            return;
        }
        D2D1_RECT_F b = origBounds_;
        D2D1_RECT_F n = b;
        int h = handle_;
        if (h == 0 || h == 6 || h == 7) n.left = p.x;
        if (h == 2 || h == 3 || h == 4) n.right = p.x;
        if (h == 0 || h == 1 || h == 2) n.top = p.y;
        if (h == 4 || h == 5 || h == 6) n.bottom = p.y;
        bool corner = !(h & 1);
        if ((shift || o->kind == Kind::Artwork || o->kind == Kind::Text || o->kind == Kind::Step || o->kind == Kind::Callout) && corner && b.right > b.left && b.bottom > b.top) {   // keep proportions
            float kx = (n.right - n.left) / (b.right - b.left), ky = (n.bottom - n.top) / (b.bottom - b.top);
            float k = std::max(std::fabs(kx), std::fabs(ky));
            float w = (b.right - b.left) * k * (kx < 0 ? -1 : 1), hh = (b.bottom - b.top) * k * (ky < 0 ? -1 : 1);
            if (h == 0) { n.left = n.right - w; n.top = n.bottom - hh; }
            if (h == 2) { n.right = n.left + w; n.top = n.bottom - hh; }
            if (h == 4) { n.right = n.left + w; n.bottom = n.top + hh; }
            if (h == 6) { n.left = n.right - w; n.bottom = n.top + hh; }
        }
        *o = origObj_;
        o->rev = ++g_rev;
        if (o->kind == Kind::Text) {
            float k = std::fabs((n.bottom - n.top) / std::max(1e-3f, b.bottom - b.top));
            o->fontSize = std::clamp(origObj_.fontSize * k, 4.f, 4000.f);
            // keep the opposite corner in place
            D2D1_RECT_F nb = LocalBounds(*o, DWrite());
            float ax = (h == 0 || h == 6) ? b.right : b.left, ay = (h == 0 || h == 2) ? b.bottom : b.top;
            float bx = (h == 0 || h == 6) ? nb.right : nb.left, by = (h == 0 || h == 2) ? nb.bottom : nb.top;
            o->pts[0].x += ax - bx;
            o->pts[0].y += ay - by;
            return;
        }
        if (o->kind == Kind::Callout || o->kind == Kind::Step) {
            float k = std::fabs((n.bottom - n.top) / std::max(.001f, b.bottom - b.top));
            o->fontSize = std::clamp(origObj_.fontSize * k, 8.f, maxFont_);
            k = o->fontSize / origObj_.fontSize;
            const float x = h == 0 || h == 6 ? b.right : b.left, y = h == 0 || h == 2 ? b.bottom : b.top;
            for (auto& pt : o->pts) pt = {x + (pt.x - x)*k, y + (pt.y - y)*k};
            return;
        }
        float bw = b.right - b.left, bh = b.bottom - b.top;
        if (bw < 1e-3f || bh < 1e-3f) return;
        float kx = (n.right - n.left) / bw, ky = (n.bottom - n.top) / bh;
        for (auto& q : o->pts) { q.x = n.left + (q.x - b.left) * kx; q.y = n.top + (q.y - b.top) * ky; }
    }

    void DragCrop(D2D1_POINT_2F px, bool shift) {
        D2D1_SIZE_F f = FSize(src_, st_.g);
        D2D1_POINT_2F v = CanvasToV(px), v0 = CanvasToV(downPx_);
        float a = AspectValue(aspect_);
        if (shift && a == 0) {   // Shift = keep the current proportions
            a = (cropStart_.right - cropStart_.left) * f.width / std::max(1e-3f, (cropStart_.bottom - cropStart_.top) * f.height);
        }
        auto clampP = [&](D2D1_POINT_2F p) { return D2D1_POINT_2F{std::clamp(p.x, 0.f, f.width), std::clamp(p.y, 0.f, f.height)}; };
        D2D1_RECT_F r{cropStart_.left * f.width, cropStart_.top * f.height, cropStart_.right * f.width, cropStart_.bottom * f.height};
        const float minS = std::max(4.f, 16.f / vs_);
        auto fromAnchor = [&](D2D1_POINT_2F A, D2D1_POINT_2F M) {
            M = clampP(M);
            float dx = M.x - A.x, dy = M.y - A.y;
            float w = std::max(std::fabs(dx), minS), h = std::max(std::fabs(dy), minS);
            if (a > 0) {
                if (w / h > a) w = h * a; else h = w / a;
                float maxW = dx >= 0 ? f.width - A.x : A.x, maxH = dy >= 0 ? f.height - A.y : A.y;
                float k = std::min({1.f, maxW / std::max(w, 1e-3f), maxH / std::max(h, 1e-3f)});
                w *= k; h *= k;
            }
            float x0 = dx >= 0 ? A.x : A.x - w, y0 = dy >= 0 ? A.y : A.y - h;
            return D2D1_RECT_F{x0, y0, x0 + w, y0 + h};
        };
        if (drag_ == Drag::CropMove) {
            float dx = v.x - v0.x, dy = v.y - v0.y;
            float w = r.right - r.left, h = r.bottom - r.top;
            float l = std::clamp(r.left + dx, 0.f, f.width - w), t = std::clamp(r.top + dy, 0.f, f.height - h);
            r = {l, t, l + w, t + h};
        } else if (drag_ == Drag::CropNew) {
            r = fromAnchor(clampP(v0), v);
        } else {
            int h = cropHandle_;
            if (!(h & 1)) {   // corner: anchor = opposite corner
                D2D1_POINT_2F A{(h == 0 || h == 6) ? r.right : r.left, (h == 0 || h == 2) ? r.bottom : r.top};
                r = fromAnchor(A, v);
            } else {
                D2D1_POINT_2F m = clampP(v);
                if (h == 1) r.top = std::min(m.y, r.bottom - minS);
                if (h == 5) r.bottom = std::max(m.y, r.top + minS);
                if (h == 7) r.left = std::min(m.x, r.right - minS);
                if (h == 3) r.right = std::max(m.x, r.left + minS);
                if (a > 0) {   // edge with a fixed aspect: grow the other side around the centre
                    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
                    if (h == 1 || h == 5) {
                        float hh = r.bottom - r.top, w = hh * a;
                        w = std::min(w, 2 * std::min(cx, f.width - cx));
                        hh = w / a;
                        if (h == 1) r.top = r.bottom - hh; else r.bottom = r.top + hh;
                        r.left = cx - w / 2; r.right = cx + w / 2;
                    } else {
                        float w = r.right - r.left, hh = w / a;
                        hh = std::min(hh, 2 * std::min(cy, f.height - cy));
                        w = hh * a;
                        if (h == 7) r.left = r.right - w; else r.right = r.left + w;
                        r.top = cy - hh / 2; r.bottom = cy + hh / 2;
                    }
                }
            }
        }
        pend_ = {std::clamp(r.left / f.width, 0.f, 1.f), std::clamp(r.top / f.height, 0.f, 1.f),
                 std::clamp(r.right / f.width, 0.f, 1.f), std::clamp(r.bottom / f.height, 0.f, 1.f)};
    }

    void Up(D2D1_POINT_2F px, bool shift) {
        if (drag_ != Drag::None && drag_ != Drag::Pan) Move(px, shift);
        Drag d = drag_;
        drag_ = Drag::None;
        switch (d) {
        case Drag::Create: {
            liveActive_ = false;
            bool ok = true;
            float minV = 3.f / vs_;
            if (live_.kind == Kind::Callout && std::hypot(live_.pts[1].x - live_.pts[0].x, live_.pts[1].y - live_.pts[0].y) < minV) {
                live_.pts[1].x = live_.pts[0].x + 3 * live_.fontSize;
                live_.pts[1].y = live_.pts[0].y - live_.fontSize;
            }
            if (live_.kind != Kind::Pen && live_.kind != Kind::Highlight && live_.kind != Kind::Step)
                ok = std::hypot(live_.pts[1].x - live_.pts[0].x, live_.pts[1].y - live_.pts[0].y) >= minV;
            if (!ok) {
                // a click without a drag: select what's under it instead (handy while drawing)
                Obj* o = HitTop(CanvasToV(px), 4 / vs_);
                SelectOnly(o ? o->id : 0);
                RebuildPanel();
                break;
            }
            State b = st_;
            st_.objs.push_back(live_);
            SelectOnly(live_.id);
            Commit(KindName(live_.kind), b);
            RebuildPanel();
            break;
        }
        case Drag::Move:
            if (moved_) Commit(L"Move", before_);
            break;
        case Drag::Handle: Commit(L"Resize shape", before_); break;
        case Drag::CropNew: case Drag::CropMove: case Drag::CropHandle: PutCrop(CropPixels()); break;
        default: break;
        }
        if (d == Drag::Move || d == Drag::Handle) { before_ = {}; origObj_ = {}; }
        Invalidate();
    }

    // ============================================================ text editing
    size_t CaretAt(const Obj& o, D2D1_POINT_2F v) {
        D2D1_POINT_2F p = Apply(Inverse(LocalToV(o)), v);
        ComPtr<IDWriteTextFormat> f;
        ComPtr<IDWriteTextLayout> l;
        if (FAILED(DWrite()->CreateTextFormat(o.font.c_str(), nullptr, o.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, std::max(1.f, o.fontSize), L"", &f)))
            return o.text.size();
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (o.text.empty() || FAILED(DWrite()->CreateTextLayout(o.text.c_str(), (UINT32)o.text.size(), f.Get(), 100000.f, 100000.f, &l))) return 0;
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS hm{};
        l->HitTestPoint(p.x - o.pts[0].x, p.y - o.pts[0].y, &trailing, &inside, &hm);
        return std::min<size_t>(o.text.size(), hm.textPosition + (trailing ? 1 : 0));
    }
    void BeginEdit(uint32_t id, bool isNew, D2D1_POINT_2F v) {
        if (!isNew) before_ = st_;
        editId_ = id;
        editNew_ = isNew;
        SelectOnly(id);
        Obj* o = FindObj(id);
        caret_ = o ? (isNew ? 0 : CaretAt(*o, v)) : 0;
        caretT0_ = NowMs();
        if (CurrentTool() != tText && CurrentTool() != tSelect) SetTool(tText);
        RebuildPanel();
        Invalidate();
    }
    bool CommitTyping() override { FinishText(); return true; }
    void FinishText() {
        if (!editId_) return;
        uint32_t id = editId_;
        editId_ = 0;
        Obj* o = FindObj(id);
        if (!o) return;
        if (o->text.find_first_not_of(L" \n") == std::wstring::npos) {   // empty: drop it, no history entry
            st_.objs.erase(std::remove_if(st_.objs.begin(), st_.objs.end(), [id](const Obj& x) { return x.id == id; }), st_.objs.end());
            if (!editNew_) Commit(L"Delete text", before_);
            SelectOnly(0);
        } else {
            bool changed = editNew_;
            if (!changed) { for (auto& b : before_.objs) if (b.id == id) changed = b.text != o->text || b.fontSize != o->fontSize; }
            if (changed) Commit(editNew_ ? L"Text" : L"Edit text", before_);
        }
        RebuildPanel();
        Invalidate();
    }
    void TextInsert(const std::wstring& s) {
        Obj* o = FindObj(editId_);
        if (!o) return;
        caret_ = std::min(caret_, o->text.size());
        o->text.insert(caret_, s);
        caret_ += s.size();
        o->rev = ++g_rev;
        caretT0_ = NowMs();
    }
    bool TextKey(UINT vk, bool ctrl, bool shift) {
        Obj* o = FindObj(editId_);
        if (!o) { editId_ = 0; return false; }
        caretT0_ = NowMs();
        if (vk == VK_ESCAPE || (vk == VK_RETURN && ctrl)) { FinishText(); return true; }
        if (ctrl && vk == 'V') {
            auto s = doc::ClipboardText(Hwnd());
            s.erase(std::remove(s.begin(), s.end(), L'\r'), s.end());
            if (!s.empty()) TextInsert(s);
            return true;
        }
        if (ctrl) { FinishText(); return false; }   // Ctrl+S / Ctrl+Z ... act on the finished text
        size_t& c = caret_;
        c = std::min(c, o->text.size());
        switch (vk) {
        case VK_BACK: if (c > 0) { o->text.erase(c - 1, 1); --c; o->rev = ++g_rev; } return true;
        case VK_DELETE: if (c < o->text.size()) { o->text.erase(c, 1); o->rev = ++g_rev; } return true;
        case VK_LEFT: if (c > 0) --c; return true;
        case VK_RIGHT: if (c < o->text.size()) ++c; return true;
        case VK_HOME: { size_t n = o->text.rfind(L'\n', c ? c - 1 : 0); c = (n == std::wstring::npos || c == 0) ? 0 : n + 1; return true; }
        case VK_END: { size_t n = o->text.find(L'\n', c); c = n == std::wstring::npos ? o->text.size() : n; return true; }
        }
        (void)shift;
        return true;   // everything else arrives as WM_CHAR (and must not switch tools)
    }

    bool OnChar(wchar_t ch) override {
        if (!editId_) return false;
        if (ch == L'\r') { TextInsert(L"\n"); return true; }
        if (ch == L'\t') { TextInsert(L"    "); return true; }
        if (ch < 32) return true;
        TextInsert(std::wstring(1, ch));
        return true;
    }

    // ============================================================ keyboard
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!Ready()) return false;
        if (drag_ != Drag::None) { if (vk == VK_ESCAPE) CancelDrag(); return true; }
        if (editId_) return TextKey(vk, ctrl, shift);
        if (vk == VK_ESCAPE && (review_ || !suggestions_.empty())) {
            ClearPrivacy(); Fit(false); RebuildPanel(); return true;
        }
        if (original_) {
            if (vk == VK_ESCAPE) Compare(false);
            return true;
        }
        if (keys::Is(L"image.copy", vk, ctrl, shift)) { if (!keys::IsRepeat()) CopyImage(); return true; }
        if (keys::Is(L"edit.clip_paste", vk, ctrl, shift)) { if (!keys::IsRepeat()) PasteImage(); return true; }
        if (keys::Is(L"edit.image_original", vk, ctrl, shift)) {
            if (!keys::IsRepeat()) Compare(true, vk);
            return true;
        }
        if (keys::Is(L"edit.image_zoom_selection", vk, ctrl, shift)) { ZoomSelection(); return true; }
        if (vk == VK_SPACE && !ctrl) { spaceDown_ = true; return true; }
        if (cropMode_) {
            if (vk == VK_RETURN) { ApplyCrop(); SetTool(tSelect); return true; }
            if (vk == VK_ESCAPE) {
                bool pending = !(pend_.left == st_.g.crop.left && pend_.top == st_.g.crop.top && pend_.right == st_.g.crop.right &&
                                 pend_.bottom == st_.g.crop.bottom);
                pend_ = st_.g.crop;
                aspect_ = 0;
                if (!pending) SetTool(tSelect);
                else Note(L"Crop cancelled");
                RebuildPanel();
                return true;
            }
        }
        if (keys::Is(L"image.rotate_right", vk, ctrl, shift)) { Rotate(true); return true; }
        if (keys::Is(L"image.rotate_left", vk, ctrl, shift)) { Rotate(false); return true; }
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { ZoomBy(1.25f, CanvasCenterPx()); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { ZoomBy(1 / 1.25f, CanvasCenterPx()); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Fit(true); return true; }
        if (keys::Is(L"zoom_100", vk, ctrl, shift)) { ZoomTo(1.f, CanvasCenterPx()); return true; }
        if (Obj* o = SelObj()) {
            if (vk == VK_DELETE || vk == VK_BACK) { DeleteSelection(); return true; }
            if (vk == VK_ESCAPE) { SelectOnly(0); RebuildPanel(); return true; }
            if (keys::Is(L"edit.duplicate", vk, ctrl, shift)) { if (!keys::IsRepeat()) Duplicate(); return true; }
            if (SelectionLocked()) return false;
            if (vk == VK_RETURN && also_.empty() && o->kind == Kind::Text) { BeginEdit(o->id, false, {0, 0}); caret_ = o->text.size(); return true; }
            if (!ctrl && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
                float step = (shift ? 10.f : 1.f);
                D2D1_POINT_2F dv{vk == VK_LEFT ? -step : vk == VK_RIGHT ? step : 0.f, vk == VK_UP ? -step : vk == VK_DOWN ? step : 0.f};
                State b = st_;
                for (auto& x : st_.objs) if (Selected(x.id)) MoveObject(x, dv);
                Commit(L"Nudge", b);
                return true;
            }
        }
        return false;
    }
    bool OnKeyUp(UINT vk) override {
        if (originalKey_ && vk == originalKey_) { Compare(false); return true; }
        if (vk == VK_SPACE) { spaceDown_ = false; return true; }
        return false;
    }

    void DeleteSelection() {
        if (!sel_ || SelectionLocked()) return;
        State b = st_;
        std::erase_if(st_.objs, [this](const Obj& x) { return Selected(x.id); });
        SelectOnly(0);
        Commit(L"Delete", b);
        RebuildPanel();
    }

    // ============================================================ finished pixels / artwork
    void CopyImage() {
        if (!Ready() || JobRunning()) { Note(L"Wait for the image to finish loading"); return; }
        if (drag_ != Drag::None || original_) return;
        FinishText();
        if (cropMode_ && !(pend_.left == st_.g.crop.left && pend_.top == st_.g.crop.top &&
                           pend_.right == st_.g.crop.right && pend_.bottom == st_.g.crop.bottom)) {
            Note(L"Apply or cancel the pending crop before copying"); return;
        }
        auto job = std::make_shared<SaveJob>();
        job->srcPath = srcPath_;
        job->src = src_;
        job->st = st_;
        auto wic = WIC();
        auto hwnd = Hwnd();
        auto opened = sourceRevision_;
        // Don't displace a newer copy made elsewhere while this render was in flight.
        DWORD sequence = TestMode() ? 0 : GetClipboardSequenceNumber();
        RunJob(L"Copying image", [wic, hwnd, opened, job, sequence](Job& j, std::wstring& err) {
            if (opened.Valid() && !opened.Matches(ReadEditFileRevision(job->srcPath))) {
                err = L"The original changed. Reopen it before copying."; return false;
            }
            return CopyFinishedImage(wic, hwnd, sequence, *job, j, err);
        }, [this](bool ok, bool cancelled, const std::wstring& err) {
            if (!cancelled) Note(ok ? L"Copied the finished image" : err, !ok);
        });
    }

    std::vector<std::weak_ptr<const Artwork>> artwork_;
    void PasteImage(const std::wstring& path = {}, D2D1_POINT_2F drop = {}) {
        if (!Ready() || JobRunning()) { Note(L"Wait for the image to finish loading"); return; }
        if (cropMode_ || editId_ || original_ || review_ || !suggestions_.empty() || drag_ != Drag::None) {
            Note(L"Finish the current edit before adding artwork"); return;
        }
        auto art = std::make_shared<Artwork>();
        auto wic = WIC();
        auto hwnd = Hwnd();
        size_t budget = 32u << 20;
        std::erase_if(artwork_, [](const auto& ref) { return ref.expired(); });
        for (const auto& ref : artwork_) if (auto data = ref.lock()) budget -= data->pixels.size();
        auto center = CanvasToV(path.empty() ? CanvasCenterPx() : D2D1_POINT_2F{drop.x * Scale(), drop.y * Scale()});
        RunJob(L"Adding artwork", [wic, hwnd, path, art, budget](Job& j, std::wstring& err) {
            return ReadArtwork(wic, hwnd, path, budget, *art, j, err);
        }, [this, art, center](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled) return;
            if (!ok) { Note(err, true); return; }
            auto frame = VSize();
            float k = std::min({1.f, frame.width / art->w, frame.height / art->h});
            float w = art->w*k, h = art->h*k;
            float x = std::clamp(center.x - w/2, 0.f, std::max(0.f, frame.width - w));
            float y = std::clamp(center.y - h/2, 0.f, std::max(0.f, frame.height - h));
            auto obj = NewObj(Kind::Artwork, {x, y});
            obj.pts.push_back({x+w, y+h});
            obj.art = art;
            obj.opacity = 1.f;
            State before = st_;
            artwork_.push_back(art);
            st_.objs.push_back(std::move(obj));
            SelectOnly(st_.objs.back().id);
            Commit(L"Add artwork", before);
            SetTool(tSelect);
            RebuildPanel();
            Invalidate();
        });
    }

    void OnDropFiles(const std::vector<std::wstring>& files, D2D1_POINT_2F pt) override {
        if (files.size() != 1 || files.front().empty()) { Note(L"Drop one still image at a time"); return; }
        PasteImage(files.front(), pt);
    }

#include "edit/edit_image_project_ui.h"

    // ============================================================ saving
    std::vector<SaveFormat> SaveFormats() override {
        std::vector<SaveFormat> v;
        for (auto& e : Encoders()) {
            SaveFormat f{e.label, e.exts};
            if (e.quality) {
                f.optionLabel = e.container == GUID_ContainerFormatJpeg ? L"JPEG quality" : L"Quality";
                f.options.push_back(FitBytes() > 0 ? L"Fit in " + FormatSize(FitBytes()) : Format(L"As in Save options (%d)", saveQ_));
                f.options.insert(f.options.end(), {L"100 - best", L"95", L"92", L"85", L"75", L"60 - smallest"});
                f.defaultOption = 0;
            }
            v.push_back(f);
        }
        return v;
    }
    int FormatForExt(const std::wstring& ext) override {
        if (IsRawExtension(ext)) return -1;   // RAW is never overwritten
        return EncoderForExt(ext);
    }
    std::wstring SuggestedSaveName() override {
        std::wstring n = FileName();
        size_t d = n.find_last_of(L'.');
        std::wstring stem = d == std::wstring::npos ? n : n.substr(0, d);
        int f = FormatForExt(Ext());
        std::wstring ext = f >= 0 ? Ext() : L"jpg";
        if (f < 0 && (src_.alpha || st_.g.pad.NeedsAlpha())) ext = L"png";
        if (saveFmt_ >= 0 && saveFmt_ < (int)Encoders().size() && saveFmt_ != f) {   // a format picked in Save options
            std::wstring e = Encoders()[saveFmt_].exts;
            ext = e.substr(0, e.find(L';'));
        }
        return stem + L" (edited)." + ext;
    }

    // What replacing the file loses for good. (Decoded by FFmpeg: the working copy is always 16-bit, so go by the format.)
    std::wstring ConfirmSaveText() override {
        const std::wstring x = Ext();
        const bool light = x == L"exr" || x == L"hdr" || x == L"pic";
        std::wstring s;
        if (light) s = L"Brightness above white is cut off and colours are saved from 8 bits.";
        else if (decodedTmp_.empty() ? src_.deep : x == L"dpx") s = L"This picture has more than 8 bits per colour and becomes an 8-bit one.";
        if (src_.cmyk) s += std::wstring(s.empty() ? L"" : L"\n") + L"Its print colours (CMYK) become RGB.";
        return s;
    }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!Ready()) { err = L"the image isn't loaded yet"; return {}; }
        if (r.overwrite && pages_ > 1) { err = L"this file has several pages. Save a copy instead."; return {}; }
        FinishText();
        if (cropMode_) ApplyCrop();
        auto job = std::make_shared<SaveJob>();
        job->srcPath = srcPath_;
        job->interactive = true;
        job->outPath = L"";   // set to the temp path by the work
        job->src = src_;
        job->st = st_;
        if (r.format < 0 || r.format >= (int)Encoders().size()) {
            err = L"Choose an available image format"; return {};
        }
        if (FitBytes() && Encoders()[SaveEncoder()].quality && !Encoders()[r.format].quality) {
            err = L"This format cannot fit a size target. Turn off Fit in or choose a lossy format."; return {};
        }
        job->encoder = r.format;
        int q = saveQ_;
        bool fromPanel = !(r.option > 0 && r.option < (int)std::size(kQualities));
        if (!fromPanel) q = kQualities[r.option];
        job->quality = q;
        if (fromPanel && Encoders()[r.format].quality) job->fitBytes = FitBytes();
        // A copied metadata block can include an unmasked embedded thumbnail.
        job->keepMetadata = !OmitSourceMetadata();
        if (job->keepMetadata) {
            job->stripPrivate = strip_;
            job->author = author_;
            job->copyright = copyright_;
        }
        job->result = std::make_shared<std::wstring>();
        lastResult_ = job->result;
        // Overwriting the file we decode from: keep a private copy of the original first, so later saves (and
        // undo) still start from the untouched pixels instead of re-applying the edits to the edited file.
        bool needCopy = r.overwrite && _wcsicmp(r.path.c_str(), srcPath_.c_str()) == 0;
        auto pending = std::make_shared<PendingOriginal>();
        pendingCopy_ = pending;
        return [job, wic = WIC(), pending, needCopy, opened = sourceRevision_, source = project_.sourcePath,
                original = project_.sourceRevision, decoded = !decodedTmp_.empty()](const std::wstring& tmpPath, Job& j, std::wstring& e) {
            auto unchanged = [&] {
                if (opened.Matches(ReadEditFileRevision(job->srcPath)) &&
                    (!decoded || original.Matches(ReadEditFileRevision(source)))) return true;
                e = L"Original changed. Reopen it and review the picture again.";
                return false;
            };
            if (!unchanged()) return false;
            if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_IMAGE_NO_ENCODER", nullptr, 0)) {
                e = L"Encoder unavailable. Choose another format."; return false;
            }
            SaveJob sj = *job;
            if (needCopy) {
                auto copy = EditTempPath(L"original", ExtOf(job->srcPath));
                if (!CopyFileW(job->srcPath.c_str(), copy.c_str(), TRUE)) { e = L"Could not back up the original"; return false; }
                pending->path = copy;
                pending->revision = ReadEditFileRevision(copy);
                if (!pending->revision.Valid()) { e = L"Could not verify the private original"; return false; }
                sj.srcPath = copy;
            }
            sj.outPath = tmpPath;
            if (!SaveFullResolution(wic, sj, j, e) || !unchanged() || j.Cancelled()) return false;
            auto staged = ReadEditFileRevision(tmpPath);
            if (!staged.Valid() || staged.size <= 0) { e = L"Could not verify the encoded size"; return false; }
            auto actual = FormatSize(uint64_t(staged.size));
            if (sj.fitBytes && uint64_t(staged.size) > sj.fitBytes) {
                if (actual == FormatSize(sj.fitBytes)) actual = Format(L"%llu bytes", (unsigned long long)staged.size);
                e = L"Target missed · " + actual + L" for a " + FormatSize(sj.fitBytes) + L" limit. Reduce dimensions or raise the limit.";
                return false;
            }
            if (sj.result) {
                auto quality = sj.result->substr(0, sj.result->find(L" · "));
                *sj.result = actual + (quality.empty() ? L"" : L" · " + quality);
            }
            j.Progress(1.f, actual);
            if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_IMAGE_CANCEL_FINAL", nullptr, 0)) j.Cancel();
            return !j.Cancelled();
        };
    }
    void OnSaved(const SaveRequest& r) override {
        savedOnce_ = true;
        separateOutput_ = true;
        if (lastResult_ && !lastResult_->empty()) Note(L"Saved " + NameOf(r.path) + L" · " + *lastResult_);
        lastResult_.reset();
        if (pendingCopy_ && !pendingCopy_->path.empty() && r.overwrite) {
            if (!origCopy_.empty()) DeleteFileW(origCopy_.c_str());
            if (!decodedTmp_.empty()) { DeleteFileW(decodedTmp_.c_str()); decodedTmp_.clear(); }
            origCopy_.swap(pendingCopy_->path);
            srcPath_ = origCopy_;
            sourceRevision_ = pendingCopy_->revision;
        }
        pendingCopy_.reset();
        if (CurrentTool() == tSaveOpts) {
            saveFmt_ = r.format;
            MarkEstimate();
            RebuildPanel();
        }
    }

    void OnClose() override {
        cache_.Reset();
        proxyBmp_.Reset();
        checker_.Reset();
        L_ = Loaded{};
        st_ = State{};
        live_ = Obj{};
        History().Clear();
        if (!decodedTmp_.empty()) DeleteFileW(decodedTmp_.c_str());
        if (!origCopy_.empty()) DeleteFileW(origCopy_.c_str());
        pendingCopy_.reset();
    }

    // ============================================================ tests
    D2D1_RECT_F TestArea() override { return frameDip_.right > frameDip_.left ? frameDip_ : EditorWindow::TestArea(); }
    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"motion") return Format(L"animated=%d fresh=%d ", int(animated_), int(NewCopyOnly())) +
            (animated_ ? animation_.Summary() : sequenceInfo_);
        if (cmd == L"question") return L"question: " + ConfirmSaveText();
        if (cmd == L"rotate_right") { Rotate(true); return L"ok"; }
        if (cmd == L"rotate_left") { Rotate(false); return L"ok"; }
        if (cmd == L"flip_h") { Flip(true); return L"ok"; }
        if (cmd == L"flip_v") { Flip(false); return L"ok"; }
        if (cmd == L"fit") { Fit(false); return L"ok"; }
        if (cmd == L"zoom100") { ZoomTo(1.f, CanvasCenterPx()); return L"ok"; }
        if (cmd == L"deselect") { FinishText(); SelectOnly(0); RebuildPanel(); return L"ok"; }
        if (cmd.rfind(L"select:", 0) == 0) {
            size_t i = (size_t)_wtoi(cmd.c_str() + 7);
            if (i < st_.objs.size()) { SelectOnly(st_.objs[i].id); RebuildPanel(); return L"ok"; }
            return L"FAIL no object";
        }
        if (cmd == L"info") return Info();
        if (cmd.rfind(L"project_write:", 0) == 0) { WriteImageProject(cmd.substr(14), false, {}); return L"ok"; }
        if (cmd.rfind(L"project_read:", 0) == 0) { OpenImageProject(cmd.substr(13)); return L"ok"; }
        if (cmd == L"project_tick") { ScheduleRecovery(0); OnRecoveryTimer(); return L"ok"; }
        if (cmd == L"project_status") return Format(L"project %d recovery %d available %d owned %d restored %d",
            int(EditsInProject()), int(recoveryOn_), int(project_.recoveryRevision.Valid()), int(ownsBackup_), int(recovered_));
        if (cmd == L"review") {
            auto b = suggestions_.empty() ? D2D1_RECT_F{} : suggestions_[region_];
            return Format(L"review %d lines %zu box %.1f,%.1f,%.1f,%.1f", int(bool(review_)), suggestions_.size(), b.left, b.top, b.right, b.bottom);
        }
        if (cmd == L"objects") {
            std::wstring log = Format(L"selection %zu", sel_ ? 1 + also_.size() : 0);
            for (const auto& obj : st_.objs) {
                auto b = ViewBox(obj);
                log += Format(L" | %u:%s:%d:%d [%.1f,%.1f,%.1f,%.1f]", obj.id, KindName(obj.kind).c_str(), obj.step,
                              int(obj.locked), b.left, b.top, b.right, b.bottom);
            }
            return log;
        }
        if (cmd.rfind(L"clip_test:", 0) == 0 && TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD", nullptr, 0)) {
            SetEnvironmentVariableW(L"PLUTO_TEST_IMAGE_DIB", cmd == L"clip_test:dib" ? L"1" : nullptr);
            SetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD_FAIL", cmd == L"clip_test:busy" ? L"1" : nullptr);
            return L"ok";
        }
        if (cmd == L"crop_box") {
            auto b = CropPixels();
            auto g = st_.g; g.crop = pend_;
            auto out = OutSize(src_, g);
            return Format(L"box %d,%d %dx%d output %ux%u", b.x, b.y, b.w, b.h, out.width, out.height);
        }
        // Test commands: adj:<name>=<v> (brightness contrast exposure saturation vibrance hue sharpen blur tint levels bw),
        // pad:<aspect|margin|bg|radius|color>=<v>, save:<q=..|fit=KB|strip=0/1|author=..|copyright=..|format=ext>, estimate
        if (cmd.rfind(L"adj:", 0) == 0) return TestAdjust(cmd.substr(4));
        if (cmd.rfind(L"pad:", 0) == 0) return TestPad(cmd.substr(4));
        if (cmd.rfind(L"save:", 0) == 0) return TestSaveOpt(cmd.substr(5));
        if (cmd == L"inspection") return Format(L"inspection %u bins %zu %s", inspectionRuns_, histogram_.size(), EstimateText().c_str());
        if (cmd == L"estimate") return Format(L"estimate %llu bytes (%s)%s", (unsigned long long)estBytes_, FormatSize(estBytes_).c_str(),
                                              estRunning_ || estWanted_ ? L" pending" : L"");
        if (cmd.rfind(L"expect:", 0) == 0) {
            std::wstring e = cmd.substr(7);
            D2D1_SIZE_U o = OutSize(src_, st_.g);
            if (e.starts_with(L"original=")) return original_ == (e.substr(9) == L"1") ? L"PASS original" : L"FAIL original";
            if (e.rfind(L"strip=", 0) == 0) return (strip_ == (e[6] == L'1') ? L"PASS strip " : L"FAIL strip ") + std::to_wstring(strip_);
            if (e == L"privacy") return Format(L"gps %d camera %d", L_.gps, L_.camera);
            if (e.rfind(L"size=", 0) == 0) {
                std::wstring want = e.substr(5), got = Format(L"%ux%u", o.width, o.height);
                return (want == got ? L"PASS size " : L"FAIL size ") + got;
            }
            if (e.rfind(L"objects=", 0) == 0) {
                int want = _wtoi(e.c_str() + 8);
                return (want == (int)st_.objs.size() ? L"PASS objects " : L"FAIL objects ") + std::to_wstring(st_.objs.size());
            }
            if (e.rfind(L"text=", 0) == 0) {
                for (auto& x : st_.objs) if (x.kind == Kind::Text && x.text == e.substr(5)) return L"PASS text";
                return L"FAIL text";
            }
            return L"FAIL unknown expectation " + e;
        }
        return L"unknown command " + cmd;
    }
    static bool SplitKV(const std::wstring& s, std::wstring& k, std::wstring& v) {
        size_t eq = s.find(L'=');
        if (eq == std::wstring::npos) return false;
        k = s.substr(0, eq);
        v = s.substr(eq + 1);
        return true;
    }
    static D2D1_COLOR_F HexColor(const std::wstring& v) { return Rgb((uint32_t)wcstoul(v.c_str() + (v[0] == L'#'), nullptr, 16)); }
    std::wstring TestAdjust(const std::wstring& a) {
        std::wstring k, v;
        if (!SplitKV(a, k, v)) return L"FAIL adj:<name>=<value>";
        State b = st_;
        float f = (float)_wtof(v.c_str());
        if (k == L"brightness") st_.a.brightness = f; else if (k == L"contrast") st_.a.contrast = f;
        else if (k == L"exposure") st_.a.exposure = f; else if (k == L"saturation") st_.a.saturation = f;
        else if (k == L"temperature") st_.a.temperature = f; else if (k == L"balance") st_.a.balanceTint = f;
        else if (k == L"highlights") st_.a.highlights = f; else if (k == L"shadows") st_.a.shadows = f;
        else if (k == L"vibrance") st_.a.vibrance = f; else if (k == L"hue") st_.a.hue = f;
        else if (k == L"sharpen") st_.a.sharpen = f; else if (k == L"blur") st_.a.blur = f;
        else if (k == L"bw") st_.a.bw = f != 0; else if (k == L"tint") st_.a.tintAmount = f;
        else if (k == L"tintcolor") st_.a.tint = HexColor(v);
        else if (k == L"levels") {
            st_.a.levels = f != 0;
            for (int c = 0; c < 3; ++c) { st_.a.lo[c] = st_.a.levels ? L_.lo[c] : 0.f; st_.a.hi[c] = st_.a.levels ? L_.hi[c] : 1.f; }
        } else return L"FAIL unknown adjustment " + k;
        Commit(L"Adjust " + k, b);
        RebuildPanel();
        return Format(L"ok levels lo %.3f %.3f %.3f hi %.3f %.3f %.3f", L_.lo[0], L_.lo[1], L_.lo[2], L_.hi[0], L_.hi[1], L_.hi[2]);
    }
    std::wstring TestPad(const std::wstring& a) {
        std::wstring k, v;
        if (!SplitKV(a, k, v)) return L"FAIL pad:<name>=<value>";
        float f = (float)_wtof(v.c_str());
        if (k == L"aspect") {
            size_t c = v.find(L':');
            float r = c == std::wstring::npos ? f : (float)(_wtof(v.c_str()) / std::max(0.001, _wtof(v.c_str() + c + 1)));
            ChangePad(L"Canvas shape", [r](Pad& x) { x.aspect = r; });
        } else if (k == L"margin") ChangePad(L"Margin", [f](Pad& x) { x.margin = f; });
        else if (k == L"radius") ChangePad(L"Corner radius", [f](Pad& x) { x.radius = f; });
        else if (k == L"bg") {
            PadBg bg = v == L"gradient" ? PadBg::Gradient : v == L"blur" ? PadBg::Blur : v == L"none" ? PadBg::Transparent : PadBg::Color;
            ChangePad(L"Background", [bg](Pad& x) { x.bg = bg; });
        } else if (k == L"color") { D2D1_COLOR_F c = HexColor(v); ChangePad(L"Background colour", [c](Pad& x) { x.color = c; }); }
        else if (k == L"end") { auto c = HexColor(v); ChangePad(L"Gradient end", [c](Pad& x) { x.endColor = c; }); }
        else return L"FAIL unknown pad setting " + k;
        D2D1_SIZE_U o = OutSize(src_, st_.g);
        return Format(L"ok out %ux%u", o.width, o.height);
    }
    std::wstring TestSaveOpt(const std::wstring& a) {
        std::wstring k, v;
        if (!SplitKV(a, k, v)) return L"FAIL save:<name>=<value>";
        if (k == L"q") saveQ_ = std::clamp(_wtoi(v.c_str()), 1, 100);
        else if (k == L"fit") { fitIdx_ = (int)std::size(kFitKB) - 1; fitCustomKB_ = _wtoi(v.c_str()); if (fitCustomKB_ <= 0) fitIdx_ = 0; }
        else if (k == L"strip") strip_ = v == L"1";
        else if (k == L"author") author_ = v;
        else if (k == L"copyright") copyright_ = v;
        else if (k == L"format") { int e = EncoderForExt(v); if (e < 0) return L"FAIL no encoder for " + v; saveFmt_ = e; }
        else return L"FAIL unknown save option " + k;
        MarkEstimate();
        RebuildPanel();
        return L"ok";
    }
    std::wstring Info() {
        D2D1_SIZE_U o = OutSize(src_, st_.g);
        return Format(L"src %ux%u orient %u alpha %d proxy %.3f | out %ux%u | q%d flip %d%d straighten %.1f crop %.3f,%.3f,%.3f,%.3f scale %.3f,%.3f | "
                      L"adj %.0f/%.0f/%.0f/%.2f | objs %zu sel %u | zoom %.3f%s",
                      src_.rawW, src_.rawH, src_.orient, src_.alpha ? 1 : 0, proxyScale_, o.width, o.height, st_.g.quarter, st_.g.flipH,
                      st_.g.flipV, st_.g.straighten, st_.g.crop.left, st_.g.crop.top, st_.g.crop.right, st_.g.crop.bottom, st_.g.sx,
                      st_.g.sy, st_.a.brightness, st_.a.contrast, st_.a.saturation, st_.a.exposure, st_.objs.size(), sel_, vs_,
                      fit_ ? L" fit" : L"");
    }

private:
    // file
    struct PendingOriginal {
        EditFileRevision revision;
        std::wstring path;
        ~PendingOriginal() { if (!path.empty()) DeleteFileW(path.c_str()); }
    };
    std::shared_ptr<PendingOriginal> pendingCopy_;
    std::wstring srcPath_, origCopy_;
    EditFileRevision sourceRevision_;
    std::wstring decodedTmp_;
    bool animated_ = false;
    UINT pages_ = 1;                          // a file with several pages is never replaced by its first one

    anim::Info animation_;
    std::wstring sequenceList_, sequenceInfo_;

    void MotionPanel(Panel& p) {
        if (animated_) {
            p.Section(L"Edit still · First image");
            p.Label(animation_.Summary());
            p.Label(L"Save a copy keeps only this picture. The timeline opens the original without still edits.");
            p.Buttons({{ui::Icon::Video, L"Edit animation", [this] { OpenAsAnimation(project_.sourcePath); }, true}});
            p.Label(L"MP4 loses transparency. Check frame timing and loop settings in Export.");
        } else if (LooksLikeFrame(project_.sourcePath)) {
            if (!sequenceInfo_.empty()) p.Label(sequenceInfo_);
            if (!sequenceList_.empty()) {
                p.Buttons({{ui::Icon::Video, L"Edit sequence", [this] { OpenAsAnimation(sequenceList_); }}});
            } else p.Buttons({{ui::Icon::Video, L"Check for sequence", [this] { CheckSequence(); }}});
        }
    }
    void CheckSequence() {
        auto result = std::make_shared<std::pair<std::wstring,std::wstring>>();
        RunJob(L"Looking for numbered frames", [path = project_.sourcePath, result](Job& job, std::wstring& err) {
            auto seq = DetectSequence(path, true);
            if (job.Cancelled()) return false;
            if (!seq || seq->count < 3) { err = L"No sequence of three or more frames found."; return false; }
            result->first = WriteSequenceList(*seq, 24);
            if (result->first.empty()) { err = L"Could not create the sequence list."; return false; }
            result->second = Format(L"%d frames · 24 fps · Frame %d", seq->count, seq->index+1);
            if (seq->missing) result->second += Format(L" · %lld missing, gaps skipped", seq->missing);
            return true;
        }, [this,result](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled) return;
            sequenceList_ = result->first;
            sequenceInfo_ = ok ? result->second : err;
            RebuildPanel(); Invalidate();
        });
    }
    void OpenAsAnimation(const std::wstring& path) {
        if (path.empty() || JobRunning()) return;
        RunJob(L"Checking animation tools", [path](Job& job, std::wstring& err) {
            if (av::FfmpegExe().empty() || av::FfprobeExe().empty() ||
                GetFileAttributesW((ExeDir()+L"\\libmpv-2.dll").c_str()) == INVALID_FILE_ATTRIBUTES) {
                err = L"Animation needs the playback and FFmpeg tools. You can still edit a picture.";
                return false;
            }
            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                err = L"The original or sequence is missing."; return false;
            }
            return !job.Cancelled();
        }, [this,path](bool ok, bool cancelled, const std::wstring& err) {
            if (cancelled) return;
            if (!ok) { Note(err, true); return; }
            for (const auto& d : AllEditors()) {
                if (wcscmp(d.name, L"edit.video") != 0) continue;
                EditorContext c;
                c.path = path;
                c.owner = Hwnd();
                c.onSaved = Context().onSaved;
                // Keep the original editor and its undo history open on return.
                if (d.open && d.open(c)) return;
            }
            Note(L"Could not open the animation timeline.", true);
        });
    }
    Loaded L_;
    SourceInfo src_;
    float proxyScale_ = 1;
    bool failed_ = false;
    ComPtr<ID2D1Bitmap1> proxyBmp_;
    ComPtr<ID2D1BitmapBrush> checker_;
    RenderCache cache_;
    // document
    State st_;
    uint32_t nextId_ = 1;
    std::unique_ptr<State> adjBefore_, styleBefore_, geoBefore_, padBefore_;
    // save options (not part of the picture; strip / author / copyright are undoable because they change the file)
    int saveFmt_ = -1, saveQ_ = 92, fitIdx_ = 0, fitCustomKB_ = 500;
    bool strip_ = false, savedOnce_ = false;
    std::wstring author_, copyright_;
    std::shared_ptr<std::wstring> lastResult_;
    // view
    float vs_ = 0, cx_ = 0, cy_ = 0;
    bool fit_ = true, anim_ = false, anchored_ = false;
    double a0_ = 0;
    float as0_ = 1, as1_ = 1;
    D2D1_POINT_2F ac0_{}, ac1_{}, anchorPx_{}, anchorV_{};
    D2D1_RECT_F frameDip_{};
    // interaction
    Drag drag_ = Drag::None;
    D2D1_POINT_2F downPx_{}, lastPx_{};
    bool spaceDown_ = false, moved_ = false, liveActive_ = false;
    Obj live_, origObj_;
    D2D1_RECT_F origBounds_{};
    State before_;
    uint32_t sel_ = 0;
    std::vector<uint32_t> also_;              // additional stable IDs, never pointers into the object vector
    int handle_ = -1;
    // crop
    bool cropMode_ = false;
    D2D1_RECT_F pend_{0, 0, 1, 1}, cropStart_{};
    int aspect_ = 0, cropHandle_ = -1;
    // text
    uint32_t editId_ = 0;
    bool editNew_ = false;
    size_t caret_ = 0;
    double caretT0_ = 0;
    // styles
    Style pen_{}, hl_{}, shape_{};
    float labelSize_ = 28;
    D2D1_COLOR_F labelColor_ = kPalette[0];
    D2D1_COLOR_F textColor_ = kPalette[0];
    std::wstring font_ = L"Segoe UI";
    float textSize_ = 32, maxWidth_ = 40, maxFont_ = 200;
    bool bold_ = true, textBg_ = false, lockAspect_ = true;
    Redact redact_ = Redact::Black;
};

// ================================================================================ registration
namespace {
const wchar_t* const kExts[] = {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"apng", L"bmp", L"dib", L"gif", L"tif", L"tiff", L"webp",
                                L"heic", L"heif", L"hif", L"avif", L"jxl", L"jxr", L"wdp", L"hdp", L"ico", L"cur", L"dds", L"psd",
                                L"cr2", L"cr3", L"crw", L"nef", L"nrw", L"arw", L"srf", L"sr2",
                                L"dng", L"orf", L"rw2", L"raf", L"pef", L"srw", L"x3f", L"3fr", L"erf", L"kdc", L"mos", L"mrw",
                                L"raw", L"rwl", L"iiq", L"ori", L"dcr",
                                // decoded by ffmpeg (see DecodeViaFfmpeg)
                                L"exr", L"dpx", L"cin", L"tga", L"icb", L"vda", L"vst", L"hdr", L"pic", L"pcx", L"sgi", L"rgb",
                                L"rgba", L"bw", L"ras", L"sun", L"im1", L"im8", L"im24", L"im32", L"xwd", L"pbm", L"pgm", L"ppm",
                                L"pnm", L"pam", L"pfm", L"phm", L"qoi", L"jp2", L"j2k", L"j2c", L"jpc", L"jpx", L"jpf", L"jph",
                                L"xbm", L"xpm", L"fits", L"fit", L"fts", L"pcd", L"wbmp"};
bool MatchImage(const FileInfo& f) {
    for (auto* e : kExts) if (f.ext == e) return true;
    return false;
}
} // namespace

void RegisterImageEditor() {
    RegisterEditor({L"edit.image", L"Images",
                    L"jpg jpeg jpe jfif png bmp dib gif tif tiff webp heic heif avif jxl ico cr2 cr3 crw nef nrw arw srf sr2 dng orf "
                    L"rw2 raf pef srw x3f 3fr erf kdc mos mrw raw rwl iiq ori dcr",
                    L"Crop (aspect presets), rotate, flip, straighten, resize, pen, highlighter, line, arrow, rectangle, ellipse, text, "
                    L"redact (black box / pixelate / blur), brightness / contrast / exposure / auto levels / saturation / vibrance / hue / "
                    L"black & white with a tint / sharpen / blur, background and padding (canvas shape, margin, colour or blurred, round "
                    L"corners); save as PNG, JPEG, WebP, AVIF, BMP, TIFF (+ HEIC when Windows has the encoder) with a quality, an "
                    L"estimated size, fit in a file size, location and camera data removed, author and copyright",
                    MatchImage,
                    [](const EditorContext& c) { return Launch(std::make_unique<ImageEditor>(), c); }});
}

} // namespace glimpse::edit
