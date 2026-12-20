// Pluto - floating overlay panels (video control bar, zoom pill, page pill, find bar). Owned by core.
//
// An Overlay is a small layered popup window owned by the preview window. It floats above the
// content - including mpv's video window, which a parent's Direct2D can't paint over - and is
// drawn with Direct2D into a premultiplied DIB pushed with UpdateLayeredWindow (per-pixel alpha).
// It never takes focus (keys keep going to the preview window).
//
// The host positions every overlay relative to the content area, fades them in on mouse
// movement over the content and out after ~2.5 s of no movement (unless hovered or Keep(true)),
// and hides them when the preview hides. Create with host.CreateOverlay(); drop the shared_ptr
// (or the previewer) to destroy it.
#pragma once
#include "core/previewer.h"
#include <wrl/client.h>
#include <functional>

namespace glimpse::ui {

enum class Anchor { BottomCenter, BottomLeft, BottomRight, TopCenter, TopLeft, TopRight, Center };

class Overlay {
public:
    Overlay(IHost& host, HWND owner);
    ~Overlay();
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    // Draw the overlay. Background is fully transparent; use ui::Painter::Panel for the pill.
    // size is in DIPs. Return true while something is animating (another frame is wanted).
    std::function<bool(ID2D1RenderTarget* rt, D2D1_SIZE_F size)> onRender;
    // Mouse input in DIPs relative to the overlay (WM_MOUSEMOVE/LBUTTON*/RBUTTON*/MOUSEWHEEL/MOUSELEAVE).
    // Return true if handled. Unhandled right-clicks open the preview's context menu.
    std::function<bool(UINT msg, D2D1_POINT_2F pt, WPARAM wp)> onMouse;

    // Size and placement in DIPs. width <= 0 means "content width - 2*margin" (capped by maxWidth if > 0).
    void Place(Anchor a, float width, float height, float margin = 16.f, float maxWidth = 0.f);
    void SetAutoHide(bool on) { autoHide_ = on; }   // default: true
    void Keep(bool keep);                           // force visible (paused video, dragging, find bar open)
    void Invalidate();                              // re-render on the next host tick
    std::function<void()> onAccess;
    std::function<void(int, int)> onControl;
    bool FocusControls();
    bool Visible() const { return shown_; }
    bool Hovered() const { return hovered_; }
    HWND Hwnd() const { return hwnd_; }

    // ---- host side
    void Reposition(const RECT& contentScreenPx, float scale);
    void Poke();                    // user activity over the content: show + restart the idle timer
    bool Tick();                    // fades, auto-hide, re-render. Returns true while it needs ticks.
    bool Moving() const;            // fading or animating its content: the host ticks it every frame (else a slow poll)
    void HideNow();                 // preview hidden / navigating away
    void Composite(HDC dst, POINT dstOriginScreen);   // for --snap captures

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT OnMsg(UINT, WPARAM, LPARAM);
    void Render();
    void PushAlpha();
    void SetShown(bool show);

    IHost& host_;
    HWND hwnd_ = nullptr;
    Anchor anchor_ = Anchor::BottomCenter;
    float w_ = 300, h_ = 48, margin_ = 16, maxW_ = 0, scale_ = 1;
    RECT content_{};
    int pxW_ = 0, pxH_ = 0, posX_ = 0, posY_ = 0;
    bool autoHide_ = true, keep_ = false, shown_ = false, hovered_ = false, tracking_ = false;
    bool dirty_ = true, animating_ = false;
    double lastPoke_ = 0;
    float alpha_ = 0, alphaFrom_ = 0, alphaTo_ = 0;
    double fadeT0_ = 0;
    HDC memDc_ = nullptr;
    HBITMAP dib_ = nullptr;
    void* bits_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
};

} // namespace glimpse::ui
