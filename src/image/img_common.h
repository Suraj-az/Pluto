// Pluto image module - shared pieces: the zoom/pan view base class, WIC helpers and the
// animation composer (GIF / APNG / animated WebP).
#pragma once
#include "core/previewer.h"
#include "core/registry.h"
#include "core/util.h"
#include "core/menu.h"
#include "ui/ui.h"
#include "ui/overlay.h"
#include <d2d1_3.h>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::img {

// ---------------------------------------------------------------- text in images (img_ocr.cpp)
struct OcrWord {
    std::wstring text;
    D2D1_RECT_F box{};   // in the coordinates given by outW x outH
    int line = 0;
    float tilt = 0;      // of all the text, degrees clockwise: box has the size of the straightened word, around its real middle
};
// Reads the text of src turned rot quarter turns clockwise; boxes are scaled to outW x outH. Worker thread (MTA).
bool ReadText(IWICImagingFactory* f, IWICBitmapSource* src, int rot, double outW, double outH, const std::function<bool()>& cancelled,
              std::vector<OcrWord>& words, std::wstring& err, unsigned sideLimit = 6000);
std::wstring OcrText(const std::vector<OcrWord>& w, size_t first, size_t last);

// ---------------------------------------------------------------- view base
// Fit-to-window by default, wheel zoom around the cursor, drag to pan, double-click fit <-> 100%,
// rebindable key actions (zoom_*, image.*), checkerboard behind transparent content. Every view change is eased
// (zoom about a fixed point, rotation about the view centre). A floating zoom pill (overlay) gives
// the same with the mouse, and the right-click menu has Copy image / Rotate / Zoom / Play-Pause.
// Subclasses supply the natural size (physical pixels at 100%) and draw the content in
// "natural pixel" space with the given transform.
class ZoomView : public Previewer {
public:
    using Previewer::Previewer;

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override;
    void OnResize(const RECT& contentPx) override;
    bool OnKey(UINT vk, bool ctrl, bool shift) override;
    bool WantsKey(UINT vk) override { return (textOn_ || pickOn_) && vk == VK_ESCAPE; }   // Esc leaves text selection / the picker first
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wParam) override;
    HCURSOR CursorAt(D2D1_POINT_2F pt) override;
    void BuildMenu(Menu& m) override;
    void OnMenu(UINT id) override;
    void OnDeviceLost() override;
    void Close() override;   // subclasses: call ZoomView::Close() (drops the overlay)
    std::vector<double> SaveView() override;
    void RestoreView(const std::vector<double>& v) override;

protected:
    // Menu ids 1..99 belong to ZoomView; subclasses use 100+.
    static constexpr UINT kMenuSubBase = 100;

    void SetNaturalSize(int w, int h);
    bool HasNaturalSize() const { return natW_ > 0 && natH_ > 0; }
    int NaturalW() const { return natW_; }
    int NaturalH() const { return natH_; }
    // Screen pixels per natural pixel (1.0 = 100%) - the target of any running animation.
    double CurrentZoom() const { return fit_ ? FitZoom() : zoom_; }
    // What is on screen right now (differs from CurrentZoom while a zoom animation runs).
    double DisplayZoom() const { return dz_ > 0 ? dz_ : CurrentZoom(); }
    bool IsFit() const { return fit_; }
    int Rotation() const { return rot_; }   // view rotation, quarter turns clockwise
    // "6000 x 4000 - JPEG - 8.2 MB"; the zoom percentage is appended automatically.
    void SetStatusBase(std::wstring s);
    void UpdateStatus();
    // Short transient note appended to the status for ~2.5 s ("Copied to clipboard").
    void Note(const std::wstring& s);
    void RefreshPill();   // animation frame / state changed: redraw the zoom pill

    // Draw the content into the rect {0, 0, NaturalW, NaturalH}; dc already has transform m.
    virtual void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) = 0;
    virtual bool ContentHasAlpha() const { return false; }
    virtual bool SeeThrough() const { return ContentHasAlpha(); }   // some pixel really is transparent: offers the background
    virtual void OnViewChanged() {}          // zoom changed (UI thread)
    virtual void DropDeviceResources() {}
    // Animation hooks (animated GIF / APNG / WebP).
    virtual bool HasAnimation() const { return false; }
    virtual bool AnimationPaused() const { return false; }
    virtual void ToggleAnimation() {}
    virtual void StepAnimation(int dir) { (void)dir; }   // one frame, paused
    // Pixel art: how far "fit" may enlarge a small picture, in whole steps. 1 = never.
    virtual double PixelFit() const { return 1.0; }
    virtual void AnimationPosition(UINT& index, UINT& total) const { index = 0; total = 0; }
    // Clipboard / extra menu items.
    virtual void CopyImage() {}
    // Text in the image: what a worker gets the pixels from (unrotated, best resolution); null = not possible.
    virtual std::function<ComPtr<IWICBitmap>()> TextSource() { return nullptr; }
    virtual bool HasTextSource() { return TextSource() != nullptr; }   // asked for every frame
    virtual void AddMenuItems(Menu& m) { (void)m; }   // after the view items, before the host's
    virtual void OnSubMenu(UINT id) { (void)id; }      // ids >= kMenuSubBase

    // HQ cubic when shrinking, linear when moderately enlarging, nearest above 400%.
    static D2D1_INTERPOLATION_MODE PickInterpolation(double screenPxPerBitmapPx);

