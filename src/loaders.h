// TotalThumbs - format loaders
#pragma once
#include "geom.h"
#include <memory>

namespace tt {

constexpr uint32_t kColorSTL = 0x5AA0E1;   // azure
constexpr uint32_t kColorOBJ = 0xCDB48C;   // clay
constexpr uint32_t kColorFBX = 0xE0965A;   // orange
constexpr uint32_t kColorSTEP = 0xB4C0CC;  // steel
constexpr uint32_t kColor3MF = 0x6CC08B;   // mint
constexpr uint32_t kColorGLTF = 0xA9B4E8;  // periwinkle
constexpr uint32_t kColorUSD = 0xE3A6BE;   // rose

// All loaders return nullptr on failure and put a short reason into err.
// The returned model may keep a reference to src (STL streams it twice instead of storing it).
std::unique_ptr<Model> LoadSTL(Source& src, const Deadline& dl, std::string& err);
std::unique_ptr<Model> LoadOBJ(Source& src, const Deadline& dl, std::string& err);
std::unique_ptr<Model> LoadSTEP(Source& src, const Deadline& dl, std::string& err);
std::unique_ptr<Model> LoadFBX(Source& src, const Deadline& dl, std::string& err);
// 3MF: on failure, thumbOut (if given) receives the package's embedded thumbnail image bytes, if any.
std::unique_ptr<Model> Load3MF(Source& src, const Deadline& dl, std::string& err, std::vector<uint8_t>* thumbOut);
// glTF / GLB: baseDir = folder of the file (empty if unknown) for sibling .bin / texture files.
std::unique_ptr<Model> LoadGLTF(Source& src, const Deadline& dl, std::string& err, const std::wstring& baseDir);
// USDZ package, or a bare .usdc (crate) / .usda (text) layer.
std::unique_ptr<Model> LoadUSD(Source& src, const Deadline& dl, std::string& err);

// Content sniffing helpers
bool LooksLikeAsciiStl(const char* p, size_t n);

}  // namespace tt
