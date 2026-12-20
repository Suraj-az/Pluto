// Pluto - Quick Edit document editors: registration (called once from edit_register.cpp).
// Order matters for FindEditor (first match wins): CSV, markdown, text, PDF.
#include "edit/edit_doc.h"

namespace glimpse::edit {
void RegisterTextEditors();   // edit_text.cpp
void RegisterCsvEditor();     // edit_csv.cpp
void RegisterPdfEditor();     // edit_pdf.cpp (needs the docs module)

void RegisterDocEditors() {
    RegisterCsvEditor();
    RegisterTextEditors();
    RegisterPdfEditor();
}
} // namespace glimpse::edit
