// TotalThumbs - small JSON DOM (glTF, slicer project settings).
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace tt {

struct JVal {
    enum T : uint8_t { Null, Bool, Num, Str, Arr, Obj };
    T t = Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* get(std::string_view key) const {
        if (t != Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    const JVal* at(size_t i) const { return (t == Arr && i < arr.size()) ? &arr[i] : nullptr; }
    size_t size() const { return t == Arr ? arr.size() : (t == Obj ? obj.size() : 0); }
    bool isNum() const { return t == Num; }
    double numOr(double d) const { return t == Num ? num : (t == Bool ? (b ? 1.0 : 0.0) : d); }
    long long intOr(long long d) const { return t == Num ? (long long)num : d; }
    std::string_view strOr(std::string_view d) const { return t == Str ? std::string_view(str) : d; }
};

// Helpers that tolerate missing members.
inline double jnum(const JVal* v, std::string_view k, double d) {
    const JVal* x = v ? v->get(k) : nullptr;
    return x ? x->numOr(d) : d;
}
inline long long jint(const JVal* v, std::string_view k, long long d) {
    const JVal* x = v ? v->get(k) : nullptr;
    return x ? x->intOr(d) : d;
}
inline std::string_view jstr(const JVal* v, std::string_view k, std::string_view d = {}) {
    const JVal* x = v ? v->get(k) : nullptr;
    return x ? x->strOr(d) : d;
}
inline const JVal* jget(const JVal* v, std::string_view k) { return v ? v->get(k) : nullptr; }

bool ParseJson(const char* p, size_t n, JVal& out);

}  // namespace tt
