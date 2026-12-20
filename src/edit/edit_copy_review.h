#pragma once
#include "core/editor.h"

namespace glimpse::edit {
struct EditFileRevision;
bool OpenCopyReview(const EditorContext& ctx, bool pdfPack, const EditFileRevision* expected = nullptr);
}
