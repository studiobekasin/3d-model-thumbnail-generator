// TotalThumbs - ZIP reader
#include "zip.h"
#include "inflate.h"
#include <cstring>
#include <algorithm>

namespace tt {
namespace {

inline uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t u64(const uint8_t* p) { return (uint64_t)u32(p) | ((uint64_t)u32(p + 4) << 32); }

int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

std::string ZipNormName(std::string_view s) {
    std::string r;
    r.reserve(s.size());
    size_t i = 0;
    while (i < s.size() && (s[i] == '/' || s[i] == '\\')) i++;
    for (; i < s.size(); i++) {
        char c = s[i];
        if (c == '%' && i + 2 < s.size() && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            c = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            i += 2;
        }
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        r.push_back(c);
    }
    return r;
}

std::string ZipResolve(std::string_view basePart, std::string_view rel) {
    if (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) return std::string(rel.substr(1));
    std::vector<std::string> parts;
    auto split = [&](std::string_view s, bool dropLast) {
        size_t st = 0;
        std::vector<std::string_view> segs;
        for (size_t i = 0; i <= s.size(); i++) {
            if (i == s.size() || s[i] == '/' || s[i] == '\\') {
                segs.push_back(s.substr(st, i - st));
                st = i + 1;
            }
        }
        if (dropLast && !segs.empty()) segs.pop_back();
        for (auto seg : segs) {
            if (seg.empty() || seg == ".") continue;
            if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
                continue;
            }
            parts.emplace_back(seg);
        }
    };
    split(basePart, true);
    split(rel, false);
    std::string r;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) r.push_back('/');
        r += parts[i];
    }
    return r;
}

bool ZipReader::open(const uint8_t* data, size_t n) {
    d_ = data;
    n_ = n;
    entries_.clear();
    if (n < 22) return false;
    if (!readCentral() || entries_.empty()) {
        entries_.clear();
        scanLocal();
    }
    for (ZipEntry& e : entries_) e.norm = ZipNormName(e.name);
    return !entries_.empty();
}

bool ZipReader::readCentral() {
    // End of central directory: scan back over a possible comment (max 65535).
    size_t lo = n_ > 22 + 65535 ? n_ - 22 - 65535 : 0;
    size_t eocd = SIZE_MAX;
    for (size_t i = n_ - 22 + 1; i-- > lo;) {
        if (d_[i] == 'P' && u32(d_ + i) == 0x06054b50) { eocd = i; break; }
    }
    if (eocd == SIZE_MAX) return false;
    uint64_t count = u16(d_ + eocd + 10);
    uint64_t cdSize = u32(d_ + eocd + 12);
    uint64_t cdOff = u32(d_ + eocd + 16);
    if (eocd >= 20 && u32(d_ + eocd - 20) == 0x07064b50) {  // ZIP64 locator
        uint64_t z64 = u64(d_ + eocd - 20 + 8);
        if (z64 + 56 <= n_ && u32(d_ + z64) == 0x06064b50) {
            count = u64(d_ + z64 + 32);
            cdSize = u64(d_ + z64 + 40);
            cdOff = u64(d_ + z64 + 48);
        }
    }
    if (cdOff > n_ || cdSize > n_ - cdOff) {
        // Archive with prepended data (self-extractor etc.): central dir sits right before the EOCD.
        if (cdSize <= eocd) cdOff = eocd - cdSize;
        else return false;
    }
    size_t p = (size_t)cdOff, end = (size_t)(cdOff + cdSize);
    if (count > 4000000) count = 4000000;
    entries_.reserve((size_t)std::min<uint64_t>(count, 100000));
    while (p + 46 <= end && p + 46 <= n_ && u32(d_ + p) == 0x02014b50) {
        ZipEntry e;
        e.flags = u16(d_ + p + 8);
        e.method = u16(d_ + p + 10);
        e.compSize = u32(d_ + p + 20);
        e.size = u32(d_ + p + 24);
        size_t nameLen = u16(d_ + p + 28), extraLen = u16(d_ + p + 30), commentLen = u16(d_ + p + 32);
        e.localOffset = u32(d_ + p + 42);
        if (p + 46 + nameLen + extraLen > n_) break;
        e.name.assign((const char*)d_ + p + 46, nameLen);
        // ZIP64 extra field
        const uint8_t* x = d_ + p + 46 + nameLen;
        const uint8_t* xe = x + extraLen;
        while (x + 4 <= xe) {
            uint16_t id = u16(x), sz = u16(x + 2);
            const uint8_t* f = x + 4;
            if (f + sz > xe) break;
            if (id == 0x0001) {
                const uint8_t* q = f;
                if (e.size == 0xFFFFFFFFu && q + 8 <= f + sz) { e.size = u64(q); q += 8; }
                if (e.compSize == 0xFFFFFFFFu && q + 8 <= f + sz) { e.compSize = u64(q); q += 8; }
                if (e.localOffset == 0xFFFFFFFFu && q + 8 <= f + sz) { e.localOffset = u64(q); q += 8; }
            }
            x = f + sz;
        }
        p += 46 + nameLen + extraLen + commentLen;
        if (!e.name.empty() && e.name.back() != '/') entries_.push_back(std::move(e));
        if (entries_.size() >= count) break;
    }
    return !entries_.empty();
}

