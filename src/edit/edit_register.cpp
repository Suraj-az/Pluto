// Pluto - Quick Edit editors (module "edit"): registration. The shell is edit_shell.h; each editor lives in
// its own files (edit_image*.cpp, ...) and exposes a Register*Editor() function called from here.
#include "core/editor.h"
#include "edit/edit_shell.h"

namespace glimpse {
namespace edit {
void RegisterImageEditor();   // edit_image.cpp
void RegisterDocEditors();    // edit_doc_register.cpp (text, markdown, CSV, PDF)
void RegisterFolderEditor();  // edit_rename.cpp (batch rename)
void RegisterShortcutEditor(); // edit_shortcut.cpp (.lnk / .url)
void RegisterArchiveEditor();  // edit_archive.cpp
void RegisterOfficeEditor();   // edit_office.cpp
void RegisterSheetEditor();    // edit_sheet.cpp (Excel workbooks)
void RegisterModelEditor();    // edit_model.cpp (needs the model module)
void RegisterFontEditor();     // edit_font.cpp
}
void RegisterAvEditors();         // edit_av.cpp (video + audio); namespace scope: MSVC gives block-scope declarations global linkage here

void RegisterEditors() {
    edit::RegisterFolderEditor();   // first: FindEditor takes the first match, and only it accepts folders
    edit::RegisterImageEditor();
    edit::RegisterDocEditors();
    RegisterAvEditors();
    edit::RegisterShortcutEditor();
    edit::RegisterArchiveEditor();
    edit::RegisterOfficeEditor();
    edit::RegisterSheetEditor();
    edit::RegisterModelEditor();
    edit::RegisterFontEditor();
    // Last: GLIMPSE_EDIT_TEST="<file>|<script>|<out dir>" opens an editor right away and runs the script.
    edit::StartTestFromEnvironment();
}
} // namespace glimpse
