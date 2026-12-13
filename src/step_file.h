// TotalThumbs - ISO 10303-21 (STEP Part 21) file reader: entity index + lazy argument parsing.
#pragma once
#include "geom.h"
#include "textutil.h"
#include <unordered_map>

namespace tt {
namespace step {

struct SV {
    enum T : uint8_t { NUL, REF, NUM, STR, ENUM, LIST, TYPED, DERIVED } t = NUL;
    uint32_t ref = 0;
    double num = 0;
    std::string_view s;     // STR / ENUM / TYPED name
    std::vector<SV> items;  // LIST items / TYPED args
    bool isRef() const { return t == REF; }
    bool isList() const { return t == LIST; }
    bool isNum() const { return t == NUM || (t == TYPED && items.size() == 1 && items[0].t == NUM); }
    double number() const {
        if (t == NUM) return num;
        if (t == TYPED && items.size() == 1) return items[0].number();
        return 0;
    }
    bool boolean(bool def = true) const {
        if (t != ENUM) return def;
        return s == "T" || s == "TRUE";
    }
};

class File {
public:
    bool load(std::vector<char>&& data, const Deadline& dl);

    std::string_view typeName(uint32_t id) const {
        const Ent* e = get(id);
        return e ? tnames_[e->type] : std::string_view();
    }
    bool exists(uint32_t id) const { return get(id) != nullptr; }
    bool isComplex(uint32_t id) const {
        const Ent* e = get(id);
        return e && e->type == kComplex;
    }
    // Simple entity arguments.
    bool args(uint32_t id, std::vector<SV>& out) const;
    // Arguments of a named partial type in a complex entity (also works for simple entities).
    bool partArgs(uint32_t id, std::string_view part, std::vector<SV>& out) const;
    bool hasPart(uint32_t id, std::string_view part) const;
    // List of partial type names for a complex entity.
    void parts(uint32_t id, std::vector<std::string_view>& out) const;

    // Iterate all entities: f(id, typeName, isComplex)
    template <class F>
    void forEach(F f) const {
        if (useDense_) {
            for (uint32_t i = 0; i < dense_.size(); i++)
                if (dense_[i].type) f(i, tnames_[dense_[i].type], dense_[i].type == kComplex);
        } else {
            for (const auto& pe : sparse_) f(pe.first, tnames_[pe.second.type], pe.second.type == kComplex);
        }
    }
    size_t count() const { return count_; }

private:
    struct Ent {
        uint32_t type = 0;
        uint32_t a = 0, b = 0;  // argument text [a,b) inside the outer parentheses
    };
    static constexpr uint32_t kComplex = 1;

    const Ent* get(uint32_t id) const {
        if (useDense_) return (id < dense_.size() && dense_[id].type) ? &dense_[id] : nullptr;
        auto it = std::lower_bound(sparse_.begin(), sparse_.end(), id,
                                   [](const std::pair<uint32_t, Ent>& p, uint32_t v) { return p.first < v; });
        return (it != sparse_.end() && it->first == id) ? &it->second : nullptr;
    }
    uint32_t typeIdFor(std::string_view name);

    std::vector<char> buf_;
    std::vector<Ent> dense_;
    std::vector<std::pair<uint32_t, Ent>> sparse_;
    bool useDense_ = true;
    size_t count_ = 0;
    std::unordered_map<std::string_view, uint32_t> tmap_;
    std::vector<std::string_view> tnames_;
};

}  // namespace step
}  // namespace tt
