// TotalThumbs - minimal, fast, non-validating XML tag scanner (3MF model parts, OPC relationships, slicer configs).
#pragma once
#include <string>
#include <string_view>
#include <cstring>
#include <cstdlib>

namespace tt {

struct XmlTag {
    std::string_view name;  // local name (namespace prefix stripped)
    bool closing = false;   // </name>
    bool selfClose = false; // <name ... />
    const char* ab = nullptr;  // attribute text
    const char* ae = nullptr;

    // Iterates attributes: fn(localName, rawValue). Return false from fn to stop.
    template <class Fn>
    void attrs(Fn&& fn) const {
        const char* p = ab;
        while (p < ae) {
            while (p < ae && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
            const char* ns = p;
            while (p < ae && *p != '=' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '/' && *p != '>') ++p;
            std::string_view nm(ns, (size_t)(p - ns));
            while (p < ae && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
            if (p >= ae || *p != '=') {
                if (p < ae) ++p;
                continue;
            }
            ++p;
            while (p < ae && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
            if (p >= ae || (*p != '"' && *p != '\'')) break;
            char q = *p++;
            const char* vs = p;
            const void* qe = std::memchr(p, q, (size_t)(ae - p));
            if (!qe) break;
            p = (const char*)qe;
            std::string_view val(vs, (size_t)(p - vs));
            ++p;
            size_t colon = nm.rfind(':');
            if (colon != std::string_view::npos && nm.substr(0, colon) != "xmlns") nm = nm.substr(colon + 1);
            if (!fn(nm, val)) return;
        }
    }
    bool attr(std::string_view localName, std::string_view& out) const {
        bool found = false;
        attrs([&](std::string_view n, std::string_view v) {
            if (n == localName) { out = v; found = true; return false; }
            return true;
        });
        return found;
    }
};

class XmlScanner {
public:
    XmlScanner(const char* p, size_t n) : p_(p), e_(p + n) {}
    // Next element tag; skips text, comments, CDATA, processing instructions, DOCTYPE.
    bool next(XmlTag& t) {
        for (;;) {
            const void* lt = p_ < e_ ? std::memchr(p_, '<', (size_t)(e_ - p_)) : nullptr;
            if (!lt) { p_ = e_; return false; }
            const char* s = (const char*)lt + 1;
            if (s >= e_) { p_ = e_; return false; }
            if (*s == '!' || *s == '?') {
                if (e_ - s >= 3 && s[1] == '-' && s[2] == '-') p_ = find(s + 3, "-->");
                else if (e_ - s >= 8 && std::memcmp(s, "![CDATA[", 8) == 0) p_ = find(s + 8, "]]>");
                else p_ = find(s, ">");
                continue;
            }
            t.closing = false;
            if (*s == '/') { t.closing = true; ++s; }
            const char* ns = s;
            while (s < e_ && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' && *s != '>' && *s != '/') ++s;
            std::string_view nm(ns, (size_t)(s - ns));
            size_t colon = nm.rfind(':');
            if (colon != std::string_view::npos) nm = nm.substr(colon + 1);
            t.name = nm;
            // find end of tag, honoring quotes
            const char* q = s;
            char quote = 0;
            while (q < e_) {
                char c = *q;
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '"' || c == '\'') quote = c;
                else if (c == '>') break;
                ++q;
            }
            if (q >= e_) { p_ = e_; return false; }
            t.selfClose = q > s && q[-1] == '/';
            t.ab = s;
            t.ae = t.selfClose ? q - 1 : q;
            p_ = q + 1;
            return true;
        }
    }
    const char* pos() const { return p_; }
    // Text content up to the next '<' (raw, entities not decoded).
    std::string_view text() const {
        const void* lt = p_ < e_ ? std::memchr(p_, '<', (size_t)(e_ - p_)) : nullptr;
        const char* t = lt ? (const char*)lt : e_;
        return std::string_view(p_, (size_t)(t - p_));
    }
private:
    const char* find(const char* s, const char* pat) const {
        size_t m = std::strlen(pat);
        while (s + m <= e_) {
            const void* f = std::memchr(s, pat[0], (size_t)(e_ - s));
            if (!f) return e_;
            const char* c = (const char*)f;
            if (c + m <= e_ && std::memcmp(c, pat, m) == 0) return c + m;
            s = c + 1;
        }
        return e_;
    }
    const char* p_;
    const char* e_;
};

// Decodes the five predefined entities and numeric character references.
inline std::string XmlUnescape(std::string_view s) {
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '&') { r.push_back(s[i]); continue; }
        size_t sc = s.find(';', i);
        if (sc == std::string_view::npos || sc - i > 10) { r.push_back('&'); continue; }
        std::string_view ent = s.substr(i + 1, sc - i - 1);
        if (ent == "amp") r.push_back('&');
        else if (ent == "lt") r.push_back('<');
        else if (ent == "gt") r.push_back('>');
        else if (ent == "quot") r.push_back('"');
        else if (ent == "apos") r.push_back('\'');
        else if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = 0;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) cp = std::strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16);
            else cp = std::strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10);
            if (cp < 0x80) r.push_back((char)cp);
            else if (cp < 0x800) { r.push_back((char)(0xC0 | (cp >> 6))); r.push_back((char)(0x80 | (cp & 63))); }
            else if (cp < 0x10000) { r.push_back((char)(0xE0 | (cp >> 12))); r.push_back((char)(0x80 | ((cp >> 6) & 63))); r.push_back((char)(0x80 | (cp & 63))); }
            else { r.push_back((char)(0xF0 | (cp >> 18))); r.push_back((char)(0x80 | ((cp >> 12) & 63))); r.push_back((char)(0x80 | ((cp >> 6) & 63))); r.push_back((char)(0x80 | (cp & 63))); }
        } else {
            r.append(s.substr(i, sc - i + 1));
        }
        i = sc;
    }
    return r;
}

}  // namespace tt
