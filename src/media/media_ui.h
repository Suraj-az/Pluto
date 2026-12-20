// Pluto media module - pieces shared by the video / audio control bar (media_controls.cpp) and the image
// sequence player (media_seq.cpp): bar geometry built from ui::Tok, the round play button, the -10/+10 skip
// buttons, dropdown text buttons, tooltips with the live shortcut, flyout anchoring and clipboard frames.
#pragma once
#include "core/previewer.h"
#include "ui/ui.h"
#include <cstdint>
#include <string>

namespace glimpse::media {

// ---- control bar geometry (DIPs). Two rows inside one pill: the seek row, then the button row built with
// ui::Row (36 px buttons, 4 px gaps, 12 px group separators, the 44 px play button with 12 px clearance).
namespace BarGeo {
constexpr float Band = 34;                      // transparent strip above the pill for tooltips (click-through)
constexpr float Shadow = 8;                     // room for the pill's shadow below it
constexpr float Side = 6;                       // room for the shadow left / right
constexpr float SeekH = 20;                     // seek row
constexpr float RowGap = ui::Tok::S1;           // between the seek row and the button row
constexpr float PillH = ui::Tok::PillPad + SeekH + RowGap + ui::Tok::Primary + ui::Tok::PillPad;   // 84
constexpr float Height = Band + PillH + Shadow; // overlay height
constexpr float Margin = 10;                    // overlay margin: the pill sits 16 DIP from the content edges
constexpr float MaxW = 780 + 2 * Side;
constexpr double TipDelayMs = 450;
// the waveform takes the seek row's place (and is the seek bar); its row is taller than the slider's.
constexpr float WaveH = 36;
constexpr float PillHFor(bool wave) { return PillH + (wave ? WaveH - SeekH : 0.f); }
constexpr float HeightFor(bool wave) { return Band + PillHFor(wave) + Shadow; }
}

// Segoe Fluent Icons code points not in ui::Icon.
constexpr wchar_t kGlyphVol3 = 0xE995, kGlyphRepeatAll = 0xE8EE, kGlyphSave = 0xE74E, kGlyphError = 0xE783, kGlyphWave = 0xE9E9;

// "Pause (K)" - the live binding from the keymap ("" when unbound).
std::wstring Tip(const wchar_t* text, const wchar_t* action);
std::wstring FpsText(double fps);           // "23.976 fps", "24 fps"
std::wstring SpeedText(double s);           // "1.5×"
D2D1_COLOR_F HoverFill(const Theme& th, float a);

// The one prominent control: a filled circle with play / pause (Windows 11 Media Player style).
void PlayButton(ui::Painter& p, ui::Button& b, bool showPlay);
// -10 s / +10 s: a circular arrow with the number inside.
void SkipButton(ui::Painter& p, ID2D1RenderTarget* rt, ID2D1Factory* f, ui::Button& b, bool forward);
// Borderless text button ("1.5×"); toggled = accent tint.
void FlatTextButton(ui::Painter& p, ui::Button& b, const std::wstring& t, bool toggled, bool mono = false);
// Text + chevron: a dropdown that opens a ui::Flyout.
void DropButton(ui::Painter& p, ui::Button& b, const std::wstring& t);
// Group separators from ui::Row.
void RowSeparators(ui::Painter& p, const ui::Row& r);

// A button rect inside an overlay (DIPs) -> screen pixels, for ui::Flyout::Show.
RECT OverlayRectToScreen(HWND overlay, const D2D1_RECT_F& dip, float scale);

// 32-bit BGRA (top-down) -> CF_DIB on the clipboard (alpha forced opaque). Call on the UI thread.
bool CopyBgraToClipboard(HWND owner, const uint8_t* px, int w, int h, size_t stride);

} // namespace glimpse::media
