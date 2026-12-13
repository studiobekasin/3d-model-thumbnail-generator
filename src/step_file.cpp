// TotalThumbs - STEP Part 21 reader.
#include "step_file.h"

namespace tt {
namespace step {
namespace {

inline void skipWsC(const char*& p, const char* e) {
    for (;;) {
        while (p < e && isSpace(*p)) ++p;
        if (p + 1 < e && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) ++p;
            p = (p + 2 <= e) ? p + 2 : e;
            continue;
        }
        return;
    }
}

inline const char* skipString(const char* p, const char* e) {  // p at opening '
    ++p;
    while (p < e) {
        if (*p == '\'') {
            if (p + 1 < e && p[1] == '\'') { p += 2; continue; }
            return p + 1;
        }
        ++p;
    }
    return e;
}

// p at '(' -> returns pointer at the matching ')' (or e)
inline const char* matchParen(const char* p, const char* e) {
    int depth = 0;
    while (p < e) {
        char c = *p;
        if (c == '\'') { p = skipString(p, e); continue; }
        if (c == '"') {
            ++p;
            while (p < e && *p != '"') ++p;
            if (p < e) ++p;
            continue;
        }
        if (c == '/' && p + 1 < e && p[1] == '*') {
            p += 2;
            while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) ++p;
            p = (p + 2 <= e) ? p + 2 : e;
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') {
            if (--depth == 0) return p;
        }
        ++p;
    }
    return e;
}

inline bool identChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool parseList(const char*& p, const char* e, std::vector<SV>& out, int depth);

bool parseValue(const char*& p, const char* e, SV& v, int depth) {
    skipWsC(p, e);
    if (p >= e) return false;
    char c = *p;
    if (c == '#') {
        ++p;
        uint32_t id = 0;
        while (p < e && *p >= '0' && *p <= '9') id = id * 10 + (uint32_t)(*p++ - '0');
        v.t = SV::REF;
        v.ref = id;
        return true;
    }
    if (c == '\'') {
        const char* s = p + 1;
        p = skipString(p, e);
        v.t = SV::STR;
        v.s = std::string_view(s, (size_t)std::max<ptrdiff_t>(0, (p - 1) - s));
        return true;
    }
    if (c == '.') {
        const char* s = ++p;
        while (p < e && *p != '.') ++p;
        v.t = SV::ENUM;
        v.s = std::string_view(s, (size_t)(p - s));
        if (p < e) ++p;
        return true;
    }
    if (c == '$') { ++p; v.t = SV::NUL; return true; }
    if (c == '*') { ++p; v.t = SV::DERIVED; return true; }
    if (c == '(') {
        if (depth > 32) return false;
        ++p;
        v.t = SV::LIST;
        return parseList(p, e, v.items, depth + 1);
    }
    if (c == '"') {
        const char* s = ++p;
        while (p < e && *p != '"') ++p;
        v.t = SV::STR;
        v.s = std::string_view(s, (size_t)(p - s));
        if (p < e) ++p;
        return true;
    }
    if ((c >= '0' && c <= '9') || c == '-' || c == '+') {
        v.t = SV::NUM;
        if (!parseDouble(p, e, v.num)) {
            v.num = 0;
            while (p < e && *p != ',' && *p != ')') ++p;
        }
        return true;
    }
    if (identChar(c)) {
        const char* s = p;
        while (p < e && identChar(*p)) ++p;
        v.t = SV::TYPED;
        v.s = std::string_view(s, (size_t)(p - s));
        skipWsC(p, e);
        if (p < e && *p == '(') {
            if (depth > 32) return false;
            ++p;
            return parseList(p, e, v.items, depth + 1);
        }
        return true;
    }
    return false;
}

// p just after '(' -> consumes through the matching ')'
bool parseList(const char*& p, const char* e, std::vector<SV>& out, int depth) {
    out.clear();
    skipWsC(p, e);
    if (p < e && *p == ')') { ++p; return true; }
    for (;;) {
        out.emplace_back();
        if (!parseValue(p, e, out.back(), depth)) return false;
        skipWsC(p, e);
        if (p >= e) return false;
        if (*p == ',') { ++p; continue; }
        if (*p == ')') { ++p; return true; }
        return false;
    }
}

}  // namespace

uint32_t File::typeIdFor(std::string_view name) {
    auto it = tmap_.find(name);
    if (it != tmap_.end()) return it->second;
    uint32_t id = (uint32_t)tnames_.size();
    tnames_.push_back(name);
    tmap_.emplace(name, id);
    return id;
}

