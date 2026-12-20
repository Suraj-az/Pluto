// Pluto - Quick Edit contract. Owned by core; editors live in src/edit (module "edit").
//
// A Quick Edit editor is a separate top-level window opened from the preview ("Edit" button in the
// title bar, shortcut E by default). The preview hides; the editor works on the file in memory and
// writes only on Save (overwrite, after confirmation) or Save as (new file / other format).
//
// Rules for editors:
//   - Open fast: the window appears within ~100 ms showing the file (reuse decoders, decode on a worker).
//   - Never block the UI thread: exports/encodes run on a worker with a progress bar + Cancel.
//   - Undo / redo for every edit (Ctrl+Z / Ctrl+Y via keymap "edit.*" actions).
//   - Same look everywhere: use the shared editor shell (src/edit/edit_shell.h) + ui::Painter.
//   - Memory goes away when the window closes (the resident process stays light).
//   - After saving, call ctx.onSaved(path) so the preview (if shown again) reloads the new file.
#pragma once
#include "previewer.h"
#include <functional>
#include <string>
#include <vector>

namespace glimpse {

struct EditorContext {
    std::wstring path;                                     // file to edit
    HWND owner = nullptr;                                  // window to center on (may be null)
    std::function<void(const std::wstring& saved)> onSaved; // UI thread, after a successful save
    std::vector<std::wstring> more;                        // more files for editors that take several (the video editor
                                                           // adds them as clips: "Merge into one video", "Make a slideshow")
    std::wstring draft;                                    // the .plutoedit this video is opened from ("" = none)
};

struct EditorDesc {
    const wchar_t* name = L"";       // "edit.image"
    const wchar_t* category = L"";   // same categories as PreviewerDesc ("Images", "Video", ...)
    const wchar_t* exts = L"";       // space-separated, exactly what match accepts
    const wchar_t* features = L"";   // for the Guide, one line: "Crop, rotate, flip, resize, draw, ..."
    std::function<bool(const FileInfo&)> match;
    // UI thread. Create and show the editor window; return false if it can't (the host shows a note).
    std::function<bool(const EditorContext&)> open;
};

void RegisterEditor(EditorDesc desc);
const std::vector<EditorDesc>& AllEditors();
const EditorDesc* FindEditor(const FileInfo& f);   // first match, or null

// Module entry point (src/edit), called from RegisterAllPreviewers when GLIMPSE_WITH_EDIT is defined.
void RegisterEditors();

// Quick Edit runs in its own process ("Pluto.exe --edit <file>", see main.cpp): that process ends when its last
// editor window closes, so editing never leaves memory behind in the resident Pluto.
void SetLastEditorClosedCallback(std::function<void()> f);
void NotifyLastEditorClosed();   // called by the editor shell when its last window is gone

} // namespace glimpse
