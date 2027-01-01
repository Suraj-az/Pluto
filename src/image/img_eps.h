#pragma once
#include "core/thumbs.h"

namespace glimpse::img {
bool EmbeddedEps(IWICImagingFactory* wic, const std::wstring& path, int box,
                 const std::function<bool()>& stop, thumbs::Pixels& out);
}
