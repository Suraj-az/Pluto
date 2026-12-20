// PlutoSetup - the confetti after an install or update: a short burst over the whole screen the setup is on.
// A click-through, GPU-composed window on its own thread; it ends by itself and frees everything (see setup_confetti.cpp).
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <vector>

namespace glimpse::setup {

bool ConfettiAllowed();          // not with "Animation effects" off or a high-contrast theme
void ConfettiShow(HWND over, bool asked = false);   // starts the burst on that window's monitor; never blocks, never takes
                                                    // focus or clicks. Automatic bursts stop on focus loss.
                                                    // asked: the user pressed the shortcut (Windows'
                                                    // "Animation effects" off doesn't stop it; high contrast does).
                                                    // Every press adds a burst to the ones still in the air.
bool ConfettiRunning();

// Tests: draws the burst at `t` seconds for a screen of w x h DIPs.
constexpr float kConfettiDur = 4.2f;
std::vector<float> ConfettiMake(unsigned seed, float w, float h, int pieces = 300);
void ConfettiDraw(ID2D1RenderTarget* rt, const std::vector<float>& d, float t);
int ConfettiTest(int ms);        // runs the live window for a while, returns the frames shown (-1 = could not start)
int ConfettiMost();              // the most bursts in the air at once so far

} // namespace glimpse::setup