void ZipReader::scanLocal() {
    size_t p = 0;
    while (p + 30 <= n_) {
        if (u32(d_ + p) != 0x04034b50) {
            // resync to next local header
            const uint8_t* q = (const uint8_t*)std::memchr(d_ + p + 1, 'P', n_ - p - 1);
            if (!q) break;
            p = (size_t)(q - d_);
            continue;
        }
        ZipEntry e;
        e.flags = u16(d_ + p + 6);
        e.method = u16(d_ + p + 8);
        e.compSize = u32(d_ + p + 18);
        e.size = u32(d_ + p + 22);
        size_t nameLen = u16(d_ + p + 26), extraLen = u16(d_ + p + 28);
        if (p + 30 + nameLen + extraLen > n_) break;
        e.name.assign((const char*)d_ + p + 30, nameLen);
        e.localOffset = p;
        const uint8_t* x = d_ + p + 30 + nameLen;
        const uint8_t* xe = x + extraLen;
        while (x + 4 <= xe) {
            uint16_t id = u16(x), sz = u16(x + 2);
            if (x + 4 + sz > xe) break;
            if (id == 0x0001 && sz >= 16) {
                if (e.size == 0xFFFFFFFFu) e.size = u64(x + 4);
                if (e.compSize == 0xFFFFFFFFu) e.compSize = u64(x + 12);
            }
            x += 4 + sz;
        }
        size_t data = p + 30 + nameLen + extraLen;
        if ((e.flags & 8) && e.compSize == 0) {
            // sizes in a trailing data descriptor: only recoverable for stored data by searching the next header
            break;
        }
        if (e.compSize > n_ - data) break;
        if (!e.name.empty() && e.name.back() != '/') entries_.push_back(e);
        p = data + (size_t)e.compSize;
    }
}

const ZipEntry* ZipReader::find(std::string_view name) const {
    std::string want = ZipNormName(name);
    for (const ZipEntry& e : entries_)
        if (e.norm == want) return &e;
    return nullptr;
}

bool ZipReader::dataStart(const ZipEntry& e, uint64_t& off) const {
    if (e.localOffset + 30 > n_ || u32(d_ + e.localOffset) != 0x04034b50) return false;
    size_t nameLen = u16(d_ + e.localOffset + 26), extraLen = u16(d_ + e.localOffset + 28);
    off = e.localOffset + 30 + nameLen + extraLen;
    return off <= n_ && e.compSize <= n_ - off;
}

bool ZipReader::view(const ZipEntry& e, const uint8_t*& p, size_t& n) const {
    uint64_t off;
    if (e.method != 0 || (e.flags & 1) || !dataStart(e, off)) return false;
    p = d_ + off;
    n = (size_t)e.compSize;
    return true;
}

bool ZipReader::read(const ZipEntry& e, std::vector<uint8_t>& out, size_t maxOut) const {
    out.clear();
    uint64_t off;
    if ((e.flags & 1) || !dataStart(e, off)) return false;  // encrypted / bad offset
    if (e.size > maxOut) return false;
    if (e.method == 0) {
        out.assign(d_ + off, d_ + off + e.compSize);
        return true;
    }
    if (e.method == 8) return InflateRaw(d_ + off, (size_t)e.compSize, out, maxOut, (size_t)e.size);
    return false;
}

}  // namespace tt
