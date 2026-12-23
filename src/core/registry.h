// Pluto - previewer registry. Owned by core.
#pragma once
#include "previewer.h"
#include <initializer_list>

namespace glimpse {

// Priority bands (higher wins; on Fail() the host falls through to the next match).
enum Priority : int {
    kPrioSpecific  = 100,  // dedicated native previewer for the format (WIC image, PDFium)
    kPrioMedia     = 90,   // mpv for audio / video
    kPrioDocument  = 60,   // text / code / markdown, archives, fonts, folders
    kPrioHandler   = 50,   // shell preview handlers (Office, etc.)
    kPrioMediaAlt  = 40,   // mpv as fallback for exotic stills (exr, dpx, psd, tga, heic...)
    kPrioSniff     = 10,   // "maybe it's text" for unknown extensions
    kPrioInfo      = 0,    // generic info card (always matches)
};

bool ExtIn(const std::wstring& ext, std::initializer_list<const wchar_t*> list);

// Config key that enables/disables a PreviewerDesc::category ("Text & code" -> "type_text_code").
// Categories used: "Video", "Audio", "Images", "PDF", "Text & code", "Markdown & CSV", "Books", "Archives",
// "Fonts", "Folders & shortcuts", "Office".
std::wstring CategoryKey(const wchar_t* category);
inline bool CategoryDefault(const wchar_t*) { return true; }
void RestrictPreviewCategories(bool officeEnabled); // isolated process, before worker threads
bool PreviewIsolated();   // this is the protected viewer: the file is a private copy
void ProbeAmbiguousType(FileInfo& file); // blocking, selection worker or CLI only
bool CategoryOn(const wchar_t* category);
// The switched-off category this file belongs to, or nullptr. Windows' preview handlers and the text check don't belong to
// one category, so they leave such a file alone as well.
const wchar_t* SwitchedOff(const FileInfo& f);

// Candidates for a file, best first. Always ends with the info card.
std::vector<const PreviewerDesc*> FindPreviewers(const FileInfo& f, bool metadataOnly = false);

// Build FileInfo from a path (one GetFileAttributesEx). false if the path doesn't exist.
bool MakeFileInfo(const std::wstring& path, FileInfo& out);

// Called once at startup; calls each compiled-in module's Register function.
void RegisterAllPreviewers();

// Module entry points (defined by each module; guarded by GLIMPSE_WITH_* in registry.cpp).
void RegisterCorePreviewers();    // core: info card
void RegisterMediaPreviewers();   // media/: mpv video, audio, still fallback
void RegisterImagePreviewers();   // image/: WIC, animated GIF, SVG
void RegisterDocPreviewers();     // docs/: PDF, text/code/markdown/csv/json
void RegisterFilePreviewers();    // files/: shell preview handlers (Office...), archives, fonts, folders, shortcuts
void RegisterModelPreviewers();   // model/: 3D viewer (glTF, FBX, OBJ, STL, PLY, 3MF)
void RegisterProjectPreviewers(); // project/: Premiere .prproj, After Effects .aep/.aepx, .mogrt
void RegisterUnrealPreviewers();  // unreal/: Unreal Engine .uasset / .umap
// edit/: Quick Edit editors -> RegisterEditors() in core/editor.h

} // namespace glimpse
