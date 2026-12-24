#pragma once
#include "edit/edit_image.h"
#include "edit/edit_save.h"

namespace glimpse::edit::img {
bool OpenPerspective(const EditorContext& ctx, EditFileRevision expected);
bool PerspectiveSource(IWICImagingFactory* wic, const std::wstring& path, SourceInfo expected, IWICBitmapSource** out,
                       IWICColorContext** profile);   // profile: the picture's own colours, null without
}