private:
    double FitZoom() const;
    double RotW() const { return (rot_ & 1) ? natH_ : natW_; }
    double RotH() const { return (rot_ & 1) ? natW_ : natH_; }
    void ViewSizeDip(double& w, double& h) const;
    void Clamp();
    bool CanPan() const;
    D2D1_MATRIX_3X2_F ViewMatrix(double kd, double ox, double oy, float extraDeg, D2D1_RECT_F* imageRectDip) const;
    void ZoomAt(D2D1_POINT_2F pt, double z, double animMs);
    void SetFit(double animMs);
    void StepZoom(int dir);
    void ToggleFitActual(D2D1_POINT_2F pt);
    void Rotate(bool clockwise);
    void StartAnim(double ms, float rotFromDeg = 0.f);
    void StopAnim() { animOn_ = false; }
    D2D1_POINT_2F ViewCenter() const;
    void DrawChecker(ID2D1DeviceContext* dc, double kd);
    // 3.0 background behind transparent pictures: only drawn, never part of the pixels. One choice until the preview closes.
    void DrawBackground(ID2D1DeviceContext* dc, double kd, const D2D1_RECT_F* imageDip);
    void PickBackground();
    void ChooseBackColor();
    void FillBackgrounds(Menu& m);
    // 2.6 colour picker: the loupe follows the pointer over the picture; a click copies the colour. The pixels come from
    // TextSource() (unrotated, best resolution, colour-managed to sRGB), read on a worker once per session.
    bool CanPick() { return HasNaturalSize() && !HasAnimation() && HasTextSource(); }
    void TogglePicker();
public:
    // The pixels changed (another layer shown...): text read and picker samples are stale.
    void PixelsChanged();