bool File::load(std::vector<char>&& data, const Deadline& dl) {
    buf_ = std::move(data);
    tnames_.clear();
    tmap_.clear();
    tnames_.push_back(std::string_view());           // 0 = missing
    tnames_.push_back(std::string_view("#COMPLEX")); // 1 = complex
    const char* b = buf_.data();
    const char* e = b + buf_.size();
    std::string_view all(b, buf_.size());
    size_t ds = all.find("DATA;");
    if (ds == std::string_view::npos) {
        ds = all.find("DATA");
        if (ds == std::string_view::npos) return false;
    }
    const char* p = b + ds + 4;
    while (p < e && *p != ';') ++p;
    if (p < e) ++p;

    std::vector<std::pair<uint32_t, Ent>> ents;
    ents.reserve(buf_.size() / 70 + 16);
    uint32_t maxId = 0;
    size_t n = 0;
    while (p < e) {
        skipWsC(p, e);
        if (p >= e) break;
        if (*p == '#') {
            ++p;
            uint64_t id = 0;
            while (p < e && *p >= '0' && *p <= '9') id = id * 10 + (uint64_t)(*p++ - '0');
            skipWsC(p, e);
            if (p < e && *p == '=' && id <= 0xFFFFFFF0ull) {
                ++p;
                skipWsC(p, e);
                Ent en;
                bool ok = false;
                if (p < e && *p == '(') {
                    const char* q = matchParen(p, e);
                    en.type = kComplex;
                    en.a = (uint32_t)(p + 1 - b);
                    en.b = (uint32_t)(q - b);
                    p = q;
                    ok = q < e;
                } else {
                    const char* s = p;
                    while (p < e && identChar(*p)) ++p;
                    std::string_view name(s, (size_t)(p - s));
                    skipWsC(p, e);
                    if (!name.empty() && p < e && *p == '(') {
                        const char* q = matchParen(p, e);
                        en.type = typeIdFor(name);
                        en.a = (uint32_t)(p + 1 - b);
                        en.b = (uint32_t)(q - b);
                        p = q;
                        ok = q < e;
                    }
                }
                if (ok) {
                    ents.push_back({(uint32_t)id, en});
                    if (id > maxId) maxId = (uint32_t)id;
                }
            }
            // advance to the terminating ';'
            while (p < e && *p != ';') {
                if (*p == '\'') { p = skipString(p, e); continue; }
                ++p;
            }
            if (p < e) ++p;
            if ((++n & 0x3FFFF) == 0 && dl.expired()) break;
        } else if (e - p >= 6 && std::memcmp(p, "ENDSEC", 6) == 0) {
            break;
        } else {
            while (p < e && *p != ';') {
                if (*p == '\'') { p = skipString(p, e); continue; }
                ++p;
            }
            if (p < e) ++p;
        }
    }
    count_ = ents.size();
    if (ents.empty()) return false;
    useDense_ = (uint64_t)maxId <= (uint64_t)ents.size() * 4 + 1000000;
    if (useDense_) {
        dense_.assign((size_t)maxId + 1, Ent());
        for (auto& pe : ents) dense_[pe.first] = pe.second;
    } else {
        std::sort(ents.begin(), ents.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        sparse_ = std::move(ents);
    }
    return true;
}

bool File::args(uint32_t id, std::vector<SV>& out) const {
    out.clear();
    const Ent* en = get(id);
    if (!en || en->type == kComplex) return false;
    const char* p = buf_.data() + en->a;
    const char* e = buf_.data() + en->b + 1;
    return parseList(p, e, out, 0);
}

bool File::partArgs(uint32_t id, std::string_view part, std::vector<SV>& out) const {
    out.clear();
    const Ent* en = get(id);
    if (!en) return false;
    if (en->type != kComplex) {
        if (tnames_[en->type] != part) return false;
        return args(id, out);
    }
    const char* p = buf_.data() + en->a;
    const char* e = buf_.data() + en->b;
    while (p < e) {
        skipWsC(p, e);
        const char* s = p;
        while (p < e && identChar(*p)) ++p;
        std::string_view name(s, (size_t)(p - s));
        skipWsC(p, e);
        if (name.empty() || p >= e || *p != '(') return false;
        if (name == part) {
            ++p;
            return parseList(p, e + 1, out, 0);
        }
        const char* q = matchParen(p, e);
        if (q >= e) return false;
        p = q + 1;
    }
    return false;
}

void File::parts(uint32_t id, std::vector<std::string_view>& out) const {
    out.clear();
    const Ent* en = get(id);
    if (!en) return;
    if (en->type != kComplex) {
        out.push_back(tnames_[en->type]);
        return;
    }
    const char* p = buf_.data() + en->a;
    const char* e = buf_.data() + en->b;
    while (p < e) {
        skipWsC(p, e);
        const char* s = p;
        while (p < e && identChar(*p)) ++p;
        std::string_view name(s, (size_t)(p - s));
        skipWsC(p, e);
        if (name.empty() || p >= e || *p != '(') return;
        out.push_back(name);
        const char* q = matchParen(p, e);
        if (q >= e) return;
        p = q + 1;
    }
}

bool File::hasPart(uint32_t id, std::string_view part) const {
    std::vector<std::string_view> ps;
    parts(id, ps);
    for (auto& s : ps) if (s == part) return true;
    return false;
}

}  // namespace step
}  // namespace tt
