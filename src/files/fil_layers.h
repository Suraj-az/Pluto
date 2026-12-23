// Pluto "files" module - the layers of Krita (.kra), OpenRaster (.ora) and GIMP (.xcf) files, in the form the PSD view already shows.
#pragma once
#include "image/img_psd.h"

namespace glimpse::fil {

// Names, order, folders, visibility. false: no such file, or a list that can't be read.
bool ReadLayers(const std::wstring& path, const std::wstring& ext, img::PsdDoc& doc, const std::function<bool()>& cancelled);
// The merged picture (layer < 0) or one layer on a transparent canvas, as 32bpp PBGRA of outW x outH.
HRESULT DrawLayer(IWICImagingFactory* f, const std::wstring& path, const img::PsdDoc& doc, int layer, UINT outW, UINT outH,
                  const std::function<bool()>& cancelled, ComPtr<IWICBitmap>& out);
// From the colours of an ICC profile to those of the screen.
void ToSrgb(IWICImagingFactory* f, const std::string& icc, ComPtr<IWICBitmap>& b);

} // namespace glimpse::fil