private:
    bool PickMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    bool SamplePick(D2D1_POINT_2F pt);
    void DrawPicker(ID2D1DeviceContext* dc);
    bool pickOn_ = false, pickLoading_ = false, pickHave_ = false;
    ComPtr<IWICBitmapSource> pickSrc_;   // 32bpp BGRA (straight alpha)
    UINT pickW_ = 0, pickH_ = 0;
    D2D1_POINT_2F pickPt_{};
    int pickX_ = 0, pickY_ = 0;          // sampled pixel in pickSrc_
    uint32_t pickPx_[81] = {};           // 9 x 9 around it, BGRA
    // text in the image
    bool CanReadText() { return HasNaturalSize() && HasTextSource(); }
    void ToggleText();
    void ReadTextNow();
    void DrawText(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m, double kd, const D2D1_RECT_F& image);
    int WordAt(D2D1_POINT_2F pt, bool nearest) const;
    D2D1::Matrix3x2F TiltAbout(float left, float top, double kd) const;   // how the (straight) word boxes lie on the picture
    D2D1_RECT_F WordRect(int i, float pad = 0) const;   // on screen (DIPs): painting and hit testing use the same one
    ComPtr<ID2D1GeometryGroup> textMask_;               // every word, for the part of the picture that stays bright
    double textMaskKd_ = 0;
    void SelectWords(int a, int b);
    void CopyText(bool all);
    bool TextMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    bool HasSelection() const { return selA_ >= 0; }
    bool textOn_ = false, textBusy_ = false, textDone_ = false, copyAllWhenRead_ = false, selecting_ = false;
    int textRot_ = -1;                   // rotation words_ was read at
    std::vector<OcrWord> words_;         // boxes in rotated natural pixels, straightened when the text is tilted
    float tilt_ = 0;                     // of the text, degrees clockwise about the middle of the picture
    int selA_ = -1, selB_ = -1;          // selected words (anchor, end), -1 = none
    ComPtr<ID2D1SolidColorBrush> textBrush_;
    // zoom pill
    void EnsurePill();
    void PlacePill();
    bool RenderPill(ID2D1RenderTarget* rt, D2D1_SIZE_F size);
    bool PillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void PillClick(int button);
    std::wstring PillTip(int button) const;

    int natW_ = 0, natH_ = 0;
    int rot_ = 0;                 // view rotation, quarter turns clockwise
    bool fit_ = true;
    double zoom_ = 1.0;           // target zoom (screen px per natural px)
    double cx_ = 0, cy_ = 0;      // target: rotated-natural point at the view center
    double vw_ = 0, vh_ = 0;      // view size in DIPs (from the last Render)
    // What the last frame showed: zoom and the image's top-left in DIPs (before snapping).
    double dz_ = 0, dox_ = 0, doy_ = 0;
    bool haveDisplay_ = false;
    // Running view animation: from (a0z_, a0x_, a0y_) to the current target.
    bool animOn_ = false;
    double animT0_ = 0, animMs_ = 0, a0z_ = 0, a0x_ = 0, a0y_ = 0;
    float rotFrom_ = 0;
    bool dragging_ = false;
    D2D1_POINT_2F dragStart_{};
    double dragCx_ = 0, dragCy_ = 0;
    std::wstring statusBase_, lastStatus_, note_;
    double noteUntil_ = 0;
    ComPtr<ID2D1BitmapBrush> checker_;
    bool checkerDark_ = false;

    struct Pill {
        std::shared_ptr<ui::Overlay> ov;
        ui::Button play, zoomOut, zoomPct, zoomIn, rotate, back, text;
        bool anim = false, hasText = false, hasBack = false;
        HWND access[7]{};                    // keyboard and screen readers, made on first use (in PillButton's order)
        ui::Button* tip = nullptr;
        double tipSince = 0;
        UINT digits = 1;
        D2D1_RECT_F frameRect{};             // "3 / 24" frame counter (animations)
        std::vector<D2D1_RECT_F> seps;       // group separators (ui::Row)
    } pill_;
};

// ---------------------------------------------------------------- clipboard
// Built on a worker (allocations + conversion), handed to the clipboard on the UI thread.
struct ClipData {
    HGLOBAL dib = nullptr;   // CF_DIBV5, 32bpp bottom-up, straight alpha (CF_DIB/CF_BITMAP are synthesized)
    HGLOBAL png = nullptr;   // "PNG" (only for images with transparency: keeps alpha in Office/Chrome/...)
    ClipData() = default;
    ClipData(const ClipData&) = delete;
    ClipData& operator=(const ClipData&) = delete;
    ~ClipData() { if (dib) GlobalFree(dib); if (png) GlobalFree(png); }
};
// src: any WIC source (converted to PBGRA); rot: quarter turns clockwise applied to the copy.
HRESULT BuildClipData(IWICImagingFactory* f, IWICBitmapSource* src, int rot, bool alpha, ClipData& out);
bool PutClipData(HWND owner, ClipData& d);              // takes ownership on success
bool PutClipText(HWND owner, const std::wstring& text);
constexpr UINT kCopyMaxSide = 8192;                     // copies of huge images are capped at this

