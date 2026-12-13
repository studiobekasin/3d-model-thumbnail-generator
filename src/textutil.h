// TotalThumbs - buffered line reader + fast number parsing
#pragma once
#include "geom.h"
#include <charconv>

namespace tt {

class LineReader {
public:
    explicit LineReader(Source& s, size_t cap = (size_t)1 << 22) : src_(s), buf_(cap) {}
    // Returns next line (without \r\n). View valid until next call.
    bool next(std::string_view& line) {
        for (;;) {
            const char* b = buf_.data();
            const void* nl = (pos_ < len_) ? std::memchr(b + pos_, '\n', len_ - pos_) : nullptr;
            if (nl) {
                size_t e = (size_t)((const char*)nl - b);
                line = std::string_view(b + pos_, e - pos_);
                pos_ = e + 1;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                return true;
            }
            if (eof_) {
                if (pos_ < len_) {
                    line = std::string_view(b + pos_, len_ - pos_);
                    pos_ = len_;
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    return true;
                }
                return false;
            }
            if (pos_ > 0) {
                std::memmove(buf_.data(), buf_.data() + pos_, len_ - pos_);
                len_ -= pos_;
                pos_ = 0;
            }
            if (len_ == buf_.size()) {  // absurdly long line: hand it out in pieces
                line = std::string_view(buf_.data(), len_);
                pos_ = len_;
                return true;
            }
            size_t n = src_.read(buf_.data() + len_, buf_.size() - len_);
            if (n == 0) eof_ = true;
            len_ += n;
        }
    }

private:
    Source& src_;
    std::vector<char> buf_;
    size_t pos_ = 0, len_ = 0;
    bool eof_ = false;
};

inline bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }

inline void skipSpace(const char*& p, const char* e) {
    while (p < e && isSpace(*p)) ++p;
}

// Parses a floating point number (accepts leading '+', "1.", "1.E-5", "nan"...).
inline bool parseDouble(const char*& p, const char* e, double& out) {
    skipSpace(p, e);
    if (p >= e) return false;
    const char* s = p;
    if (*s == '+') ++s;
    auto r = std::from_chars(s, e, out, std::chars_format::general);
    if (r.ec != std::errc()) {
        if (r.ec == std::errc::result_out_of_range && r.ptr != s) {  // denormal/huge: clamp
            out = 0;
            p = r.ptr;
            return true;
        }
        return false;
    }
    p = r.ptr;
    return true;
}

inline bool parseInt64(const char*& p, const char* e, long long& out) {
    skipSpace(p, e);
    if (p >= e) return false;
    const char* s = p;
    if (*s == '+') ++s;
    auto r = std::from_chars(s, e, out);
    if (r.ec != std::errc()) return false;
    p = r.ptr;
    return true;
}

inline bool startsWithNoCase(std::string_view s, std::string_view pre) {
    if (s.size() < pre.size()) return false;
    for (size_t i = 0; i < pre.size(); i++) {
        char a = s[i], b = pre[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

inline std::string_view trimLeft(std::string_view s) {
    size_t i = 0;
    while (i < s.size() && isSpace(s[i])) i++;
    return s.substr(i);
}

}  // namespace tt
