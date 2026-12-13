// TotalThumbs - JSON parser (RFC 8259, tolerant of trailing commas / BOM).
#include "json.h"
#include <charconv>
#include <cstring>

namespace tt {
namespace {

struct Parser {
    const char* p;
    const char* e;
    int depth = 0;

    void ws() {
        while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }

    static void putUtf8(std::string& s, uint32_t cp) {
        if (cp < 0x80) s.push_back((char)cp);
        else if (cp < 0x800) { s.push_back((char)(0xC0 | (cp >> 6))); s.push_back((char)(0x80 | (cp & 63))); }
        else if (cp < 0x10000) { s.push_back((char)(0xE0 | (cp >> 12))); s.push_back((char)(0x80 | ((cp >> 6) & 63))); s.push_back((char)(0x80 | (cp & 63))); }
        else { s.push_back((char)(0xF0 | (cp >> 18))); s.push_back((char)(0x80 | ((cp >> 12) & 63))); s.push_back((char)(0x80 | ((cp >> 6) & 63))); s.push_back((char)(0x80 | (cp & 63))); }
    }

    bool hex4(uint32_t& v) {
        if (e - p < 4) return false;
        v = 0;
        for (int i = 0; i < 4; i++) {
            char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool str(std::string& s) {
        ++p;  // opening quote
        for (;;) {
            const char* st = p;
            while (p < e && *p != '"' && *p != '\\') ++p;
            s.append(st, (size_t)(p - st));
            if (p >= e) return false;
            if (*p == '"') { ++p; return true; }
            ++p;  // backslash
            if (p >= e) return false;
            char c = *p++;
            switch (c) {
                case 'n': s.push_back('\n'); break;
                case 't': s.push_back('\t'); break;
                case 'r': s.push_back('\r'); break;
                case 'b': s.push_back('\b'); break;
                case 'f': s.push_back('\f'); break;
                case 'u': {
                    uint32_t cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        p += 2;
                        uint32_t lo;
                        if (!hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    putUtf8(s, cp);
                    break;
                }
                default: s.push_back(c); break;
            }
        }
    }

    bool value(JVal& v) {
        ws();
        if (p >= e) return false;
        char c = *p;
        if (c == '{') {
            if (++depth > 256) return false;
            ++p;
            v.t = JVal::Obj;
            for (;;) {
                ws();
                if (p >= e) return false;
                if (*p == '}') { ++p; break; }
                if (*p == ',') { ++p; continue; }
                if (*p != '"') return false;
                std::string key;
                if (!str(key)) return false;
                ws();
                if (p >= e || *p != ':') return false;
                ++p;
                v.obj.emplace_back(std::move(key), JVal());
                if (!value(v.obj.back().second)) return false;
            }
            --depth;
            return true;
        }
        if (c == '[') {
            if (++depth > 256) return false;
            ++p;
            v.t = JVal::Arr;
            for (;;) {
                ws();
                if (p >= e) return false;
                if (*p == ']') { ++p; break; }
                if (*p == ',') { ++p; continue; }
                v.arr.emplace_back();
                if (!value(v.arr.back())) return false;
            }
            --depth;
            return true;
        }
        if (c == '"') {
            v.t = JVal::Str;
            return str(v.str);
        }
        if (c == 't' && e - p >= 4 && std::memcmp(p, "true", 4) == 0) { v.t = JVal::Bool; v.b = true; p += 4; return true; }
        if (c == 'f' && e - p >= 5 && std::memcmp(p, "false", 5) == 0) { v.t = JVal::Bool; v.b = false; p += 5; return true; }
        if (c == 'n' && e - p >= 4 && std::memcmp(p, "null", 4) == 0) { v.t = JVal::Null; p += 4; return true; }
        const char* s = p;
        if (*s == '+') ++s;
        double d;
        auto r = std::from_chars(s, e, d);
        if (r.ec != std::errc() && !(r.ec == std::errc::result_out_of_range && r.ptr != s)) return false;
        if (r.ec != std::errc()) d = 0;
        v.t = JVal::Num;
        v.num = d;
        p = r.ptr;
        return true;
    }
};

}  // namespace

bool ParseJson(const char* p, size_t n, JVal& out) {
    out = JVal();
    if (n >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) { p += 3; n -= 3; }
    Parser ps{p, p + n};
    try {
        return ps.value(out);
    } catch (const std::bad_alloc&) {
        out = JVal();
        return false;
    }
}

}  // namespace tt