// ---------------------------------------------------------------- WIC helpers
// Largest size that fits (w, h) into (boxW, boxH) without enlarging. Never 0.
void FitInto(UINT w, UINT h, UINT boxW, UINT boxH, UINT& ow, UINT& oh);
// Does any pixel (32bpp BGRA) let the background through? Resampling may leave 254 on opaque edges.
bool AnyTransparent(const uint32_t* px, size_t n);
bool AnyTransparent(IWICBitmap* bgra);
// Convert any source to 32bpp premultiplied BGRA pixels.
HRESULT CopyToPbgra(IWICImagingFactory* f, IWICBitmapSource* src, UINT& w, UINT& h, std::vector<uint32_t>& out, uint64_t pixelLimit = 1ull << 28);
UINT ReadMetaUInt(IWICMetadataQueryReader* q, const wchar_t* name, UINT def);
// The pictures in an icon file: the one that was asked for, and what else there is.
struct Icon {
    ComPtr<IWICBitmap> bmp;
    std::vector<InfoRow> sizes;
};
// Mac icons (img_icns.cpp): the smallest picture at least `want` pixels wide, else the largest one.
bool ReadIcns(IWICImagingFactory* f, const std::wstring& path, UINT want, Icon& out);
bool ReadAniIcon(IWICImagingFactory* f, const std::wstring& path, Icon& out);   // an animated cursor's first picture
bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out, uint64_t maxBytes);
// 2.2 advanced (lazy, once the info panel's Advanced part is open): per-channel minimum / maximum / mean of a
// <= 512 px decode of the frame. Worker thread.
InfoSection ReadImageHistogram(IWICImagingFactory* f, const std::wstring& path, UINT frameIndex);
// Info panel sections (Image, Camera, Location, Color) for a WIC-readable file. Worker thread (opens its own decoder).
// also the advanced "Image details" and "Metadata" (every EXIF / XMP / IPTC / PNG text item WIC can read).
void ReadImageInfo(IWICImagingFactory* f, const std::wstring& path, const std::wstring& label, UINT frameIndex,
                   std::vector<InfoSection>& out);

// ---------------------------------------------------------------- animation
struct AnimFrame {
    std::vector<uint32_t> px;   // outW x outH, premultiplied BGRA
    UINT delayMs = 100;
};

// Composes frames one after the other (disposal, offsets, blending) at display size.
// Not thread-safe: use from one thread at a time.
class AnimSource {
public:
    virtual ~AnimSource() = default;
    UINT canvasW = 0, canvasH = 0;   // logical screen
    UINT outW = 0, outH = 0;         // composed frame size (canvas fitted into the decode box)
    UINT frameCount = 0;
    // Compose the next frame; wraps to the first after the last. false on a decode error.
    virtual bool Next(AnimFrame& out) = 0;
};

bool IsAnimatedPng(const std::wstring& path);
bool IsAnimatedWebp(const std::wstring& path);
// gifDecoder: an already open WIC decoder for GIFs (null for APNG/WebP, which are parsed here).
// Returns null if the file isn't animated (fewer than 2 frames) or can't be parsed.
class Sprite;
std::unique_ptr<AnimSource> OpenSprite(IWICImagingFactory* f, std::shared_ptr<Sprite> s, UINT boxW, UINT boxH, std::function<bool()> stop);
std::unique_ptr<AnimSource> OpenAnimation(IWICImagingFactory* f, const std::wstring& path, const std::wstring& ext,
                                          IWICBitmapDecoder* gifDecoder, UINT boxW, UINT boxH);

// ---------------------------------------------------------------- previewers
std::shared_ptr<Previewer> CreateStillPreviewer(IHost& h);
std::shared_ptr<Previewer> CreateSvgPreviewer(IHost& h);
bool MatchStill(const FileInfo& f);
bool MatchSvg(const FileInfo& f);
bool MatchMetafile(const FileInfo& f);
bool MatchCad(const FileInfo& f);
std::shared_ptr<Previewer> CreateCadPreviewer(IHost& h);

} // namespace glimpse::img
