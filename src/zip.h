// TotalThumbs - read-only ZIP archive over an in-memory buffer (3MF / USDZ packages).
// Supports stored + deflate entries, ZIP64, and a local-header scan when the central directory is damaged.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tt {

struct ZipEntry {
    std::string name;  // as stored (forward slashes)
    std::string norm;  // ZipNormName(name)
    uint64_t compSize = 0, size = 0, localOffset = 0;
    uint16_t method = 0, flags = 0;
};

class ZipReader {
public:
    bool open(const uint8_t* data, size_t n);
    const std::vector<ZipEntry>& entries() const { return entries_; }
    // Case-insensitive lookup; ignores a leading '/' and understands %XX escapes on either side.
    const ZipEntry* find(std::string_view name) const;
    // Decompresses an entry (stored or deflate). Fails if larger than maxOut.
    bool read(const ZipEntry& e, std::vector<uint8_t>& out, size_t maxOut) const;
    // Zero-copy access to a stored (uncompressed) entry.
    bool view(const ZipEntry& e, const uint8_t*& p, size_t& n) const;

private:
    bool dataStart(const ZipEntry& e, uint64_t& off) const;
    bool readCentral();
    void scanLocal();
    const uint8_t* d_ = nullptr;
    size_t n_ = 0;
    std::vector<ZipEntry> entries_;
};

// Normalizes a package part name for comparison: strips leading '/', decodes %XX, lowercases ASCII.
std::string ZipNormName(std::string_view s);

// Resolves a relative reference ("../tex/a.png", "./b.usdc") against the directory of basePart.
std::string ZipResolve(std::string_view basePart, std::string_view rel);

}  // namespace tt
