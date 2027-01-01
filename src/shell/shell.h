// Pluto - Explorer integration contract (keyboard hook + selection).
// Interface owned by core; implementation in src/shell/*.cpp (module "shell").
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace glimpse::shell {

// Messages posted (PostMessage) to the notify window given to Start().
constexpr UINT WM_GLIMPSE_TRIGGER   = WM_APP + 1; // wParam = Explorer/desktop top-level HWND. Trigger key pressed in a file view.
constexpr UINT WM_GLIMPSE_SELECTION = WM_APP + 2; // lParam = Selection* (receiver deletes it).
constexpr UINT WM_GLIMPSE_RELEASE   = WM_APP + 4; // original trigger tick and elapsed ms, only for an accepted press
constexpr UINT WM_GLIMPSE_NAVHINT   = WM_APP + 3; // wParam = Explorer HWND. Selection probably changed (keys in Explorer while preview visible).

struct Selection {
    HWND explorer = nullptr;            // top-level window the selection came from
    UINT requestId = 0;                 // echo of RequestSelection's id
    bool ok = false;                    // false: not a file view / nothing selected / Explorer didn't answer in time
    bool complete = true;               // false = fast first answer (items may hold only the focused item);
                                        //         a second message with complete=true follows with the full list
    std::vector<std::wstring> items;    // navigation list: the selected items when 2+ are selected,
                                        // otherwise every item in the view, in view order
    int index = -1;                     // position of the focused/selected item in items
    int selected = -1;                  // number of selected items in the view (-1 = unknown). 2+ means
                                        // items IS the selection -> Space opens the grid view
};

// Starts the keyboard-hook thread and the shell (STA) thread. notify receives the messages above.
bool Start(HWND notify);
void Stop();

// Pause/resume reacting to the trigger key (tray "Pause").
void SetEnabled(bool enabled);
// Re-read trigger / follow_selection from config.
void ReloadSettings();

// Tell the hook whether the preview window is showing (enables NAVHINT and lets the trigger
// key toggle the preview closed). previewHwnd is the preview's top-level window.
void SetPreviewVisible(bool visible, HWND previewHwnd);

// Async: read the selection of explorer (top-level CabinetWClass, the desktop Progman/WorkerW, an Open / Save
// dialog, or a window of another file manager). Result arrives as WM_GLIMPSE_SELECTION (possibly twice: fast
// partial, then complete). follow = the request comes from NAVHINT (keys while the preview shows).
void RequestSelection(HWND explorer, UINT requestId, bool follow = false);

// Async, best effort: make path the only selected + focused item in explorer and scroll it into view
// (keeps Explorer in sync when the user navigates inside the preview window).
void SelectInExplorer(HWND explorer, const std::wstring& path);

// Give keyboard focus back to explorer after the preview closes (best effort).
void ActivateExplorer(HWND explorer);

} // namespace glimpse::shell
