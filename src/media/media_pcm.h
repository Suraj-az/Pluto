// Stream a decoder's float WAV into the analyser without writing audio to disk.
#pragma once
#include "media_analysis.h"

namespace glimpse::media {
bool ReadFloatWav(const std::function<size_t(uint8_t*, size_t)>& read, const std::atomic<bool>& stop, PcmPipe& pipe);
bool DecodePlayerAudio(const std::wstring& path, const std::atomic<bool>& stop, PcmPipe& pipe);
}
