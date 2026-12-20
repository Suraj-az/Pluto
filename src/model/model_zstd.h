// Pluto "model" module - Zstandard decoder (see model_zstd.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace glimpse::model {

// The frames of a file with a seek table at its end (what Blender writes): where each one is and where its content goes.
struct ZstdFrame { uint64_t in = 0, out = 0; uint32_t inSize = 0, outSize = 0; };
size_t ZstdSeekTableSize(const uint8_t* last9);   // bytes the table takes at the end of the file, 0 = none
// tail: the last bytes of the file (the whole table), fileSize: of the whole file. false = no seek table.
bool ZstdSeekTable(const uint8_t* tail, size_t tailSize, uint64_t fileSize, std::vector<ZstdFrame>& frames);
// One frame with a known content size. d must have 16 readable bytes after its end. Never writes outside out[0, outSize).
bool ZstdDecodeFrame(const uint8_t* d, size_t n, uint8_t* out, size_t outSize);

bool ZstdDecompress(const uint8_t* data, size_t size, std::vector<uint8_t>& out, uint64_t limit, const std::function<bool()>& cancelled);

} // namespace glimpse::model
