// TotalThumbs - STL (binary + ASCII). Streams the file on every pass: no size limit.
#include "loaders.h"
#include "textutil.h"

namespace tt {

bool LooksLikeAsciiStl(const char* p, size_t n) {
    std::string_view s(p, n);
    s = trimLeft(s);
    if (!startsWithNoCase(s, "solid")) return false;
    // binary files sometimes start with "solid" too: require ASCII keywords + printable text
    size_t lim = std::min<size_t>(s.size(), 4096);
    std::string_view head = s.substr(0, lim);
    bool kw = head.find("facet") != std::string_view::npos || head.find("FACET") != std::string_view::npos ||
              head.find("endsolid") != std::string_view::npos || head.find("vertex") != std::string_view::npos;
    if (!kw && lim > 200) return false;
    for (size_t i = 0; i < lim; i++) {
        unsigned char c = (unsigned char)head[i];
        if (c == 0) return false;
    }
    return true;
}

namespace {

inline float rdF(const uint8_t* p) {
    float f;
    std::memcpy(&f, p, 4);
    return f;
}

class StlModel : public Model {
public:
    StlModel(Source& s, bool ascii, uint64_t count) : src_(s), ascii_(ascii), count_(count) { up = Up::Z; }

    bool emit(Sink& sink, const Deadline& dl) override {
        if (!src_.rewind()) return false;
        return ascii_ ? emitAscii(sink, dl) : emitBinary(sink, dl);
    }

private:
    bool emitBinary(Sink& sink, const Deadline& dl) {
        uint8_t hdr[84];
        if (readFully(hdr, 84) != 84) return false;
        const size_t kChunk = 50 * 8192;
        std::vector<uint8_t> buf(kChunk);
        uint64_t left = count_;
        size_t carry = 0;
        while (left > 0) {
            size_t want = (size_t)std::min<uint64_t>(left * 50 - carry, kChunk - carry);
            size_t got = readFully(buf.data() + carry, want);
            size_t avail = carry + got;
            size_t ntri = (size_t)std::min<uint64_t>(avail / 50, left);
            for (size_t i = 0; i < ntri; i++) {
                const uint8_t* r = buf.data() + i * 50 + 12;
                V3 a(rdF(r), rdF(r + 4), rdF(r + 8));
                V3 b(rdF(r + 12), rdF(r + 16), rdF(r + 20));
                V3 c(rdF(r + 24), rdF(r + 28), rdF(r + 32));
                sink.tri(a, b, c, kColorSTL);
            }
            left -= std::min<uint64_t>(left, ntri);
            carry = avail - ntri * 50;
            if (carry) std::memmove(buf.data(), buf.data() + ntri * 50, carry);
            if (got == 0) break;
            if (dl.expired()) break;
        }
        return true;
    }

    bool emitAscii(Sink& sink, const Deadline& dl) {
        LineReader lr(src_);
        std::string_view line;
        std::vector<V3> poly;
        size_t n = 0;
        while (lr.next(line)) {
            std::string_view t = trimLeft(line);
            if (t.empty()) continue;
            char c0 = t[0] | 0x20;
            if (c0 == 'v' && startsWithNoCase(t, "vertex")) {
                const char* p = t.data() + 6;
                const char* e = t.data() + t.size();
                double x, y, z;
                if (parseDouble(p, e, x) && parseDouble(p, e, y) && parseDouble(p, e, z)) poly.emplace_back(x, y, z);
            } else if (c0 == 'e' && (startsWithNoCase(t, "endloop") || startsWithNoCase(t, "endfacet"))) {
                for (size_t i = 2; i < poly.size(); i++) sink.tri(poly[0], poly[i - 1], poly[i], kColorSTL);
                poly.clear();
                if ((++n & 0x3FFF) == 0 && dl.expired()) break;
            } else if (c0 == 'o' && startsWithNoCase(t, "outer")) {
                poly.clear();
            }
        }
        for (size_t i = 2; i < poly.size(); i++) sink.tri(poly[0], poly[i - 1], poly[i], kColorSTL);
        return true;
    }

    size_t readFully(void* dst, size_t n) {
        size_t got = 0;
        while (got < n) {
            size_t r = src_.read((char*)dst + got, n - got);
            if (!r) break;
            got += r;
        }
        return got;
    }

    Source& src_;
    bool ascii_;
    uint64_t count_;
};

}  // namespace

std::unique_ptr<Model> LoadSTL(Source& src, const Deadline&, std::string& err) {
    if (!src.rewind()) { err = "stream not seekable"; return nullptr; }
    uint64_t size = src.size();
    std::vector<char> head(4096);
    size_t got = 0;
    while (got < head.size()) {
        size_t r = src.read(head.data() + got, head.size() - got);
        if (!r) break;
        got += r;
    }
    if (got < 15) { err = "file too small"; return nullptr; }
    uint32_t count = 0;
    if (got >= 84) std::memcpy(&count, head.data() + 80, 4);
    // Binary STLs whose header starts with "solid" are rejected by the NUL-byte / keyword checks.
    bool ascii = LooksLikeAsciiStl(head.data(), got);
    if (ascii) return std::make_unique<StlModel>(src, true, 0);
    if (got < 84) { err = "truncated binary STL"; return nullptr; }
    uint64_t maxCount = size >= 84 ? (size - 84) / 50 : 0;
    uint64_t n = std::min<uint64_t>(count, maxCount);
    if (count == 0 || n == 0) n = maxCount;  // broken header count
    if (n == 0) { err = "no triangles"; return nullptr; }
    return std::make_unique<StlModel>(src, false, n);
}

}  // namespace tt
