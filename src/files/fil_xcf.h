// Pluto "files" module - GIMP pictures (.xcf). They keep no finished picture, so the layers are put together here: folders, masks, opacity and
// blend modes the way GIMP does it. Layer effects of GIMP 3 and paths are not drawn.
#pragma once
#include "image/img_psd.h"

namespace glimpse::fil::xcf {

bool ReadLayers(const std::wstring& path, img::PsdDoc& doc, const std::function<bool()>& stop);
HRESULT Draw(IWICImagingFactory* f, const std::wstring& path, const img::PsdDoc& doc, int layer, UINT outW, UINT outH, const std::function<bool()>& stop, ComPtr<IWICBitmap>& out);

} // namespace glimpse::fil::xcf
