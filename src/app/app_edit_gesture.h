// One activation belongs to one foreground preview. The renderer's exit
// value is only an intent. The coordinator observes the input independently.
#pragma once
#include <windows.h>

namespace glimpse::app::protected_view {
class EditGesture {
    HWND owner_{};
    bool keyHeld_{}, mouseHeld_{}, pressedHere_{};
    ULONGLONG when_{};
public:
    void Observe(HWND window, bool keyDown, bool matches, bool mouseDown, bool overEdit, ULONGLONG now) {
        if (!window || window != owner_) {
            owner_ = window;
            keyHeld_ = keyDown;
            mouseHeld_ = mouseDown;
            pressedHere_ = false;
            when_ = 0;
            return;
        }
        if (keyDown && !keyHeld_) when_ = matches ? now : 0;
        if (mouseDown && !mouseHeld_) {
            pressedHere_ = overEdit;
            when_ = 0;
        }
        if (!mouseDown && mouseHeld_) {
            if (pressedHere_ && overEdit) when_ = now;
            pressedHere_ = false;
        }
        keyHeld_ = keyDown;
        mouseHeld_ = mouseDown;
    }
    HWND Owner() const { return owner_; }
    bool Tracking() const { return pressedHere_; }
    bool Recent(ULONGLONG now) const { return owner_ && when_ && now - when_ <= 450; }
};
}
