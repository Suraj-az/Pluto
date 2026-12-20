#pragma once
#include <windows.h>
#include <wincodec.h>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::img {
int RunComparison(const std::vector<std::wstring>& paths);
HRESULT DecodeComparisonStill(const std::wstring& path, UINT boxW, UINT boxH,
                              const std::function<bool()>& cancelled, IWICBitmap** bitmap);
}
