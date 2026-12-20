// Pluto - the one dialog every user-facing question / notice uses (instead of TaskDialog / MessageBox).
// Fluent ContentDialog look from ui::Tok / Theme: title 20 semibold, body 14, 8 px radius, footer with 32 px buttons
// balanced for save decisions, the owner dimmed slightly (a plain translucent window, no blur), no title bar (drag it by any empty
// spot), per-monitor DPI, centred on the owner (also when the owner is full screen), system sound like Windows.
// Keys: Tab / Shift+Tab / arrows move the focus, Enter = focused button (or the primary one), Space = press,
// Esc = the cancel button, access keys ("&Save" -> S, "Do&n't save" -> N; with Alt too).
//
//   ui::DialogOptions d;
//   d.owner = hwnd; d.title = L"Save changes?"; d.fileName = L"a.png"; d.body = L"Your edits will be lost if you don't save them.";
//   d.buttons = {L"&Save", L"Do&n't save", L"Cancel"}; d.primary = 0; d.cancel = 2;
//   int pressed = ui::ShowDialog(d);        // index of the pressed button; Esc / close = d.cancel (or -1)
//
// Runs its own modal loop on the calling (UI) thread; the owner is disabled meanwhile. It allocates its own
// Direct2D / DirectWrite factories and drops them with the dialog: nothing stays resident.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace glimpse::ui {

enum class DialogIcon { None, Info, Warning, Error };

struct DialogOptions {
    HWND owner = nullptr;                // may be null (no dimming, centred on the work area under the cursor)
    std::wstring title, body;
    std::vector<std::wstring> buttons;   // left to right; '&' marks the access key (assigned automatically if none has one)
    int primary = 0;                     // accent button, default for Enter
    int cancel = -1;                     // button that Esc / the close command presses; -1 = Esc returns -1
    std::wstring check;                  // optional check box ("Don't ask again"); "" = none
    bool checked = false;                // in: initial state, out: final state
    DialogIcon icon = DialogIcon::None;
    int dark = -1;                       // -1 = follow the app's theme setting, 0 light, 1 dark
    // Tests: render to a PNG and return `primary` without showing anything (scale 0 = 1.0).
    std::wstring snapPath;
    float snapScale = 0;
    std::wstring fileName;               // optional file row, separate from the title so long names never wrap it
};

int ShowDialog(DialogOptions& o);

} // namespace glimpse::ui
