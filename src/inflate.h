// TotalThumbs - zlib/deflate decoder (FBX arrays, ZIP entries of 3MF / USDZ).
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

namespace tt {

// Decodes a zlib stream (2-byte header + deflate data). If the header looks invalid,
// tries raw deflate. Returns false on corrupt data. Output is capped at maxOut bytes.
bool ZlibInflate(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut);

// Raw deflate (ZIP method 8). sizeHint pre-sizes the output (0 = unknown).
bool InflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut, size_t sizeHint = 0);

}  // namespace tt
